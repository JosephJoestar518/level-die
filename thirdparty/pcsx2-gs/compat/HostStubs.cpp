// Host/VM functions PCSX2's GS calls, provided by the port instead of the rest of PCSX2 (docs/GS_PCSX2.md, phase 1).
// Most are empty: no OSD, no dumps, no video capture, no texture replacement yet. PCSX2 is GPL-3; so is this file.
#include "pcsx2gs_host.h"

#include "Config.h"
#include "Counters.h"
#include "GS.h"
#include "GS/GS.h"
#include "GS/GSCapture.h"
#include "GS/GSDump.h"
#include "GS/GSPng.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "GSDumpReplayer.h"
#include "Host.h"
#include "ImGui/FullscreenUI.h"
#include "ImGui/ImGuiManager.h"
#include "Memory.h"
#include "MemoryTypes.h"
#include "MTGS.h"
#include "PerformanceMetrics.h"
#include "R5900.h"
#include "VMManager.h"
#include "common/CrashHandler.h"
#include "common/Image.h"
#include "imgui.h"
#include "imgui_freetype.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <filesystem>
#include <cstdio>
#include <mutex>
#include <string>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

namespace
{
    WindowInfo g_window;
    double g_verticalFrequency = 59.94;

    // On-screen text (set_osd), drawn by ImGuiManager::RenderOSD on the GS thread.
    std::mutex g_osdMutex;
    std::string g_osdTop;
    std::string g_osdBottom;
    uint32_t g_osdTopRgba = 0;
    float g_osdTopAlpha = 1.0f;
    ImFont *g_osdFont = nullptr;

    std::string g_textureSerial; // SetTextureFolder: the pack folder's name

    // In-game menu (set_menu / menu_input): drawn by RenderOSD on the GS thread, input applied in NewFrame.
    std::mutex g_menuMutex;
    Pcsx2GsMenuFn g_menuDraw = nullptr;
    void *g_menuUser = nullptr;
    Pcsx2GsMenuInput g_menuInput{};
    Pcsx2GsOverlayFn g_overlayDraw = nullptr; // set_overlay, under g_menuMutex
    void *g_overlayUser = nullptr;
    float g_menuWheel = 0.0f;

    void ApplyMenuStyle();
    float g_menuScale = 1.0f;   // SetMenuScale (GS thread, from the options)
    float g_styledScale = 0.0f; // the scale the style's sizes were made for

