#pragma once

#include <abc/brand_config.hpp>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cstring>

ABC_NAMESPACE_BEGIN
namespace ui {

// Centre the visible glyphs, including merged icon fonts, rather than the
// font's ascent/descent box. ImGui still owns button sizing and interaction.
inline void DrawCentredText(const char* label, const ImVec2 min, const ImVec2 max,
    const ImU32 color, const bool hide_after_double_hash = true) {
    ImFont* const font = ImGui::GetFont();
    const float font_size = ImGui::GetFontSize();
    const float scale = font_size / font->FontSize;
    const char* const end = hide_after_double_hash
        ? ImGui::FindRenderedTextEnd(label)
        : label + std::strlen(label);
    ImVec2 ink_min(FLT_MAX, FLT_MAX), ink_max(-FLT_MAX, -FLT_MAX);
    float advance = 0.0f;
    float line_y = 0.0f;
    for (const char* text = label; text < end;) {
        unsigned int codepoint{};
        text += ImTextCharFromUtf8(&codepoint, text, end);
        // Match ImFont::RenderText: LF starts a new line and CR has no ink or advance.
        if (codepoint == '\n') {
            advance = 0.0f;
            line_y += font_size;
            continue;
        }
        if (codepoint == '\r') continue;
        if (codepoint > IM_UNICODE_CODEPOINT_MAX) codepoint = IM_UNICODE_CODEPOINT_INVALID;
        const ImFontGlyph* const glyph = font->FindGlyph(static_cast<ImWchar>(codepoint));
        if (glyph->Visible) {
            ink_min.x = std::min(ink_min.x, advance + glyph->X0 * scale);
            ink_min.y = std::min(ink_min.y, line_y + glyph->Y0 * scale);
            ink_max.x = std::max(ink_max.x, advance + glyph->X1 * scale);
            ink_max.y = std::max(ink_max.y, line_y + glyph->Y1 * scale);
        }
        advance += glyph->AdvanceX * scale;
    }
    if (ink_min.x == FLT_MAX) return;

    ImDrawList* const list = ImGui::GetWindowDrawList();
    const ImVec2 position((min.x + max.x - ink_min.x - ink_max.x) * 0.5f,
        (min.y + max.y - ink_min.y - ink_max.y) * 0.5f);
    // Preserve the item scissor at fractional DPI boundaries. Only batch
    // fitting labels when the entire item is aligned to the pixel grid.
    const ImVec2 origin = ImTrunc(position);
    const bool clip = min.x != ImTrunc(min.x) || min.y != ImTrunc(min.y) ||
        max.x != ImTrunc(max.x) || max.y != ImTrunc(max.y) ||
        origin.x + ink_min.x < min.x || origin.y + ink_min.y < min.y ||
        origin.x + ink_max.x > max.x || origin.y + ink_max.y > max.y;
    if (clip) list->PushClipRect(min, max, true);
    list->AddText(font, font_size, position, color, label, end);
    if (clip) list->PopClipRect();
}

inline bool CentredButton(const char* label, const ImVec2 size = {}) {
    if (ImGui::GetCurrentWindow()->SkipItems) return false;
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor();
    if (ImGui::IsItemVisible()) {
        DrawCentredText(label, ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), color);
    }
    return pressed;
}

inline void SameLineCentredText(const char* text, const ImU32 color, const float spacing) {
    if (ImGui::GetCurrentWindow()->SkipItems) return;
    const ImVec2 frame_min = ImGui::GetItemRectMin();
    const ImVec2 frame_max = ImGui::GetItemRectMax();
    ImGui::SameLine(0.0f, spacing);
    const ImVec2 min(ImGui::GetCursorScreenPos().x, frame_min.y);
    const ImVec2 size(ImGui::CalcTextSize(text).x, frame_max.y - frame_min.y);
    ImGui::SetCursorScreenPos(min);
    // TextUnformatted would inherit the previous input's baseline padding.
    ImGui::Dummy(size);
    if (ImGui::IsItemVisible()) {
        DrawCentredText(text, min, ImVec2(min.x + size.x, frame_max.y), color, false);
    }
}

}  // namespace ui
ABC_NAMESPACE_END
