#pragma once
#include <abc/brand_config.hpp>

#include <Windows.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <vector>

ABC_NAMESPACE_BEGIN

using PlatformWindowRect = std::array<long, 4>;

// Normalize the rectangle union into disjoint horizontal bands before handing
// it to GDI. Repeated CombineRgn rebuilds an ever-growing region for every
// triangle in a skeleton overlay; ExtCreateRegion accepts the whole union once.
inline HRGN CreatePlatformWindowRegion(const std::vector<PlatformWindowRect>& rectangles) {
    struct Edge { long y, left, right; int delta; };
    std::vector<Edge> edges;
    edges.reserve(rectangles.size() * 2);
    for (const auto& r : rectangles) {
        if (r[0] >= r[2] || r[1] >= r[3]) continue;
        edges.push_back({r[1], r[0], r[2], 1});
        edges.push_back({r[3], r[0], r[2], -1});
    }
    if (edges.empty()) return CreateRectRgn(0, 0, 0, 0);
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.y < b.y; });
    std::map<std::pair<long, long>, int> active;
    std::vector<RECT> bands;
    std::vector<std::pair<long, long>> spans;
    std::size_t previousBegin{}, previousCount{};
    for (std::size_t index = 0; index < edges.size();) {
        const long top = edges[index].y;
        do {
            const auto& edge = edges[index++];
            const auto key = std::make_pair(edge.left, edge.right);
            if ((active[key] += edge.delta) == 0) active.erase(key);
        } while (index < edges.size() && edges[index].y == top);
        if (index == edges.size()) break;
        const long bottom = edges[index].y;
        spans.clear();
        for (const auto& [span, count] : active) {
            if (!spans.empty() && span.first <= spans.back().second) {
                spans.back().second = std::max(spans.back().second, span.second);
            } else {
                spans.push_back(span);
            }
        }
        bool extend = previousCount == spans.size() && previousCount != 0;
        for (std::size_t i = 0; extend && i < spans.size(); ++i) {
            const auto& r = bands[previousBegin + i];
            extend = r.bottom == top && r.left == spans[i].first && r.right == spans[i].second;
        }
        if (extend) {
            for (std::size_t i = 0; i < previousCount; ++i) bands[previousBegin + i].bottom = bottom;
        } else {
            previousBegin = bands.size();
            previousCount = spans.size();
            for (const auto& span : spans) bands.push_back({span.first, top, span.second, bottom});
        }
    }
    const auto bytes = sizeof(RGNDATAHEADER) + bands.size() * sizeof(RECT);
    std::vector<DWORD> storage(bytes / sizeof(DWORD));
    auto* data = reinterpret_cast<RGNDATA*>(storage.data());
    data->rdh = {sizeof(RGNDATAHEADER), RDH_RECTANGLES, static_cast<DWORD>(bands.size()),
        static_cast<DWORD>(bands.size() * sizeof(RECT)), bands.front()};
    for (const auto& r : bands) {
        data->rdh.rcBound.left = std::min(data->rdh.rcBound.left, r.left);
        data->rdh.rcBound.right = std::max(data->rdh.rcBound.right, r.right);
        data->rdh.rcBound.bottom = std::max(data->rdh.rcBound.bottom, r.bottom);
    }
    std::memcpy(data->Buffer, bands.data(), bands.size() * sizeof(RECT));
    return ExtCreateRegion(nullptr, static_cast<DWORD>(bytes), data);
}