    int UiBeginWindow(const char *title, int *open, float width, float height)
    {
        // Text, spacing and window follow the window's size (sized for ~900 lines, so 4K is 2.4 times that), times the
        // owner's menu size; never larger than the screen. A new size re-centres the window.
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float scale = std::clamp(display.y / 900.0f, 0.7f, 3.0f) * g_menuScale;
        const ImGuiCond cond = scale != g_styledScale ? ImGuiCond_Always : ImGuiCond_Appearing;
        if (scale != g_styledScale)
        {
            ApplyMenuStyle();
            ImGui::GetStyle().ScaleAllSizes(scale);
            g_styledScale = scale;
        }
        ImGui::GetStyle().FontScaleMain = scale;
        width = std::min(width * scale, display.x - 24.0f);
        height = std::min(height * scale, display.y - 24.0f);
        ImGui::SetNextWindowSize(ImVec2(width, height), cond);
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), cond, ImVec2(0.5f, 0.5f));
        bool keep = open ? *open != 0 : true;
        const bool visible = ImGui::Begin(title, open ? &keep : nullptr, ImGuiWindowFlags_NoCollapse);
        if (open)
            *open = keep ? 1 : 0;
        return visible ? 1 : 0;
    }
    void UiEndWindow() { ImGui::End(); }
    // L1 and R1 change the tab: the bar's tabs are counted as they are drawn, and the wanted one is selected next time.
    int g_tabIndex = 0, g_tabCount = 0, g_tabSelected = 0, g_tabWanted = -1;
    int UiBeginTabBar(const char *id)
    {
        if (g_tabCount > 0 && ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false))
            g_tabWanted = (g_tabSelected + g_tabCount - 1) % g_tabCount;
        else if (g_tabCount > 0 && ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false))
            g_tabWanted = (g_tabSelected + 1) % g_tabCount;
        g_tabIndex = 0;
        return ImGui::BeginTabBar(id) ? 1 : 0;
    }
    void UiEndTabBar() { ImGui::EndTabBar(); }
    int UiBeginTab(const char *label)
    {
        const int index = g_tabIndex++;
        g_tabCount = g_tabIndex;
        const ImGuiTabItemFlags flags = index == g_tabWanted ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
        const bool open = ImGui::BeginTabItem(label, nullptr, flags);
        if (index == g_tabWanted)
            g_tabWanted = -1;
        if (open)
            g_tabSelected = index;
        return open ? 1 : 0;
    }
    void UiEndTab() { ImGui::EndTabItem(); }
    void UiText(const char *text) { ImGui::TextUnformatted(text ? text : ""); }
    void UiTextWrapped(const char *text) { ImGui::TextWrapped("%s", text ? text : ""); }
    void UiTextDisabled(const char *text)
    {
        ImGui::PushTextWrapPos(0.0f); // long descriptions wrap to the window
        ImGui::TextDisabled("%s", text ? text : "");
        ImGui::PopTextWrapPos();
    }
    void UiTextColored(uint32_t rgba, const char *text)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(rgba));
        ImGui::TextUnformatted(text ? text : "");
        ImGui::PopStyleColor();
    }
    void UiHeading(const char *text)
    {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
        ImGui::TextUnformatted(text ? text : "");
        ImGui::PopFont();
    }
    int UiCheckbox(const char *label, int *value)
    {
        bool checked = value && *value != 0;
        const bool changed = ImGui::Checkbox(label, &checked);
        if (value)
            *value = checked ? 1 : 0;
        return changed ? 1 : 0;
    }
    int UiButton(const char *label) { return ImGui::Button(label) ? 1 : 0; }
    void UiSameLine() { ImGui::SameLine(); }
    void UiSeparator() { ImGui::Separator(); }
    void UiSpacing() { ImGui::Spacing(); }
    int UiBeginChild(const char *id, float width, float height)
    {
        return ImGui::BeginChild(id, ImVec2(width, height), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened) ? 1 : 0;
    }
    void UiEndChild() { ImGui::EndChild(); }
    void UiPushId(int id) { ImGui::PushID(id); }
    void UiPopId() { ImGui::PopID(); }
    int UiCombo(const char *label, int *current, const char *const *items, int count)
    {
        int value = current ? *current : 0;
        const bool changed = ImGui::Combo(label, &value, items, count);
        if (current)
            *current = value;
        return changed ? 1 : 0;
    }
    int UiRadio(const char *label, int active) { return ImGui::RadioButton(label, active != 0) ? 1 : 0; }
    int UiSmallButton(const char *label) { return ImGui::SmallButton(label) ? 1 : 0; }
    void UiSeparatorText(const char *text) { ImGui::SeparatorText(text ? text : ""); }
    void UiIndent() { ImGui::Indent(); }
    void UiUnindent() { ImGui::Unindent(); }
    void UiSetNextWidth(float width)
    {
        if (width > 0.0f)
            ImGui::SetNextItemWidth(width * ImGui::GetStyle().FontScaleMain);
    }
    void UiBeginDisabled(int disabled) { ImGui::BeginDisabled(disabled != 0); }
    void UiEndDisabled() { ImGui::EndDisabled(); }

    // ---- version 3: one screen ------------------------------------------------------------------------------------
    constexpr ImU32 kEmber = IM_COL32(214, 32, 20, 255), kEmberDark = IM_COL32(92, 14, 10, 255), kHot = IM_COL32(255, 132, 48, 255);
    constexpr ImU32 kBone = IM_COL32(240, 226, 208, 255), kAsh = IM_COL32(164, 150, 138, 255), kCoal = IM_COL32(15, 12, 12, 245);
    constexpr ImU32 kPanel = IM_COL32(28, 22, 22, 255), kPanelHot = IM_COL32(52, 30, 27, 255), kGroove = IM_COL32(66, 54, 52, 255);
    float U(float v) { return v * ImGui::GetStyle().FontScaleMain; }
    bool g_focusFirst = false; // a new page: its first row gets the focus
    std::string g_bodyTitle;

    void DrawSized(ImDrawList *list, float size, ImVec2 at, ImU32 color, const char *text)
    {
        list->AddText(ImGui::GetFont(), size, at, color, text);
    }
    ImVec2 SizedText(float size, const char *text) { return ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, text); }

    int UiBeginScreen(const char *brand, const char *sub, int *open)
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        // Sized for 720 lines of text and controls; a narrow window (4:3 at 640 x 480) gets a smaller size that still fits.
        const float scale = std::clamp(std::min(display.y / 710.0f, display.x / 1040.0f), 0.55f, 3.5f) * g_menuScale;
        if (scale != g_styledScale)
        {
            ApplyMenuStyle();
            ImGui::GetStyle().ScaleAllSizes(scale);
            g_styledScale = scale;
        }
        ImGui::GetStyle().FontScaleMain = scale;
        ImDrawList *back = ImGui::GetBackgroundDrawList();
        back->AddRectFilled(ImVec2(0, 0), display, IM_COL32(6, 3, 3, 150)); // the game stays visible around the panel
        const ImVec2 size(std::min(1180.0f * scale, display.x * 0.94f), std::min(700.0f * scale, display.y * 0.92f));
        ImGui::SetNextWindowSize(size, ImGuiCond_Always);
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, kCoal);
        ImGui::PushStyleColor(ImGuiCol_Border, kEmberDark);
        const bool visible = ImGui::Begin("##screen", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                                    ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();
        ImDrawList *list = ImGui::GetWindowDrawList();
        const ImVec2 at = ImGui::GetWindowPos();
        // The head: the name over a torn red stroke, as the logo has it.
        const float head = U(74.0f);
        list->AddRectFilledMultiColor(at, ImVec2(at.x + size.x, at.y + head), IM_COL32(74, 12, 8, 255), IM_COL32(24, 10, 9, 255), IM_COL32(15, 12, 12, 255),
                                      IM_COL32(40, 10, 8, 255));
        const ImVec2 stroke[4] = {{at.x, at.y + head - U(5)}, {at.x + size.x * 0.62f, at.y + head - U(2.5f)}, {at.x + size.x * 0.60f, at.y + head}, {at.x, at.y + head}};
        list->AddConvexPolyFilled(stroke, 4, kEmber);
        DrawSized(list, U(34.0f), ImVec2(at.x + U(26) + U(2), at.y + U(17) + U(2)), kEmber, brand ? brand : "");
        DrawSized(list, U(34.0f), ImVec2(at.x + U(26), at.y + U(17)), kBone, brand ? brand : "");
        if (sub && *sub)
            DrawSized(list, U(15.0f), ImVec2(at.x + U(34) + SizedText(U(34.0f), brand).x, at.y + U(33)), kAsh, sub);
        ImGui::SetCursorPos(ImVec2(size.x - U(54), U(20)));
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 0, 0, 0));
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        if (ImGui::Button("X##close", ImVec2(U(34), U(34))) && open)
            *open = 0;
        ImGui::PopItemFlag();
        ImGui::PopStyleColor();
        ImGui::SetCursorPos(ImVec2(0, head));
        return visible ? 1 : 0;
    }
    void UiEndScreen() { ImGui::End(); }

    void UiBeginSide()
    {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, U(12)));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, U(2)));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(21, 16, 16, 255));
        ImGui::BeginChild("##side", ImVec2(U(228), 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNav); // L1/R1 change the page: left and right are the rows'
    }
    int UiSideItem(const char *label, int selected)
    {
        const ImVec2 size(ImGui::GetContentRegionAvail().x, U(38));
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const bool chosen = ImGui::InvisibleButton(label, size);
        const bool hot = ImGui::IsItemHovered();
        ImDrawList *list = ImGui::GetWindowDrawList();
        if (selected || hot)
        {
            const ImVec2 slash[4] = {at, {at.x + size.x - U(4), at.y}, {at.x + size.x - U(18), at.y + size.y}, {at.x, at.y + size.y}};
            list->AddConvexPolyFilled(slash, 4, selected ? kEmber : kPanelHot);
        }
        DrawSized(list, U(18.0f), ImVec2(at.x + U(26), at.y + (size.y - U(18.0f)) * 0.5f - U(1)), selected ? IM_COL32_WHITE : hot ? kBone : kAsh, label);
        if (selected && g_focusFirst)
            ImGui::SetScrollHereY(0.5f);
        return chosen ? 1 : 0;
    }
    void UiEndSide()
    {
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        ImGui::SameLine(0, 0);
    }

    constexpr float kHelpHeight = 104.0f;
    void UiBeginBody(const char *title, const char *subtitle)
    {
        if (g_bodyTitle != (title ? title : ""))
            g_bodyTitle = title ? title : "", g_focusFirst = true;
        ImGui::BeginGroup();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList *list = ImGui::GetWindowDrawList();
        DrawSized(list, U(27.0f), ImVec2(at.x + U(26), at.y + U(16)), kBone, title ? title : "");
        DrawSized(list, U(15.0f), ImVec2(at.x + U(26), at.y + U(48)), kAsh, subtitle ? subtitle : "");
        ImGui::Dummy(ImVec2(U(10), U(72)));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(22), U(4)));
        ImGui::BeginChild("##body", ImVec2(0, ImGui::GetContentRegionAvail().y - U(kHelpHeight)), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
        ImGui::PopStyleVar();
        if (g_focusFirst)
            ImGui::SetScrollY(0.0f);
    }
    void UiEndBody()
    {
        g_focusFirst = false;
        ImGui::EndChild();
    }

    int UiSetting(Pcsx2GsSetting *row)
    {
        const float height = U(44), width = ImGui::GetContentRegionAvail().x;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (g_focusFirst)
        {
            ImGui::SetKeyboardFocusHere();
            g_focusFirst = false;
        }
        const bool clicked = ImGui::InvisibleButton("##row", ImVec2(width, height), ImGuiButtonFlags_EnableNav);
        const bool focused = ImGui::IsItemFocused(), hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
        const bool dimmed = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
        row->focused = hovered || focused ? 1 : 0;
        ImDrawList *list = ImGui::GetWindowDrawList();
        const ImVec2 end(at.x + width, at.y + height);
        list->AddRectFilled(at, end, hovered || focused ? kPanelHot : kPanel, U(5));
        if (focused || hovered)
            list->AddRectFilled(at, ImVec2(at.x + U(4), end.y), dimmed ? kGroove : kEmber, U(3));
        const ImU32 text = dimmed ? IM_COL32(112, 102, 96, 255) : kBone, accent = dimmed ? kGroove : kEmber;
        const float mid = at.y + height * 0.5f, line = U(18.0f);
        DrawSized(list, line, ImVec2(at.x + U(18), mid - line * 0.55f), text, row->label);
        if (row->badge && *row->badge)
            DrawSized(list, U(13.0f), ImVec2(at.x + U(30) + SizedText(line, row->label).x, mid - U(7)), kHot, row->badge);
        const float right = end.x - U(16);
        int result = 0;
        const ImGuiIO &io = ImGui::GetIO();
        // The chosen row stays whole on the page while a pad or the keys move through it (the mouse scrolls freely).
        if (focused && ImGui::GetIO().NavVisible)
        {
            const float top = ImGui::GetWindowPos().y, bottom = top + ImGui::GetWindowHeight();
            if (at.y < top + U(4))
                ImGui::SetScrollY(ImGui::GetScrollY() - (top + U(4) - at.y));
            else if (at.y + height > bottom - U(4))
                ImGui::SetScrollY(ImGui::GetScrollY() + (at.y + height - bottom + U(4)));
        }
        // Left and right are the row's own: without this the menu also moved its selection with them.
        if (focused)
            for (const ImGuiKey key : {ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight})
                ImGui::SetKeyOwner(key, ImGui::GetItemID());
        const bool left = focused && (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft));
        const bool more = focused && (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight));
        if (row->kind == PCSX2GS_ROW_TOGGLE)
        {
            const float w = U(46), h = U(24), x = right - w, y = mid - h * 0.5f;
            list->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), row->on ? accent : kGroove, h * 0.5f);
            list->AddCircleFilled(ImVec2(row->on ? x + w - h * 0.5f : x + h * 0.5f, mid), h * 0.36f, dimmed ? kAsh : IM_COL32_WHITE);
            const char *state = row->on ? "On" : "Off";
            DrawSized(list, U(16.0f), ImVec2(x - U(12) - SizedText(U(16.0f), state).x, mid - U(9)), row->on && !dimmed ? kBone : kAsh, state);
            if (clicked || (left && row->on) || (more && !row->on))
                result = 1;
        }
        else if (row->kind == PCSX2GS_ROW_CHOICE)
        {
            const float w = std::min(U(310), width * 0.46f), x = right - w;
            const ImVec2 shown = SizedText(U(16.0f), row->value);
            list->PushClipRect(ImVec2(x + U(20), at.y), ImVec2(right - U(20), end.y), true);
            DrawSized(list, U(16.0f), ImVec2(std::max(x + U(24), x + (w - shown.x) * 0.5f), mid - U(9)), text, row->value);
            list->PopClipRect();
            const auto arrow = [&](float ax, float way) {
                const bool over = hovered && std::abs(io.MousePos.x - ax) < U(18);
                list->AddTriangleFilled(ImVec2(ax + way * U(6), mid), ImVec2(ax - way * U(4), mid - U(7)), ImVec2(ax - way * U(4), mid + U(7)), over ? kHot : accent);
            };
            arrow(x + U(8), -1.0f);
            arrow(right - U(8), 1.0f);
            if (clicked)
                result = hovered && io.MousePos.x >= x && io.MousePos.x < x + w * 0.5f ? -1 : 1;
            else if (left || more)
                result = left ? -1 : 1;
        }
        else if (row->kind == PCSX2GS_ROW_SLIDER)
        {
            const float w = std::min(U(230), width * 0.34f), x = right - w - U(62);
            const float share = std::clamp(row->fraction, 0.0f, 1.0f);
            list->AddRectFilled(ImVec2(x, mid - U(3)), ImVec2(x + w, mid + U(3)), kGroove, U(3));
            list->AddRectFilled(ImVec2(x, mid - U(3)), ImVec2(x + w * share, mid + U(3)), accent, U(3));
            list->AddCircleFilled(ImVec2(x + w * share, mid), U(9), dimmed ? kAsh : IM_COL32_WHITE);
            const ImVec2 shown = SizedText(U(16.0f), row->value);
            DrawSized(list, U(16.0f), ImVec2(right - shown.x, mid - U(9)), text, row->value);
            // The mouse drags anywhere along the track; the row's own click (a controller's A) does nothing.
            if (ImGui::IsItemActive() && ImGui::IsMouseDown(0) && io.MouseClickedPos[0].x > x - U(14) && io.MouseClickedPos[0].x < x + w + U(14))
            {
                row->fraction = std::clamp((io.MousePos.x - x) / w, 0.0f, 1.0f);
                result = 2;
            }
            else if (left || more)
                result = left ? -1 : 1;
        }
        else
        {
            const ImVec2 shown = SizedText(U(15.0f), row->value);
            const float from = at.x + width * 0.36f;
            list->PushClipRect(ImVec2(from, at.y), end, true); // too long: its end is what tells folders apart
            DrawSized(list, U(15.0f), ImVec2(right - shown.x, mid - U(8)), kAsh, row->value);
            list->PopClipRect();
            result = clicked ? 1 : left ? -1 : 0;
        }
        ImGui::SetCursorScreenPos(ImVec2(at.x, end.y + U(5)));
        ImGui::Dummy(ImVec2(0, 0));
        return dimmed ? 0 : result;
    }

    void UiHelpBox(const char *title, const char *text, const char *hints)
    {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        ImDrawList *list = ImGui::GetWindowDrawList();
        list->AddLine(ImVec2(at.x + U(22), at.y), ImVec2(at.x + width - U(22), at.y), kEmberDark, U(1.5f));
        if (title && *title)
            DrawSized(list, U(16.0f), ImVec2(at.x + U(26), at.y + U(8)), kHot, title);
        if (text && *text)
        {
            list->PushClipRect(at, ImVec2(at.x + width, at.y + U(kHelpHeight - 24.0f)), true);
            list->AddText(ImGui::GetFont(), U(14.5f), ImVec2(at.x + U(26), at.y + U(28)), kAsh, text, nullptr, width - U(52));
            list->PopClipRect();
        }
        if (hints && *hints)
            DrawSized(list, U(13.0f), ImVec2(at.x + width - U(24) - SizedText(U(13.0f), hints).x, at.y + U(8)), kAsh, hints);
        ImGui::EndGroup();
    }
    int UiTabStep()
    {
        return ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) ? -1 : ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) ? 1 : 0;
    }
    int UiBackPressed()
    {
        if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
            return 0;
        return ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ? 1 : 0;
    }

    const Pcsx2GsUi g_ui = {3u, UiBeginWindow, UiEndWindow, UiBeginTabBar, UiEndTabBar, UiBeginTab, UiEndTab, UiText,
                            UiTextWrapped, UiTextDisabled, UiTextColored, UiHeading, UiCheckbox, UiButton, UiSameLine,
                            UiSeparator, UiSpacing, UiBeginChild, UiEndChild, UiPushId, UiPopId, UiCombo, UiRadio,
                            UiSmallButton, UiSeparatorText, UiIndent, UiUnindent, UiSetNextWidth, UiBeginDisabled,
                            UiEndDisabled, UiBeginScreen, UiEndScreen, UiBeginSide, UiSideItem, UiEndSide, UiBeginBody, UiEndBody,
                            UiSetting, UiHelpBox, UiTabStep, UiBackPressed};

    // The menu's look: the logo's colors (coal, ember red, bone), the same as the launcher's.
    void ApplyMenuStyle()
    {
        ImGui::StyleColorsDark();
        ImGuiStyle &style = ImGui::GetStyle();
        style.WindowRounding = 4.0f;
        style.FrameRounding = 3.0f;
        style.TabRounding = 3.0f;
        style.WindowPadding = ImVec2(16.0f, 14.0f);
        style.ItemSpacing = ImVec2(10.0f, 8.0f);
        ImVec4 *colors = style.Colors;
        const auto color = [](ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); };
        const ImVec4 ember = color(IM_COL32(214, 32, 20, 255)), dark = color(IM_COL32(92, 14, 10, 255)), panel = color(IM_COL32(38, 30, 30, 255)),
                     panelHot = color(IM_COL32(70, 36, 32, 255)), hot = color(IM_COL32(255, 132, 48, 255));
        colors[ImGuiCol_WindowBg] = colors[ImGuiCol_PopupBg] = color(IM_COL32(18, 14, 14, 250));
        colors[ImGuiCol_Text] = color(IM_COL32(240, 226, 208, 255));
        colors[ImGuiCol_TextDisabled] = color(IM_COL32(164, 150, 138, 255));
        colors[ImGuiCol_TitleBg] = colors[ImGuiCol_TitleBgCollapsed] = colors[ImGuiCol_TitleBgActive] = dark;
        colors[ImGuiCol_Tab] = colors[ImGuiCol_Button] = colors[ImGuiCol_FrameBg] = panel;
        colors[ImGuiCol_TabHovered] = colors[ImGuiCol_ButtonHovered] = colors[ImGuiCol_FrameBgHovered] = colors[ImGuiCol_HeaderHovered] = panelHot;
        colors[ImGuiCol_TabSelected] = colors[ImGuiCol_ButtonActive] = colors[ImGuiCol_Header] = colors[ImGuiCol_HeaderActive] = colors[ImGuiCol_FrameBgActive] = dark;
        colors[ImGuiCol_CheckMark] = hot;
        colors[ImGuiCol_NavCursor] = colors[ImGuiCol_TabSelectedOverline] = ember;
        colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
        colors[ImGuiCol_ScrollbarGrab] = color(IM_COL32(66, 54, 52, 255));
        colors[ImGuiCol_ScrollbarGrabHovered] = colors[ImGuiCol_ScrollbarGrabActive] = ember;
        style.WindowBorderSize = 1.5f;
        style.ScrollbarSize = 10.0f;
        colors[ImGuiCol_Border] = color(IM_COL32(66, 40, 36, 255));
        colors[ImGuiCol_Separator] = color(IM_COL32(92, 40, 34, 255));
    }

    // The latest menu input as ImGui events (ImGui drops the ones that repeat the current state).
    void ApplyMenuInput()
    {
        Pcsx2GsMenuInput input;
        float wheel;
        bool active;
        {
            std::lock_guard<std::mutex> lock(g_menuMutex);
            input = g_menuInput;
            wheel = g_menuWheel;
            g_menuWheel = 0.0f;
            active = g_menuDraw != nullptr;
        }
        ImGuiIO &io = ImGui::GetIO();
        if (!active)
            input = Pcsx2GsMenuInput{-FLT_MAX, -FLT_MAX};
        io.AddMousePosEvent(input.mouse_x, input.mouse_y);
        for (int button = 0; button < 3; ++button)
            io.AddMouseButtonEvent(button, (input.mouse_buttons >> button) & 1u);
        if (wheel != 0.0f)
            io.AddMouseWheelEvent(0.0f, wheel);
        const auto key = [&](ImGuiKey imguiKey, uint32_t bits, uint32_t bit) { io.AddKeyEvent(imguiKey, (bits & bit) != 0u); };
        key(ImGuiKey_UpArrow, input.keys, PCSX2GS_KEY_UP);
        key(ImGuiKey_DownArrow, input.keys, PCSX2GS_KEY_DOWN);
        key(ImGuiKey_LeftArrow, input.keys, PCSX2GS_KEY_LEFT);
        key(ImGuiKey_RightArrow, input.keys, PCSX2GS_KEY_RIGHT);
        key(ImGuiKey_Enter, input.keys, PCSX2GS_KEY_ENTER);
        key(ImGuiKey_Space, input.keys, PCSX2GS_KEY_SPACE);
        key(ImGuiKey_Escape, input.keys, PCSX2GS_KEY_ESCAPE);
        key(ImGuiKey_Tab, input.keys, PCSX2GS_KEY_TAB);
        key(ImGuiMod_Shift, input.keys, PCSX2GS_KEY_SHIFT);
        key(ImGuiMod_Ctrl, input.keys, PCSX2GS_KEY_CTRL);
        key(ImGuiKey_GamepadDpadUp, input.pad, PCSX2GS_PAD_UP);
        key(ImGuiKey_GamepadDpadDown, input.pad, PCSX2GS_PAD_DOWN);
        key(ImGuiKey_GamepadDpadLeft, input.pad, PCSX2GS_PAD_LEFT);
        key(ImGuiKey_GamepadDpadRight, input.pad, PCSX2GS_PAD_RIGHT);
        key(ImGuiKey_GamepadFaceDown, input.pad, PCSX2GS_PAD_ACCEPT);
        key(ImGuiKey_GamepadFaceRight, input.pad, PCSX2GS_PAD_BACK);
        key(ImGuiKey_GamepadL1, input.pad, PCSX2GS_PAD_L1);
        key(ImGuiKey_GamepadR1, input.pad, PCSX2GS_PAD_R1);
    }
}

