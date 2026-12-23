#include "main.hpp"
#include "core/net.hpp"
#include "core/paths.hpp"
#include "core/report.hpp"
#include "core/launcher.hpp"
#include "core/settings.hpp"
#include "core/protocol.hpp"
#include "core/system.hpp"
#include <shellapi.h>
#include <uxtheme.h>
#include <wincodec.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static bool g_SwapChainOccluded = false;
static UINT g_ResizeWidth = 0, g_ResizeHeight = 0;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

static const wchar_t* kWindowClass = L"Rave";
static const ULONG_PTR kJoinMessage = 0x52415645;
static const UINT WM_RAVE_TRAY = WM_APP + 20;
static UINT g_taskbarCreated = 0;
static bool g_forceQuit = false;

namespace tray
{
    enum MenuId { ID_OPEN = 1001, ID_SETTINGS = 1002, ID_QUIT = 1003 };

    enum class AppMode { Default, AllowDark, ForceDark, ForceLight };
    using SetPreferredAppModeFn = AppMode(WINAPI*)(AppMode);
    using FlushMenuThemesFn = void(WINAPI*)();
    using RefreshPolicyFn = void(WINAPI*)();

    static HMODULE g_uxtheme = nullptr;
    static SetPreferredAppModeFn g_setPreferredAppMode = nullptr;
    static FlushMenuThemesFn g_flushMenuThemes = nullptr;
    static RefreshPolicyFn g_refreshPolicy = nullptr;
    static NOTIFYICONDATAW g_nid{};
    static bool g_shown = false;
    static HICON g_icon = nullptr;

    static bool systemUsesDark()
    {
        DWORD value = 1, size = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
            return false;
        HIGHCONTRAST hc{ sizeof(hc) };
        if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON))
            return false;
        return value == 0;
    }

    static void applyTheme()
    {
        if (!g_uxtheme)
        {
            if (sys::windowsBuild() < 18362)
                return;
            g_uxtheme = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!g_uxtheme)
                return;
            g_setPreferredAppMode = (SetPreferredAppModeFn)GetProcAddress(g_uxtheme, MAKEINTRESOURCEA(135));
            g_flushMenuThemes = (FlushMenuThemesFn)GetProcAddress(g_uxtheme, MAKEINTRESOURCEA(136));
            g_refreshPolicy = (RefreshPolicyFn)GetProcAddress(g_uxtheme, MAKEINTRESOURCEA(104));
        }
        bool dark = systemUsesDark();
        if (g_setPreferredAppMode)
            g_setPreferredAppMode(dark ? AppMode::ForceDark : AppMode::ForceLight);
        if (g_refreshPolicy)
            g_refreshPolicy();
        if (g_flushMenuThemes)
            g_flushMenuThemes();
    }

    static void init(HWND hwnd, HICON icon)
    {
        g_icon = icon;
        g_nid = {};
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = hwnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        g_nid.uCallbackMessage = WM_RAVE_TRAY;
        g_nid.hIcon = g_icon;
        wcscpy_s(g_nid.szTip, RAVE_WNAME);
        applyTheme();
    }

    static void show()
    {
        if (!g_nid.hWnd)
            return;
        if (g_shown)
            Shell_NotifyIconW(NIM_MODIFY, &g_nid);
        else
            g_shown = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
    }

    static void hide()
    {
        if (!g_shown)
            return;
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_shown = false;
    }

    static void restore(HWND hwnd)
    {
        hide();
        ShowWindow(hwnd, SW_SHOW);
        if (IsIconic(hwnd))
            ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
    }

    static void showMenu(HWND hwnd)
    {
        applyTheme();
        HMENU menu = CreatePopupMenu();
        if (!menu)
            return;
        AppendMenuW(menu, MF_STRING, ID_OPEN, L"Open Rave");
        SetMenuDefaultItem(menu, ID_OPEN, FALSE);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ID_SETTINGS, L"Settings");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ID_QUIT, L"Quit Rave");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        UINT cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);

        if (cmd == ID_OPEN)
            restore(hwnd);
        else if (cmd == ID_SETTINGS)
        {
            restore(hwnd);
            ui::OpenSettings();
        }
        else if (cmd == ID_QUIT)
        {
            g_forceQuit = true;
            hide();
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
    }
}

static UINT queryInitialDpi()
{
    using GetDpiForSystemFn = UINT(WINAPI*)();
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    auto fn = user32 ? (GetDpiForSystemFn)GetProcAddress(user32, "GetDpiForSystem") : nullptr;
    if (fn)
        return fn();
    HDC dc = GetDC(nullptr);
    UINT dpi = (UINT)GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    return dpi ? dpi : 96;
}

