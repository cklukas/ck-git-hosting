// ckplot — bounded, deterministic placement of labels around fixed points
// SPDX-FileCopyrightText: 2026 Dr. Christian Klukas
// SPDX-License-Identifier: MIT
#pragma once

#include <vector>
#include "cplot/scene.hpp"
#include "cplot/series.hpp"
#include "cplot/text.hpp"

namespace cplot::detail {

struct LabelPlacement {
    TextItem text;
    RectF viewport;
    std::vector<Point> positions; // candidate text anchors, in preference order
};

/// Eight adjacent positions for an unrotated point label. Radius includes stroke.
LabelPlacement point_label(TextItem text, Point anchor, double radius,
                           RectF viewport, const TextMeasurer& measurer);

struct LabelObstacle {
    RectF bounds;
    double weight = 1.0;
    bool marker = false; // preserve data visibility before label separation
};

/// Chooses among supplied positions without changing text or font.
/// Measured padded boxes avoid labels, fixed obstacles, and the viewport.
/// Strictly improving ordered passes make the result deterministic and prevent
/// oscillation. A fixed comparison budget bounds work on pathological inputs;
/// when space or work runs out, all labels remain at the best positions found.
void place_labels(std::vector<LabelPlacement>& labels,
                        const std::vector<LabelObstacle>& obstacles,
                        const TextMeasurer& measurer);

/// Place the point labels of one panel and decide which of them are drawn.
///
/// Every label first takes its best position among eight around its point
/// (place_labels, with all markers as obstacles). Then, required labels
/// first and the rest in request order, each label keeps the first of its
/// positions, best first, that lies inside `plot` and covers neither a marker
/// nor a label already kept; an optional label with no such position is left
/// out. A required label is always kept. `strokes` (boxes along data lines)
/// are avoided where a label has the choice, but never cost it its place.
/// The work is bounded: once a fixed
/// comparison budget is spent, the optional labels not yet kept are left
/// out, so the result is deterministic on any input.
std::vector<TextItem> place_point_labels(const std::vector<PointLabelRequest>& requests,
                                         const std::vector<RectF>& markers,
                                         const std::vector<RectF>& strokes, RectF plot,
                                         const Font& font, Color color,
                                         const TextMeasurer& measurer);

} // namespace cplot::detail