void pcsx2gs::SetMenu(Pcsx2GsMenuFn draw, void *user)
{
    std::lock_guard<std::mutex> lock(g_menuMutex);
    g_menuDraw = draw;
    g_menuUser = user;
}

void pcsx2gs::SetMenuScale(float scale)
{
    g_menuScale = scale > 0.0f ? std::clamp(scale, 0.5f, 2.0f) : 1.0f;
}

void pcsx2gs::MenuInput(const Pcsx2GsMenuInput *input)
{
    if (!input)
        return;
    std::lock_guard<std::mutex> lock(g_menuMutex);
    g_menuWheel += input->wheel;
    g_menuInput = *input;
}

void pcsx2gs::SetOsd(const char *top, uint32_t topRgba, float topAlpha, const char *bottom)
{
    std::lock_guard<std::mutex> lock(g_osdMutex);
    g_osdTop = top ? top : "";
    g_osdBottom = bottom ? bottom : "";
    g_osdTopRgba = topRgba;
    g_osdTopAlpha = std::clamp(topAlpha, 0.0f, 1.0f);
}

void pcsx2gs::SetRenderWindow(const WindowInfo &window)
{
    g_window = window;
}

void pcsx2gs::SetFolders(const std::string &resources, const std::string &cache)
{
    EmuFolders::Resources = resources;
    EmuFolders::Cache = cache;
}

