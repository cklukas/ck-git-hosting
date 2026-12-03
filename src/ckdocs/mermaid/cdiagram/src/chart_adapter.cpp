// ckdiagram — shared boundary from Mermaid chart syntax to cplot
// SPDX-FileCopyrightText: 2026 Dr. Christian Klukas
// SPDX-License-Identifier: MIT

#include "chart_adapter.hpp"
#include <vector>
#include <variant>
#include <algorithm>
#include <numeric>
#include <optional>

#include <string>
#include <utility>

#include <cworks/app_error.hpp>

#include "cdiagram/error.hpp"
#include "style.hpp"

namespace cdiagram::detail {

cplot::Scene render_chart(const RenderOptions& options,
                          std::string_view diagram_name, double width,
                          double height,
                          const std::function<void(cplot::Figure&)>& configure) {
    // The cdiagram::Error is thrown after the handler has finished, never from
    // inside it. Throwing from within this catch block crashed the Windows C++
    // exception runtime while it dispatched the new exception (an access
    // violation inside VCRUNTIME140, first seen in the sankey cycle test under
    // clang-cl AddressSanitizer; MSVC 19.52 builds crash in the same suite).
    std::optional<cworks::AppError> failure;
    try {
        cplot::Figure figure;
        figure.size(width, height).theme(chart_theme_for(options));
        configure(figure);
        cplot::Scene scene = figure.build_scene();
        scene.meta_generator = "cdiagram";
        return scene;
    } catch (const cplot::Error& error) {
        // cplot already decided what went wrong — an unknown theme is not a
        // malformed diagram — and re-deciding it here would tell a frontend to
        // offer the wrong recovery. Keep the cause's code and subject; add only
        // the diagram framing the author needs in order to place the message.
        // Rebuilding this message-only is what stranded cplot's codes before
        // they existed to strand.
        failure = error.structured() != nullptr ? *error.structured() : cworks::validation_failed({});
        failure->summary = std::string(diagram_name) + ": " + error.what();
    }
    throw Error(std::move(*failure));
}

std::vector<std::size_t> chart_source_order(std::size_t count) {
    std::vector<std::size_t> order(count);
    std::iota(order.begin(), order.end(), std::size_t{0});
    return order;
}

void report_chart_regions(const RenderOptions& options, const cplot::Scene& scene,
                          ChartMark mark, std::span<const std::size_t> source_order, int role) {
    if (options.regions == nullptr || source_order.empty()) return;

    std::size_t ordinal = 0;
    for (const cplot::PlacedItem& placed : cplot::collect_items(scene.root)) {
        if (ordinal >= source_order.size()) break;
        std::vector<cplot::Point> shape;
        cplot::RectF bounds{};

        if (mark == ChartMark::Sector) {
            const auto* sector = std::get_if<cplot::SectorItem>(placed.item);
            if (sector == nullptr) continue;
            // The engine's own tessellation, so the hit area is the wedge
            // that was drawn rather than an approximation of it.
            shape = cplot::tessellate_sector(*sector);
        } else if (mark == ChartMark::Rect) {
            const auto* rect = std::get_if<cplot::RectItem>(placed.item);
            if (rect == nullptr) continue;
            bounds = rect->rect;
        } else {
            const auto* circle = std::get_if<cplot::CircleItem>(placed.item);
            if (circle == nullptr) continue;
            bounds = cplot::RectF{circle->center.x - circle->radius,
                                  circle->center.y - circle->radius, circle->radius * 2.0,
                                  circle->radius * 2.0};
        }

        for (cplot::Point& p : shape) p = placed.ctm.apply(p);
        if (!shape.empty()) {
            double lo_x = shape.front().x, hi_x = lo_x, lo_y = shape.front().y, hi_y = lo_y;
            for (const cplot::Point& p : shape) {
                lo_x = std::min(lo_x, p.x); hi_x = std::max(hi_x, p.x);
                lo_y = std::min(lo_y, p.y); hi_y = std::max(hi_y, p.y);
            }
            bounds = cplot::RectF{lo_x, lo_y, hi_x - lo_x, hi_y - lo_y};
        } else {
            bounds = placed.ctm.apply_bounds(bounds);
        }

        DrawnRegion region;
        region.key = "#" + std::to_string(source_order[ordinal]);
        region.role = role;
        region.bounds = bounds;
        region.shape = std::move(shape);
        options.regions->push_back(std::move(region));
        ++ordinal;
    }
}

} // namespace cdiagram::detail
