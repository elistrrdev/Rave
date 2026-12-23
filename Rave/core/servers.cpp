#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "servers.hpp"
#include "json.hpp"
#include "net.hpp"
#include "system.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace
{
    struct Spot
    {
        std::string city;
        std::string country;
        double lat = 0, lon = 0;
    };

    struct Here
    {
        bool ok = false;
        std::string city;
        std::string country;
        double lat = 0, lon = 0;
    };

    struct Live
    {
        int playing = 0;
        int maxPlayers = 0;
        int ping = -1;
        double fps = 60.0;
    };

    struct Candidate
    {
        servers::Server server;
        std::string ip;
        int robloxPing = -1;
        double fps = 60.0;
        double estPing = 0.0;
    };

    const double kPi = 3.14159265358979323846;
    const DWORD kLocationKeep = 30 * 60 * 1000;
    const DWORD kDatacenterKeep = 6 * 60 * 60 * 1000;
    const DWORD kRttKeep = 30 * 60 * 1000;
    const int kMaxCountries = 6;
    const int kMaxPublicPages = 10;

    double km(double lat1, double lon1, double lat2, double lon2)
    {
        auto rad = [](double d) { return d * kPi / 180.0; };
        double dLat = rad(lat2 - lat1), dLon = rad(lon2 - lon1);
        double a = std::sin(dLat / 2) * std::sin(dLat / 2) + std::cos(rad(lat1)) * std::cos(rad(lat2)) * std::sin(dLon / 2) * std::sin(dLon / 2);
        return 6371.0 * 2.0 * std::atan2(std::sqrt(a), std::sqrt(1.0 - a));
    }

    double estPingFor(double distance)
    {
        return std::clamp(8.0 + distance / 60.0, 1.0, 999.0);
    }

    struct Budget
    {
        DWORD start = GetTickCount();
        DWORD limit = 6500;
        bool over() const { return GetTickCount() - start >= limit; }
        DWORD left() const
        {
            DWORD used = GetTickCount() - start;
            return used >= limit ? 0 : std::min<DWORD>(limit - used, 4000);
        }
    };

    bool getJson(const std::wstring& url, json::Value& out, const Budget& budget, int* status = nullptr)
    {
        DWORD wait = budget.left();
        if (wait < 300)
        {
            if (status)
                *status = -1;
            return false;
        }
        net::Response r;
        bool sent = net::get(url, r, nullptr, L"Accept: application/json\r\n", wait);
        if (status)
            *status = r.status;
        return sent && r.ok() && json::parse(r.body, out);
    }

    double number(const json::Value& v)
    {
        if (v.type == json::Value::Type::Number)
            return v.number;
        if (v.isString())
            return strtod(v.str().c_str(), nullptr);
        return 0;
    }

    Here locate(const Budget& budget, std::string& reason)
    {
        Here h;
        json::Value v;
        int status = 0;
        if (getJson(L"https://ipinfo.io/json", v, budget, &status) && v.isObject())
        {
            const std::string& loc = v["loc"].str();
            size_t comma = loc.find(',');
            if (comma != std::string::npos)
            {
                h.lat = strtod(loc.substr(0, comma).c_str(), nullptr);
                h.lon = strtod(loc.substr(comma + 1).c_str(), nullptr);
                h.city = v["city"].str();
                h.country = v["country"].str();
                h.ok = !h.country.empty() && (h.lat != 0 || h.lon != 0);
            }
        }
        if (h.ok)
            return h;

        json::Value w;
        int status2 = 0;
        if (getJson(L"https://ipwho.is/", w, budget, &status2) && w.isObject() && w["success"].boolean)
        {
            h.lat = number(w["latitude"]);
            h.lon = number(w["longitude"]);
            h.city = w["city"].str();
            h.country = w["country_code"].str();
            h.ok = !h.country.empty() && (h.lat != 0 || h.lon != 0);
        }
        if (!h.ok)
        {
            if (status == -1 || status2 == -1)
                reason = "Timed out finding your location";
            else if (status == 429 || status2 == 429)
                reason = "Location lookup rate limited (429)";
            else
                reason = "Could not find your location";
        }
        return h;
    }

    bool datacenters(std::map<int64_t, Spot>& byId, std::vector<Spot>& spots, const Budget& budget, std::string& reason)
    {
        json::Value v;
        int status = 0;
        if (!getJson(L"https://apis.rovalra.com/v1/datacenters/list", v, budget, &status) || v.type != json::Value::Type::Array)
        {
            if (status == -1)
                reason = "Timed out loading server locations";
            else if (status == 429)
                reason = "RoValra rate limited (429)";
            else
                reason = "Could not load Roblox server locations";
            return false;
        }
        for (const json::Value& item : v.items)
        {
            if (item["inactive"].boolean)
                continue;
            const json::Value& loc = item["location"];
            Spot s;
            s.city = loc["city"].str();
            s.country = loc["country"].str();
            s.lat = number(loc["latLong"][0]);
            s.lon = number(loc["latLong"][1]);
            if (s.country.size() != 2 || (s.lat == 0 && s.lon == 0))
                continue;
            spots.push_back(s);
            for (const json::Value& id : item["dataCenterIds"].items)
                byId[(int64_t)number(id)] = s;
        }
        if (spots.empty())
            reason = "Server location list was empty";
        return !spots.empty();
    }

    struct RttEntry
    {
        int ms = -1;
        DWORD at = 0;
    };

    struct Known
    {
        std::mutex lock;
        DWORD hereAt = 0;
        Here here;
        DWORD spotsAt = 0;
        std::map<int64_t, Spot> byId;
        std::vector<Spot> spots;
        std::map<std::string, RttEntry> rtt;
    } known;

    int probeTcpRtt(const std::string& ip, DWORD timeoutMs)
    {
        if (ip.empty())
            return -1;
        {
            std::lock_guard<std::mutex> guard(known.lock);
            auto it = known.rtt.find(ip);
            if (it != known.rtt.end() && GetTickCount() - it->second.at < kRttKeep)
                return it->second.ms;
        }

        static std::once_flag wsaOnce;
        std::call_once(wsaOnce, [] {
            WSADATA wd{};
            WSAStartup(MAKEWORD(2, 2), &wd);
        });

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(443);
        if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1)
            return -1;

        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET)
            return -1;

        u_long nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);

        LARGE_INTEGER freq{}, t0{}, t1{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        int ms = -1;
        int rc = connect(s, (sockaddr*)&addr, sizeof(addr));
        if (rc == 0)
        {
            QueryPerformanceCounter(&t1);
            ms = std::max(1, (int)((t1.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart));
        }
        else if (WSAGetLastError() == WSAEWOULDBLOCK)
        {
            fd_set wfds, efds;
            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
            timeval tv{};
            tv.tv_sec = (long)(timeoutMs / 1000);
            tv.tv_usec = (long)((timeoutMs % 1000) * 1000);
            int sel = select(0, nullptr, &wfds, &efds, &tv);
            if (sel > 0)
            {
                int err = 0;
                int len = sizeof(err);
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &len);
                if (err == 0 || err == WSAECONNREFUSED)
                {
                    QueryPerformanceCounter(&t1);
                    ms = std::max(1, (int)((t1.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart));
                }
            }
        }
        closesocket(s);

        std::lock_guard<std::mutex> guard(known.lock);
        known.rtt[ip] = { ms, GetTickCount() };
        return ms;
    }

    std::string urlDecode(const std::string& text)
    {
        std::string out;
        for (size_t i = 0; i < text.size(); ++i)
        {
            char c = text[i];
            if (c == '%' && i + 2 < text.size() && isxdigit((unsigned char)text[i + 1]) && isxdigit((unsigned char)text[i + 2]))
            {
                out += (char)strtol(text.substr(i + 1, 2).c_str(), nullptr, 16);
                i += 2;
            }
            else
                out += c;
        }
        return out;
    }

    std::string queryValue(const std::string& query, const std::string& name)
    {
        size_t at = 0;
        while (at <= query.size())
        {
            size_t end = query.find('&', at);
            if (end == std::string::npos)
                end = query.size();
            std::string part = query.substr(at, end - at);
            size_t eq = part.find('=');
            std::string key = part.substr(0, eq);
            if (_stricmp(key.c_str(), name.c_str()) == 0)
                return eq == std::string::npos ? std::string() : part.substr(eq + 1);
            at = end + 1;
        }
        return {};
    }

    bool digitsOnly(const std::string& s)
    {
        return !s.empty() && s.size() <= 19 && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
    }

    struct RegionEntry
    {
        std::string id;
        std::string city;
        std::string country;
        std::string ip;
        int64_t dcId = 0;
        double fallbackDistance = 0;
    };

    double scoreCandidate(const Candidate& c)
    {
        double score = c.estPing;
        if (c.fps < 55.0)
            score += (55.0 - c.fps) * 2.5;
        if (c.fps < 45.0)
            score += (45.0 - c.fps) * 4.0;
        int freeSlots = c.server.maxPlayers - c.server.playing;
        if (freeSlots <= 1)
            score += 35.0;
        else if (freeSlots == 2)
            score += 10.0;
        if (c.robloxPing > 0 && c.robloxPing > c.estPing + 80.0)
            score += (c.robloxPing - (c.estPing + 80.0)) * 0.25;
        if (c.server.playing > 0)
            score -= std::min(c.server.playing, 12) * 0.25;
        return score;
    }

    bool strongMatch(const Live& l, double d)
    {
        return (l.maxPlayers - l.playing) >= 3 && l.fps >= 55.0 && estPingFor(d) <= 45.0;
    }
}