void pcsx2gs::SetTextureFolder(const std::string &folder)
{
    std::filesystem::path path(folder);
    while (!path.empty() && !path.has_filename())
        path = path.parent_path();
    if (path.filename() == "replacements")
        path = path.parent_path();
    EmuFolders::Textures = path.parent_path().string();
    g_textureSerial = path.filename().string();
}

namespace
{
    bool g_mainTexturePack = true;
    std::vector<std::string> g_modTextureFolders;
}

void pcsx2gs::SetTexturePacks(bool mainPack, const std::vector<std::string> &modFolders)
{
    g_mainTexturePack = mainPack;
    g_modTextureFolders = modFolders;
}

bool pcsx2gs::MainTexturePackOn()
{
    return g_mainTexturePack;
}

const std::vector<std::string> &pcsx2gs::ModTextureFolders()
{
    return g_modTextureFolders;
}

void pcsx2gs::SetVerticalFrequency(double hz)
{
    g_verticalFrequency = hz;
}

// --- configuration and emulator state the GS reads ---
Pcsx2Config EmuConfig;
bool FMVstarted = false;
alignas(16) cpuRegistersPack _cpuRegistersPack;
alignas(__pagealignsize) u8 eeHw[Ps2MemSize::Hardware];

namespace EmuFolders
{
    std::string Cache;
    std::string Logs;
    std::string Resources;
    std::string Snapshots;
    std::string Textures;
    std::string Videos;
}