static UINT queryWindowDpi(HWND hwnd)
{
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    auto fn = user32 ? (GetDpiForWindowFn)GetProcAddress(user32, "GetDpiForWindow") : nullptr;
    if (fn)
    {
        UINT d = fn(hwnd);
        if (d)
            return d;
    }
    return queryInitialDpi();
}

static void syncWindowSize()
{
    window::ui::size = { std::round(window::ui::base.x * dpi::scale), std::round(window::ui::base.y * dpi::scale) };
    window::ui::rounding = std::round(2.f * dpi::scale);
}

static std::wstring websiteJoinArg()
{
    std::wstring found;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
        return found;
    for (int i = 1; i < argc && found.empty(); ++i)
        if (protocol::isLaunch(argv[i]))
            found = argv[i];
    for (int i = 0; i < argc; ++i)
        SecureZeroMemory(argv[i], wcslen(argv[i]) * sizeof(wchar_t));
    LocalFree(argv);
    return found;
}

static bool handToRunningRave(const std::wstring& join)
{
    HWND existing = FindWindowW(kWindowClass, nullptr);
    if (!existing)
        return false;
    COPYDATASTRUCT data{};
    data.dwData = kJoinMessage;
    data.cbData = (DWORD)(join.size() * sizeof(wchar_t));
    data.lpData = (void*)join.data();
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(existing, WM_COPYDATA, 0, (LPARAM)&data, SMTO_ABORTIFHUNG, 2000, &result) && result == TRUE;
}