// SetWindowRgn clips pixels as well as input. Include the foreground/background
// geometry used by windowless plugins, not just ImGui windows. Standalone glass
// uses the solid fallback, so its surfaces are part of this geometry too.
inline std::vector<PlatformWindowRect> BuildPlatformWindowRegions(const ImGuiContext& context) {
    std::vector<PlatformWindowRect> regions;
    const ImGuiViewportP& viewport = *context.Viewports[0];
    const auto append = [&](ImVec2 min, ImVec2 max) {
        min.x = std::max(min.x, viewport.Pos.x);
        min.y = std::max(min.y, viewport.Pos.y);
        max.x = std::min(max.x, viewport.Pos.x + viewport.Size.x);
        max.y = std::min(max.y, viewport.Pos.y + viewport.Size.y);
        if (max.x <= min.x || max.y <= min.y) return;
        regions.push_back({
            static_cast<long>(std::floor(min.x - viewport.Pos.x)),
            static_cast<long>(std::floor(min.y - viewport.Pos.y)),
            static_cast<long>(std::ceil(max.x - viewport.Pos.x)),
            static_cast<long>(std::ceil(max.y - viewport.Pos.y))});
    };
    for (const ImGuiWindow* window : context.Windows) {
        if (!window->Active || window->Hidden ||
            (window->Flags & ImGuiWindowFlags_ChildWindow) != 0) continue;
        append(window->Rect().Min, window->Rect().Max);
    }
    for (int layer = 0; layer != 2; ++layer) {
        if (viewport.BgFgDrawListsLastFrame[layer] != context.FrameCount) continue;
        const ImDrawList& list = *viewport.BgFgDrawLists[layer];
        for (const ImDrawCmd& command : list.CmdBuffer) {
            if (command.UserCallback != nullptr) continue;
            // Keep small overlays exact and bound dense geometry to 16-pixel cells.
            constexpr unsigned kDenseCommandElements = 4096;
            constexpr float kRegionCellSize = 16.0F;
            const bool dense = command.ElemCount >= kDenseCommandElements;
            int columns{};
            int rows{};
            const long empty = (std::numeric_limits<long>::max)();
            std::vector<PlatformWindowRect> cells;
            std::vector<std::size_t> occupied;
            if (dense) {
                columns = static_cast<int>(std::ceil(viewport.Size.x / kRegionCellSize));
                rows = static_cast<int>(std::ceil(viewport.Size.y / kRegionCellSize));
                cells.assign(static_cast<std::size_t>(columns) * rows,
                    PlatformWindowRect{empty, empty, (std::numeric_limits<long>::min)(),
                        (std::numeric_limits<long>::min)()});
            }
            for (unsigned index = 0; index + 2 < command.ElemCount; index += 3) {
                ImVec2 min(command.ClipRect.z, command.ClipRect.w);
                ImVec2 max(command.ClipRect.x, command.ClipRect.y);
                for (unsigned corner = 0; corner != 3; ++corner) {
                    const ImVec2 point = list.VtxBuffer[command.VtxOffset +
                        list.IdxBuffer[command.IdxOffset + index + corner]].pos;
                    min.x = std::min(min.x, point.x);
                    min.y = std::min(min.y, point.y);
                    max.x = std::max(max.x, point.x);
                    max.y = std::max(max.y, point.y);
                }
                min.x = std::max(min.x, command.ClipRect.x);
                min.y = std::max(min.y, command.ClipRect.y);
                max.x = std::min(max.x, command.ClipRect.z);
                max.y = std::min(max.y, command.ClipRect.w);
                min.x = std::max(min.x, viewport.Pos.x);
                min.y = std::max(min.y, viewport.Pos.y);
                max.x = std::min(max.x, viewport.Pos.x + viewport.Size.x);
                max.y = std::min(max.y, viewport.Pos.y + viewport.Size.y);
                if (max.x <= min.x || max.y <= min.y) continue;
                if (!dense) {
                    append(min, max);
                    continue;
                }

                const int firstColumn = static_cast<int>((min.x - viewport.Pos.x) / kRegionCellSize);
                const int lastColumn = std::min(columns - 1,
                    static_cast<int>((max.x - viewport.Pos.x) / kRegionCellSize));
                const int firstRow = static_cast<int>((min.y - viewport.Pos.y) / kRegionCellSize);
                const int lastRow = std::min(rows - 1,
                    static_cast<int>((max.y - viewport.Pos.y) / kRegionCellSize));
                for (int row = firstRow; row <= lastRow; ++row) {
                    const float cellTop = viewport.Pos.y + row * kRegionCellSize;
                    const float cellBottom = std::min(viewport.Pos.y + viewport.Size.y,
                        cellTop + kRegionCellSize);
                    for (int column = firstColumn; column <= lastColumn; ++column) {
                        const float cellLeft = viewport.Pos.x + column * kRegionCellSize;
                        const float cellRight = std::min(viewport.Pos.x + viewport.Size.x,
                            cellLeft + kRegionCellSize);
                        const PlatformWindowRect rect{
                            static_cast<long>(std::floor(std::max(min.x, cellLeft) - viewport.Pos.x)),
                            static_cast<long>(std::floor(std::max(min.y, cellTop) - viewport.Pos.y)),
                            static_cast<long>(std::ceil(std::min(max.x, cellRight) - viewport.Pos.x)),
                            static_cast<long>(std::ceil(std::min(max.y, cellBottom) - viewport.Pos.y))};
                        if (rect[0] >= rect[2] || rect[1] >= rect[3]) continue;
                        auto& cell = cells[static_cast<std::size_t>(row) * columns + column];
                        if (cell[0] == empty) occupied.push_back(
                            static_cast<std::size_t>(row) * columns + column);
                        cell[0] = std::min(cell[0], rect[0]);
                        cell[1] = std::min(cell[1], rect[1]);
                        cell[2] = std::max(cell[2], rect[2]);
                        cell[3] = std::max(cell[3], rect[3]);
                    }
                }
            }
            for (const std::size_t cell : occupied) regions.push_back(cells[cell]);
        }
    }
    std::sort(regions.begin(), regions.end());
    regions.erase(std::unique(regions.begin(), regions.end()), regions.end());
    return regions;
}

ABC_NAMESPACE_END