Pcsx2Config::Pcsx2Config()
{
    bitset = 0;
}

Pcsx2Config::PadOptions::PadOptions()
{
    bitset = 0;
}

double GetVerticalFrequency()
{
    return g_verticalFrequency;
}

const char *ReportVideoMode()
{
    return "NTSC";
}

const char *ReportInterlaceMode()
{
    return "Progressive";
}

// The software renderer's JIT code lives in PCSX2's code reservation; here only that part (64 MB) exists.
u8 *SysMemory::GetCodePtr(size_t offset)
{
    static u8 *base = static_cast<u8 *>(
        VirtualAlloc(nullptr, HostMemoryMap::SWrecSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!base || offset < HostMemoryMap::SWrecOffset || offset > HostMemoryMap::SWrecOffset + HostMemoryMap::SWrecSize)
        return nullptr;
    return base + (offset - HostMemoryMap::SWrecOffset);
}

// --- Host ---
std::string_view Host::TranslateToStringView(const std::string_view context, const std::string_view msg)
{
    return msg;
}

std::string Host::TranslateToString(const std::string_view context, const std::string_view msg)
{
    return std::string(msg);
}

void Host::AddKeyedOSDMessage(std::string key, std::string message, float duration)
{
    std::fprintf(stderr, "[pcsx2-gs] %s\n", message.c_str());
}

void Host::AddIconOSDMessage(std::string key, const char *icon, const std::string_view message, float duration)
{
    std::fprintf(stderr, "[pcsx2-gs] %.*s\n", static_cast<int>(message.size()), message.data());
}

void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
    std::fprintf(stderr, "[pcsx2-gs] %.*s: %.*s\n", static_cast<int>(title.size()), title.data(), static_cast<int>(message.size()),
                 message.data());
}