std::string servers::urlEncode(const std::string& text)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : text)
    {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out += (char)c;
        else
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

servers::Result servers::find(uint64_t placeId)
{
    Result result;
    Budget budget;

    Here here;
    std::map<int64_t, Spot> byId;
    std::vector<Spot> spots;
    {
        std::lock_guard<std::mutex> guard(known.lock);
        DWORD now = GetTickCount();
        if (known.here.ok && now - known.hereAt < kLocationKeep)
            here = known.here;
        if (!known.spots.empty() && now - known.spotsAt < kDatacenterKeep)
        {
            byId = known.byId;
            spots = known.spots;
        }
    }

    std::mutex liveLock;
    std::map<std::string, Live> live;
    std::string liveError;
    std::atomic<bool> stopLive{ false };
    std::atomic<bool> liveDone{ false };

    std::thread liveThread([&] {
        std::string cursor;
        for (int page = 0; page < kMaxPublicPages && !budget.over() && !stopLive.load(); ++page)
        {
            std::wstring url = L"https://games.roblox.com/v1/games/" + std::to_wstring(placeId) +
                L"/servers/Public?limit=100&excludeFullGames=true";
            if (!cursor.empty())
                url += L"&cursor=" + sys::widen(servers::urlEncode(cursor));
            json::Value v;
            int status = 0;
            if (!getJson(url, v, budget, &status))
            {
                if (page == 0)
                {
                    if (status == 429)
                        liveError = "Roblox server list rate limited (429)";
                    else if (status == 400)
                        liveError = "This place was not found";
                    else if (status == -1)
                        liveError = "Timed out loading Roblox server list";
                    else
                        liveError = "Could not load the Roblox server list";
                }
                break;
            }
            {
                std::lock_guard<std::mutex> guard(liveLock);
                for (const json::Value& s : v["data"].items)
                {
                    Live l;
                    l.playing = (int)number(s["playing"]);
                    l.maxPlayers = (int)number(s["maxPlayers"]);
                    l.ping = s["ping"].type == json::Value::Type::Number ? (int)std::lround(s["ping"].number) : -1;
                    l.fps = s["fps"].type == json::Value::Type::Number ? s["fps"].number : 60.0;
                    const std::string& id = s["id"].str();
                    if (!id.empty() && l.maxPlayers > 0 && l.playing < l.maxPlayers)
                        live[id] = l;
                }
            }
            cursor = v["nextPageCursor"].str();
            if (cursor.empty())
                break;
            if (page >= 2)
                Sleep(80);
        }
        liveDone = true;
    });

    std::string locError, dcError;
    std::thread locThread;
    std::thread dcThread;
    if (!here.ok)
    {
        locThread = std::thread([&] {
            Here found = locate(budget, locError);
            if (found.ok)
            {
                std::lock_guard<std::mutex> guard(known.lock);
                known.here = found;
                known.hereAt = GetTickCount();
            }
            here = found;
        });
    }
    if (spots.empty())
    {
        dcThread = std::thread([&] {
            std::map<int64_t, Spot> newById;
            std::vector<Spot> newSpots;
            if (datacenters(newById, newSpots, budget, dcError))
            {
                std::lock_guard<std::mutex> guard(known.lock);
                known.byId = newById;
                known.spots = newSpots;
                known.spotsAt = GetTickCount();
                byId = std::move(newById);
                spots = std::move(newSpots);
            }
        });
    }

    if (locThread.joinable())
        locThread.join();
    if (dcThread.joinable())
        dcThread.join();

    if (!here.ok)
    {
        stopLive = true;
        if (liveThread.joinable())
            liveThread.join();
        result.error = locError.empty() ? "Could not find your location" : locError;
        return result;
    }
    result.where = here.city.empty() ? here.country : here.city + ", " + here.country;

    if (spots.empty())
    {
        stopLive = true;
        if (liveThread.joinable())
            liveThread.join();
        result.error = dcError.empty() ? "Could not load Roblox server locations" : dcError;
        return result;
    }

    std::map<std::string, double> nearest;
    for (const Spot& s : spots)
    {
        double d = km(here.lat, here.lon, s.lat, s.lon);
        auto it = nearest.find(s.country);
        if (it == nearest.end() || d < it->second)
            nearest[s.country] = d;
    }
    std::vector<std::pair<double, std::string>> countries;
    for (auto& [code, d] : nearest)
        countries.push_back({ d, code });
    std::sort(countries.begin(), countries.end());

    std::vector<std::pair<double, std::string>> chosen;
    double bestDist = countries.empty() ? 0.0 : countries[0].first;
    for (const auto& entry : countries)
    {
        if ((int)chosen.size() >= kMaxCountries)
            break;
        if (!chosen.empty() && entry.first > bestDist + 2200.0 && (int)chosen.size() >= 3)
            break;
        chosen.push_back(entry);
    }

    std::mutex regLock;
    std::vector<RegionEntry> regional;
    std::atomic<int> regStatus{ 0 };
    std::vector<std::thread> regThreads;
    for (const auto& [distance, code] : chosen)
    {
        regThreads.emplace_back([placeId, distance, code, &budget, &regLock, &regional, &regStatus] {
            json::Value v;
            int status = 0;
            std::wstring url = L"https://apis.rovalra.com/v1/servers/region?place_id=" + std::to_wstring(placeId) +
                L"&country=" + sys::widen(code) + L"&limit=100";
            if (!getJson(url, v, budget, &status) || !v.isObject())
            {
                if (status != 0)
                    regStatus = status;
                return;
            }
            std::vector<RegionEntry> batch;
            for (const json::Value& s : v["servers"].items)
            {
                const std::string& id = s["server_id"].str();
                if (id.empty())
                    continue;
                RegionEntry e;
                e.id = id;
                e.city = s["city"].str();
                e.country = code;
                e.ip = s["ip_address"].str();
                e.dcId = (int64_t)number(s["datacenter_id"]);
                e.fallbackDistance = distance;
                batch.push_back(std::move(e));
            }
            std::lock_guard<std::mutex> guard(regLock);
            for (auto& e : batch)
                regional.push_back(std::move(e));
        });
    }
    for (auto& t : regThreads)
        t.join();

    if (!liveDone.load() && !regional.empty())
    {
        int strong = 0;
        {
            std::lock_guard<std::mutex> guard(liveLock);
            for (const RegionEntry& e : regional)
            {
                auto it = live.find(e.id);
                if (it == live.end())
                    continue;
                double d = e.fallbackDistance;
                auto dc = byId.find(e.dcId);
                if (dc != byId.end())
                    d = km(here.lat, here.lon, dc->second.lat, dc->second.lon);
                if (strongMatch(it->second, d))
                    ++strong;
            }
        }
        if (strong >= 3)
            stopLive = true;
    }

    if (liveThread.joinable())
        liveThread.join();

    if (live.empty())
    {
        result.error = liveError.empty() ? "No open public server right now" : liveError;
        return result;
    }

    if (regional.empty())
    {
        if (regStatus.load() == 429)
            result.error = "RoValra rate limited (429)";
        else if (regStatus.load() == -1 || budget.over())
            result.error = "Timed out checking nearby regions";
        else
            result.error = "No regional server data available";
        return result;
    }

    std::set<std::string> taken;
    std::vector<Candidate> candidates;
    for (const RegionEntry& e : regional)
    {
        auto l = live.find(e.id);
        if (l == live.end() || taken.count(e.id))
            continue;
        taken.insert(e.id);
        Candidate c;
        c.server.id = e.id;
        c.server.country = e.country;
        c.server.playing = l->second.playing;
        c.server.maxPlayers = l->second.maxPlayers;
        c.ip = e.ip;
        c.robloxPing = l->second.ping;
        c.fps = l->second.fps;
        double d = e.fallbackDistance;
        auto dc = byId.find(e.dcId);
        if (dc != byId.end())
        {
            d = km(here.lat, here.lon, dc->second.lat, dc->second.lon);
            c.server.city = dc->second.city;
        }
        if (c.server.city.empty())
            c.server.city = e.city;
        c.estPing = estPingFor(d);
        c.server.ping = std::clamp((int)std::lround(c.estPing), 1, 999);
        candidates.push_back(std::move(c));
    }

    if (candidates.empty())
    {
        result.error = budget.over() ? "Timed out matching nearby servers" : "No open server near you was found";
        return result;
    }

    std::set<std::string> probeIps;
    for (const Candidate& c : candidates)
    {
        if (!c.ip.empty())
            probeIps.insert(c.ip);
        if (probeIps.size() >= 4)
            break;
    }
    if (!probeIps.empty() && budget.left() >= 400)
    {
        std::map<std::string, int> rtts;
        std::mutex rttLock;
        std::vector<std::thread> probeThreads;
        DWORD probeBudget = std::min<DWORD>(budget.left() / 2, 250);
        for (const std::string& ip : probeIps)
        {
            probeThreads.emplace_back([ip, probeBudget, &rtts, &rttLock] {
                int ms = probeTcpRtt(ip, probeBudget);
                if (ms > 0)
                {
                    std::lock_guard<std::mutex> guard(rttLock);
                    rtts[ip] = ms;
                }
            });
        }
        for (auto& t : probeThreads)
            t.join();
        for (Candidate& c : candidates)
        {
            auto it = rtts.find(c.ip);
            if (it != rtts.end())
            {
                c.estPing = (double)it->second;
                c.server.ping = std::clamp(it->second, 1, 999);
            }
        }
    }

    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return scoreCandidate(a) < scoreCandidate(b);
    });

    size_t keep = std::min<size_t>(candidates.size(), 5);
    for (size_t i = 0; i < keep; ++i)
        result.list.push_back(std::move(candidates[i].server));
    result.ok = true;
    return result;
}