static bool focusExistingInstance()
{
    HWND existing = FindWindowW(kWindowClass, nullptr);
    if (!existing)
        return false;
    if (!IsWindowVisible(existing))
        ShowWindow(existing, SW_SHOW);
    if (IsIconic(existing))
        ShowWindow(existing, SW_RESTORE);
    SetForegroundWindow(existing);
    return true;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd)
{
    report::installCrashHandler();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (wcsstr(GetCommandLineW(), L" /website-joins-off"))
    {
        std::string error;
        protocol::disable(error);
        ExitProcess(0);
    }

    std::wstring join = websiteJoinArg();

    app::instanceMutex = CreateMutexW(nullptr, TRUE, app::mutexName);
    DWORD mutexError = GetLastError();
    if (!app::instanceMutex || mutexError == ERROR_ALREADY_EXISTS || mutexError == ERROR_ACCESS_DENIED)
    {
        if (!join.empty())
        {
            DWORD started = GetTickCount();
            while (!handToRunningRave(join) && GetTickCount() - started < 5000)
                Sleep(100);
            SecureZeroMemory(join.data(), join.size() * sizeof(wchar_t));
            ExitProcess(0);
        }
        for (int i = 0; i < 20 && !focusExistingInstance(); ++i)
            Sleep(100);
        ExitProcess(0);
    }

    if (!net::hasInternet())
        ExitProcess(0);

    paths::localData();
    settings::load();

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    dpi::scale = std::clamp(queryInitialDpi() / 96.f, 1.f, 4.f);
    syncWindowSize();

    WNDCLASSEXW wc = { sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, kWindowClass, nullptr };
    wc.hIcon = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(2), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(2), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    ::RegisterClassExW(&wc);

    int startW = (int)window::dx::size.x;
    int startH = (int)window::dx::size.y;
    window::dx::hwnd = ::CreateWindowW(wc.lpszClassName, RAVE_WNAME, WS_POPUP, (GetSystemMetrics(SM_CXSCREEN) - startW) / 2, (GetSystemMetrics(SM_CYSCREEN) - startH) / 2, startW, startH, NULL, NULL, wc.hInstance, NULL);

    UINT winDpi = queryWindowDpi(window::dx::hwnd);
    dpi::scale = std::clamp(winDpi / 96.f, 1.f, 4.f);
    dpi::dirty = false;
    syncWindowSize();
    SetWindowPos(window::dx::hwnd, nullptr, (GetSystemMetrics(SM_CXSCREEN) - (int)window::dx::size.x) / 2, (GetSystemMetrics(SM_CYSCREEN) - (int)window::dx::size.y) / 2, (int)window::dx::size.x, (int)window::dx::size.y, SWP_NOZORDER);

    SetWindowLongA(window::dx::hwnd, GWL_EXSTYLE, GetWindowLong(window::dx::hwnd, GWL_EXSTYLE) | WS_EX_LAYERED);
    SetLayeredWindowAttributes(window::dx::hwnd, RGB(0, 0, 0), 255, LWA_ALPHA);

    MARGINS margins = { -1 };
    DwmExtendFrameIntoClientArea(window::dx::hwnd, &margins);
    ImVec4 clear_color = ImVec4(0.1f, 0.1f, 0.1f, 0.f);

    if (!CreateDeviceD3D(window::dx::hwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        ExitProcess(1);
    }

    ChangeWindowMessageFilterEx(window::dx::hwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    SendMessageW(window::dx::hwnd, WM_SETICON, ICON_BIG, (LPARAM)wc.hIcon);
    SendMessageW(window::dx::hwnd, WM_SETICON, ICON_SMALL, (LPARAM)wc.hIconSm);
    tray::init(window::dx::hwnd, wc.hIconSm);

    ::ShowWindow(window::dx::hwnd, SW_SHOWDEFAULT);
    ::UpdateWindow(window::dx::hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO(); (void)io;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    io.LogFilename = NULL;
    caret::refresh();

    ImGui::StyleColorsDark();

    ImGui_ImplWin32_Init(window::dx::hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    ui::BeforeLoop(g_pd3dDevice);

    if (!join.empty())
    {
        std::string text = sys::narrow(join);
        SecureZeroMemory(join.data(), join.size() * sizeof(wchar_t));
        join.clear();
        launcher::launchWebsite(std::move(text));
    }

    bool done = false;
    while (!done)
    {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        if (!IsWindowVisible(window::dx::hwnd) || IsIconic(window::dx::hwnd))
        {
            ::Sleep(50);
            continue;
        }

        if (g_SwapChainOccluded && g_pSwapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
        {
            ::Sleep(10);
            continue;
        }
        g_SwapChainOccluded = false;

        if (dpi::dirty)
        {
            dpi::dirty = false;
            syncWindowSize();
            f.RenderFonts();
            ImGui_ImplDX11_InvalidateDeviceObjects();
            ImGui_ImplDX11_CreateDeviceObjects();
            ui::OnDpiChanged();
        }

        if (g_ResizeWidth != 0 && g_ResizeHeight != 0)
        {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            CreateRenderTarget();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        ui::Render();

        ImGui::Render();
        const float clear_color_with_alpha[4] = { clear_color.x * clear_color.w, clear_color.y * clear_color.w, clear_color.z * clear_color.w, clear_color.w };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_color_with_alpha);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        HRESULT hr = g_pSwapChain->Present(1, 0);
        g_SwapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);
    }

    tray::hide();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    if (IsWindow(window::dx::hwnd))
        ::DestroyWindow(window::dx::hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    ExitProcess(0);
}

void ui::RequestClose()
{
    PostMessageW(window::dx::hwnd, WM_CLOSE, 0, 0);
}

bool gfx::decodeImage(const void* data, size_t size, int targetHeight, Image& out, bool crop, bool sharp)
{
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return false;

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory((BYTE*)data, (DWORD)size)))
        return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)))
        return false;

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)))
        return false;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    UINT w = 0, h = 0;
    converter->GetSize(&w, &h);
    if (!w || !h)
        return false;

    std::vector<BYTE> full((size_t)w * h * 4);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, (UINT)full.size(), full.data())))
        return false;

    UINT x0 = w, y0 = h, x1 = 0, y1 = 0;
    for (UINT y = 0; crop && y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            if (full[((size_t)y * w + x) * 4 + 3] > 16)
            {
                x0 = std::min(x0, x); x1 = std::max(x1, x);
                y0 = std::min(y0, y); y1 = std::max(y1, y);
            }
    if (x0 > x1 || y0 > y1)
    {
        x0 = y0 = 0;
        x1 = w - 1;
        y1 = h - 1;
    }

    UINT cw = x1 - x0 + 1, ch = y1 - y0 + 1;
    std::vector<BYTE> cropped((size_t)cw * ch * 4);
    for (UINT y = 0; y < ch; ++y)
        memcpy(&cropped[(size_t)y * cw * 4], &full[(((size_t)(y + y0)) * w + x0) * 4], (size_t)cw * 4);

    UINT th = targetHeight > 0 ? (UINT)targetHeight : ch;
    UINT tw = std::max(1u, (UINT)((double)cw * th / ch + 0.5));

    ComPtr<IWICBitmap> bitmap;
    if (FAILED(factory->CreateBitmapFromMemory(cw, ch, GUID_WICPixelFormat32bppPRGBA, cw * 4, (UINT)cropped.size(), cropped.data(), &bitmap)))
        return false;

    ComPtr<IWICBitmapScaler> scaler;
    WICBitmapInterpolationMode mode = sharp ? WICBitmapInterpolationModeNearestNeighbor : WICBitmapInterpolationModeHighQualityCubic;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) || FAILED(scaler->Initialize(bitmap.Get(), tw, th, mode)))
    {
        if (!scaler || FAILED(scaler->Initialize(bitmap.Get(), tw, th, WICBitmapInterpolationModeFant)))
            return false;
    }

    std::vector<BYTE> pixels((size_t)tw * th * 4);
    if (FAILED(scaler->CopyPixels(nullptr, tw * 4, (UINT)pixels.size(), pixels.data())))
        return false;

    for (size_t i = 0; i < pixels.size(); i += 4)
    {
        BYTE a = pixels[i + 3];
        if (a == 0 || a == 255)
            continue;
        for (int k = 0; k < 3; ++k)
            pixels[i + k] = (BYTE)std::min(255, (pixels[i + k] * 255 + a / 2) / a);
    }

    out.pixels = std::move(pixels);
    out.w = tw;
    out.h = th;
    return true;
}