void Host::RunOnCPUThread(std::function<void()> function, bool block)
{
    function();
}

bool Host::GetBaseBoolSettingValue(const char *section, const char *key, bool default_value)
{
    return default_value;
}

std::string Host::GetStringSettingValue(const char *section, const char *key, const char *default_value)
{
    return default_value ? default_value : "";
}

std::optional<WindowInfo> Host::AcquireRenderWindow(bool recreate_window)
{
    return g_window;
}

void Host::BeginPresentFrame()
{
}

void Host::ReleaseRenderWindow()
{
}

bool Host::IsFullscreen()
{
    return false;
}

void Host::SetFullscreen(bool enabled)
{
}

// --- VM / GS thread ---
bool VMManager::HasValidVM()
{
    return true;
}

// The texture replacement folder is <EmuFolders::Textures>/<serial>/replacements; with SetTextureFolder the serial is
// the name of the folder given (a pack folder named anything, e.g. kept beside PCSX2's own).
std::string VMManager::GetDiscSerial()
{
    return g_textureSerial.empty() ? std::string("SLUS-21503") : g_textureSerial;
}

std::string VMManager::GetTitle(bool prefer_en)
{
    return "God Hand";
}

u32 VMManager::GetDiscCRC()
{
    return 0u;
}

const std::vector<u32> &VMManager::Internal::GetSoftwareRendererProcessorList()
{
    static const std::vector<u32> none;
    return none;
}

