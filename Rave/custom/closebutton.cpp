#include "colors.hpp"

auto items::closeButton(const std::string& id, const _V2& size) noexcept -> bool
{
	ImGuiWindow* window = GetCurrentWindow();

	_V2 pos = window->DC.CursorPos;
	bool r = InvisibleButton(id.c_str(), size);
	bool hov = IsItemHovered();

	ImU32 col = _CO(hov ? colors::Lwhite : colors::Info);
	ImDrawList* dl = window->DrawList;

	const float cx = pos.x + size.x * 0.5f;
	const float cy = pos.y + size.y * 0.5f;
	const float arm = std::min(size.x, size.y) * 0.5f - dpi::S(1.5f);
	const float half = std::max(0.5f, 0.75f * dpi::scale);
	const float o = half * 0.70710678f;

	dl->AddQuadFilled(
		{ cx - arm - o, cy - arm + o },
		{ cx - arm + o, cy - arm - o },
		{ cx + arm + o, cy + arm - o },
		{ cx + arm - o, cy + arm + o },
		col
	);
	dl->AddQuadFilled(
		{ cx + arm + o, cy - arm + o },
		{ cx - arm + o, cy + arm + o },
		{ cx - arm - o, cy + arm - o },
		{ cx + arm - o, cy - arm - o },
		col
	);

	return r;
}