ID3D11ShaderResourceView* gfx::createTexture(ID3D11Device* dvc, const Image& img)
{
    if (!dvc || img.pixels.empty())
        return nullptr;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = img.w;
    desc.Height = img.h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA sub{};
    sub.pSysMem = img.pixels.data();
    sub.SysMemPitch = img.w * 4;

    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(dvc->CreateTexture2D(&desc, &sub, &texture)))
        return nullptr;

    D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = desc.Format;
    srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;

    ID3D11ShaderResourceView* view = nullptr;
    dvc->CreateShaderResourceView(texture.Get(), &srv, &view);
    return view;
}

bool CreateDeviceD3D(HWND hWnd)
{
    DXGI_SWAP_CHAIN_DESC sd;
    ZeroMemory(&sd, sizeof(sd));
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0, };
    HRESULT res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags, featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res == DXGI_ERROR_UNSUPPORTED)
        res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, createDeviceFlags, featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res != S_OK)
        return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget()
{
    ID3D11Texture2D* pBackBuffer;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
    g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
    pBackBuffer->Release();
}

void CleanupRenderTarget()
{
    if (g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView = nullptr; }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    if (g_taskbarCreated && msg == g_taskbarCreated && !IsWindowVisible(hWnd))
    {
        tray::show();
        return 0;
    }

    switch (msg)
    {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED)
            return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam);
        g_ResizeHeight = (UINT)HIWORD(lParam);
        return 0;
    case WM_DPICHANGED:
    {
        UINT newDpi = HIWORD(wParam);
        dpi::update(newDpi);
        syncWindowSize();
        const RECT* suggested = (const RECT*)lParam;
        int w = (int)window::ui::size.x;
        int h = (int)window::ui::size.y;
        int x = suggested ? suggested->left : 0;
        int y = suggested ? suggested->top : 0;
        SetWindowPos(hWnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU)
            return 0;
        break;
    case launcher::WM_RAVE_WINDOW:
        if (wParam == launcher::WindowMinimize)
            ShowWindow(hWnd, SW_MINIMIZE);
        else if (wParam == launcher::WindowHide)
        {
            ShowWindow(hWnd, SW_HIDE);
            tray::show();
        }
        else if (wParam == launcher::WindowRestore)
            tray::restore(hWnd);
        return 0;
    case WM_RAVE_TRAY:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK)
            tray::restore(hWnd);
        else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU)
            tray::showMenu(hWnd);
        return 0;
    case WM_COPYDATA:
    {
        const COPYDATASTRUCT* data = (const COPYDATASTRUCT*)lParam;
        if (!data || data->dwData != kJoinMessage || !data->lpData || data->cbData == 0 || data->cbData % sizeof(wchar_t) || data->cbData > 16384)
            return FALSE;
        std::wstring text((const wchar_t*)data->lpData, data->cbData / sizeof(wchar_t));
        if (!protocol::isLaunch(text))
            return FALSE;
        std::string join = sys::narrow(text);
        SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));
        launcher::launchWebsite(std::move(join));
        return TRUE;
    }
    case WM_SETTINGCHANGE:
        caret::refresh();
        if (lParam && lstrcmpiW((LPCWSTR)lParam, L"ImmersiveColorSet") == 0)
            tray::applyTheme();
        break;
    case WM_THEMECHANGED:
        tray::applyTheme();
        break;
    case WM_CLOSE:
        if (!g_forceQuit && launcher::hideOnClose())
        {
            ShowWindow(hWnd, SW_HIDE);
            tray::show();
            return 0;
        }
        break;
    case WM_DESTROY:
        tray::hide();
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}