void MTGS::WaitGS(bool syncRegs, bool weakWait, bool isMTVU)
{
}

void MTGS::RunOnGSThread(AsyncCallType func)
{
    func();
}

void MTGS::ApplySettings()
{
}

void MTGS::ToggleSoftwareRendering()
{
}

bool GSDumpReplayer::IsReplayingDump()
{
    return false;
}

bool GSDumpReplayer::IsRunner()
{
    return false;
}

void GSDumpReplayer::RenderUI()
{
}

void GSDumpReplayer::UpdateGSStats()
{
}

void CrashHandler::WriteDumpForCaller()
{
}

// --- performance metrics ---
void PerformanceMetrics::Update(bool gs_register_write, bool fb_blit, bool is_skipping_present)
{
}

void PerformanceMetrics::OnGPUPresent(float gpu_time, u64 vs_invocations, u64 ps_invocations)
{
}

void PerformanceMetrics::SetGSSWThreadCount(u32 count)
{
}

void PerformanceMetrics::SetGSSWThread(u32 index, Threading::ThreadHandle thread)
{
}

PerformanceMetrics::InternalFPSMethod PerformanceMetrics::GetInternalFPSMethod()
{
    return InternalFPSMethod::None;
}

void PerformanceMetrics::StartSavingMetrics(u32 seconds)
{
}

bool PerformanceMetrics::IsSavingMetrics()
{
    return false;
}

void PerformanceMetrics::DumpSavedMetrics()
{
}

// --- ImGui: the devices draw ImGui's lists at every present, so a context and a frame must exist. No OSD yet: the
// lists stay empty (ImGuiManager.cpp of PCSX2 also loads its fonts, styles and the OSD, left out here).
bool ImGuiManager::Initialize()
{
    if (!ImGui::GetCurrentContext())
    {
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures |
                           ImGuiBackendFlags_HasGamepad;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        ApplyMenuStyle();
        io.DisplayFramebufferScale = ImVec2(1, 1);
        // The OSD font: PCSX2's Roboto when resources/fonts has it, else ImGui's built-in one.
        const std::string roboto = EmuFolders::Resources + "/fonts/Roboto-Regular.ttf";
        g_osdFont = GetFileAttributesA(roboto.c_str()) != INVALID_FILE_ATTRIBUTES ? io.Fonts->AddFontFromFileTTF(roboto.c_str(), 20.0f) : nullptr;
        if (!g_osdFont)
            g_osdFont = io.Fonts->AddFontDefault();
    }
    WindowResized();
    NewFrame();
    return true;
}

void ImGuiManager::Shutdown(bool clear_state)
{
    if (ImGui::GetCurrentContext())
        ImGui::DestroyContext();
}

void ImGuiManager::WindowResized()
{
    if (ImGui::GetCurrentContext())
        ImGui::GetIO().DisplaySize = ImVec2(static_cast<float>(std::max(1u, g_window.surface_width)),
                                            static_cast<float>(std::max(1u, g_window.surface_height)));
}

void ImGuiManager::RequestScaleUpdate()
{
}

void ImGuiManager::ReloadFonts()
{
}

void ImGuiManager::NewFrame()
{
    ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
    ApplyMenuInput();
    ImGui::NewFrame();
}