bool servers::improveWebsiteJoin(std::string& launch, std::string& summary)
{
    const std::string key = "+placelauncherurl:";
    size_t at = launch.find(key);
    if (at == std::string::npos)
        return false;
    size_t valueStart = at + key.size();
    size_t valueEnd = launch.find('+', valueStart);
    if (valueEnd == std::string::npos)
        valueEnd = launch.size();

    std::string url = urlDecode(launch.substr(valueStart, valueEnd - valueStart));
    size_t q = url.find('?');
    if (q == std::string::npos)
        return false;
    std::string base = url.substr(0, q);
    std::string query = url.substr(q + 1);
    std::string lowerBase = base;
    for (char& c : lowerBase)
        c = (char)tolower((unsigned char)c);
    if (lowerBase.find("roblox.com/game/placelauncher.ashx") == std::string::npos)
        return false;
    if (_stricmp(queryValue(query, "request").c_str(), "RequestGame") != 0 || !queryValue(query, "gameId").empty())
        return false;

    uint64_t placeId = 0;
    std::string place = queryValue(query, "placeId");
    if (!digitsOnly(place))
        return false;
    placeId = _strtoui64(place.c_str(), nullptr, 10);

    Result found = find(placeId);
    if (!found.ok)
    {
        summary = found.error;
        return false;
    }
    const Server& best = found.list.front();

    std::string rebuilt;
    size_t pos = 0;
    while (pos <= query.size())
    {
        size_t end = query.find('&', pos);
        if (end == std::string::npos)
            end = query.size();
        std::string part = query.substr(pos, end - pos);
        std::string name = part.substr(0, part.find('='));
        if (_stricmp(name.c_str(), "request") == 0)
            part = "request=RequestGameJob";
        if (!part.empty())
        {
            if (!rebuilt.empty())
                rebuilt += '&';
            rebuilt += part;
        }
        pos = end + 1;
    }
    rebuilt += "&gameId=" + best.id;

    launch = launch.substr(0, valueStart) + urlEncode(base + "?" + rebuilt) + launch.substr(valueEnd);
    summary = best.city + " (about " + std::to_string(best.ping) + " ms, " + std::to_string(best.playing) + "/" + std::to_string(best.maxPlayers) + " players)";
    return true;
}