void ImGuiManager::SkipFrame()
{
    ImGui::EndFrame();
    NewFrame();
}

// The port's overlays (the host loop draws them with raylib under its own GS): a message box at the top left
// (save-state messages, notes) and the F3 FPS line at the bottom left, sized like the raylib ones.
void pcsx2gs::SetOverlay(Pcsx2GsOverlayFn draw, void *user)
{
    std::lock_guard<std::mutex> lock(g_menuMutex);
    g_overlayDraw = draw;
    g_overlayUser = user;
}

void ImGuiManager::RenderOSD()
{
    Pcsx2GsMenuFn menu;
    void *menuUser;
    Pcsx2GsOverlayFn overlay;
    void *overlayUser;
    {
        std::lock_guard<std::mutex> lock(g_menuMutex);
        menu = g_menuDraw;
        menuUser = g_menuUser;
        overlay = g_overlayDraw;
        overlayUser = g_overlayUser;
    }
    if (overlay)
    {
        Pcsx2GsDraw draw{};
        draw.width = ImGui::GetIO().DisplaySize.x;
        draw.height = ImGui::GetIO().DisplaySize.y;
        draw.line = [](float x0, float y0, float x1, float y1, uint32_t rgba, float thickness)
        { ImGui::GetBackgroundDrawList()->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), rgba, thickness); };
        draw.circle = [](float x, float y, float radius, uint32_t rgba)
        { ImGui::GetBackgroundDrawList()->AddCircleFilled(ImVec2(x, y), radius, rgba); };
        overlay(&draw, overlayUser);
    }
    if (menu)
        menu(&g_ui, menuUser);

    std::string top, bottom;
    uint32_t topRgba;
    float topAlpha;
    {
        std::lock_guard<std::mutex> lock(g_osdMutex);
        top = g_osdTop;
        bottom = g_osdBottom;
        topRgba = g_osdTopRgba;
        topAlpha = g_osdTopAlpha;
    }
    if ((top.empty() || topAlpha <= 0.0f) && bottom.empty())
        return;
    ImDrawList *list = ImGui::GetForegroundDrawList();
    ImFont *font = g_osdFont ? g_osdFont : ImGui::GetFont();
    const float height = ImGui::GetIO().DisplaySize.y;
    const float size = std::max(16.0f, std::floor(height / 36.0f));
    const auto box = [&](const std::string &text, float x, float y, ImU32 background, ImU32 foreground)
    {
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
        list->AddRectFilled(ImVec2(x - 8.0f, y - 6.0f), ImVec2(x + extent.x + 8.0f, y + extent.y + 6.0f), background);
        list->AddText(font, size, ImVec2(x, y), foreground, text.c_str());
    };
    if (!top.empty() && topAlpha > 0.0f)
    {
        const auto channel = [&](int shift) { return static_cast<int>((topRgba >> shift) & 0xFFu); };
        const int alpha = static_cast<int>(channel(24) * topAlpha);
        box(top, 24.0f, 20.0f, IM_COL32(channel(0), channel(8), channel(16), alpha),
            IM_COL32(255, 255, 255, static_cast<int>(255 * topAlpha)));
    }
    if (!bottom.empty())
        box(bottom, 16.0f, height - size - 20.0f, IM_COL32(0, 0, 0, 153), IM_COL32(255, 255, 255, 255));
}

void FullscreenUI::Render()
{
}

const ImFontLoader *ImGuiFreeType::GetFontLoader()
{
    return nullptr;
}

// --- GS dumps, video capture, PNG snapshots (left out) ---
std::unique_ptr<GSDumpBase> GSDumpBase::CreateUncompressedDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                               u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                               const GSPrivRegSet *regs)
{
    return nullptr;
}

std::unique_ptr<GSDumpBase> GSDumpBase::CreateXzDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                     u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                     const GSPrivRegSet *regs)
{
    return nullptr;
}

std::unique_ptr<GSDumpBase> GSDumpBase::CreateZstDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                      u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                      const GSPrivRegSet *regs)
{
    return nullptr;
}

void GSDumpBase::ReadFIFO(u32 size)
{
}

void GSDumpBase::Transfer(int index, const u8 *mem, size_t size)
{
}

bool GSDumpBase::VSync(int field, bool last, const GSPrivRegSet *regs)
{
    return false;
}

bool GSCapture::BeginCapture(float fps, GSVector2i recommendedResolution, float aspect, std::string filename)
{
    return false;
}

bool GSCapture::DeliverVideoFrame(GSTexture *stex)
{
    return false;
}

void GSCapture::EndCapture()
{
}

bool GSCapture::IsCapturing()
{
    return false;
}

bool GSCapture::IsCapturingVideo()
{
    return false;
}

GSVector2i GSCapture::GetSize()
{
    return GSVector2i(0, 0);
}

std::string GSCapture::GetNextCaptureFileName()
{
    return {};
}

void GSCapture::Flush()
{
}

bool GSPng::Save(GSPng::Format fmt, const std::string &file, const u8 *image, int w, int h, int pitch, int compression, bool rb_swapped)
{
    return false;
}

RGBA8Image::RGBA8Image() = default;

RGBA8Image::RGBA8Image(RGBA8Image &&move)
    : Image(move)
{
}

bool RGBA8Image::SaveToFile(const char *filename, u8 quality) const
{
    return false;
}
