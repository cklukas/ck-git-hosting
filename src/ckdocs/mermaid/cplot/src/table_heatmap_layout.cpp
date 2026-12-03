// ckplot — the table heatmap: labelled rows against labelled columns
// SPDX-FileCopyrightText: 2026 Dr. Christian Klukas
// SPDX-License-Identifier: MIT
//
// One layout serves both the canvas size the chart asks for and the scene it
// draws, so the two cannot disagree. Everything is derived from the theme's
// tick font and measured text: the row height, the shared cell width (the
// widest value written), the label columns, the header band (rotated headers
// reach up and to the right) and the legend below the table.

#include "internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <cworks/app_error.hpp>
#include <cworks/format.hpp>

#include "cplot/structured_charts.hpp"
#include "cplot/text.hpp"
#include "cplot/ticks.hpp"
#include "format_c.hpp"

namespace cplot {

std::size_t TableHeatmapChart::mark_count() const noexcept {
    const std::size_t per_row = columns.size() + (summary_column.empty() ? 0 : 1);
    return rows.size() * per_row;
}

std::string format_table_heatmap_value(double value, const TableHeatmapValueFormat& format) {
    std::string text;
    if (format.style == TableHeatmapValueStyle::Percent) {
        text = detail::format_c("%.*f", format.decimals.value_or(0), value * 100.0);
    } else if (format.decimals) {
        text = detail::format_c("%.*f", *format.decimals, value);
    } else {
        text = cworks::format_double(value);
    }
    // A value that rounds to zero is written as zero, never "-0".
    if (text.size() > 1 && text.front() == '-' &&
        text.find_first_not_of("0.", 1) == std::string::npos)
        text.erase(0, 1);
    if (format.style == TableHeatmapValueStyle::Percent) text += '%';
    return text;
}

namespace detail {
namespace {

constexpr double kCellGap = 1.0;      // background showing between cells
constexpr double kSummaryGap = 10.0;  // between the columns and the summary column
constexpr double kLabelGap = 8.0;     // between the row labels and the cells
constexpr double kPrefixGap = 6.0;    // between the prefix and the row label
constexpr double kHeaderGap = 5.0;    // between the headers and the cells
constexpr double kHeaderAngle = -45.0;
constexpr double kLegendGap = 14.0;   // between the table and the legend
constexpr double kGroupGap = 8.0;     // between row groups, holding the dashed rule
constexpr double kHatchSpacing = 5.0;
constexpr double kGradientWidth = 180.0;
constexpr double kGradientHeight = 11.0;
constexpr double kSampleWidth = 28.0;
constexpr int kGradientSteps = 48;

const double kCos45 = std::sqrt(0.5);

void validate(const TableHeatmapChart& chart) {
    if (chart.columns.empty())
        throw Error(cworks::validation_failed("table heatmap has no columns"));
    if (chart.rows.empty()) throw Error(cworks::validation_failed("table heatmap has no rows"));
    if (chart.value_format.decimals &&
        (*chart.value_format.decimals < 0 || *chart.value_format.decimals > 6))
        throw Error(cworks::validation_failed("table heatmap: decimals must be 0 to 6, got " +
                                              std::to_string(*chart.value_format.decimals)));
    const auto check_cell = [&](const TableHeatmapCell& cell, const std::string& where) {
        if (cell.state == TableHeatmapCellState::Value && !std::isfinite(cell.value))
            throw Error(cworks::validation_failed("table heatmap: " + where +
                                                  " holds a value that is not finite"));
    };
    if (chart.rows.front().separated)
        throw Error(cworks::validation_failed(
            "table heatmap: the first row cannot start a new group; a separator stands "
            "between two rows"));
    for (std::size_t r = 0; r < chart.rows.size(); ++r) {
        const TableHeatmapRow& row = chart.rows[r];
        const std::string name = "row " + std::to_string(r + 1) +
                                 (row.label.empty() ? std::string{} : " '" + row.label + "'");
        if (row.cells.size() != chart.columns.size())
            throw Error(cworks::validation_failed(
                "table heatmap: " + name + " has " + std::to_string(row.cells.size()) +
                " cells but the table has " + std::to_string(chart.columns.size()) + " columns"));
        for (std::size_t c = 0; c < row.cells.size(); ++c)
            check_cell(row.cells[c], name + ", column " + std::to_string(c + 1));
        if (chart.summary_column.empty() && row.summary.state != TableHeatmapCellState::Empty)
            throw Error(cworks::validation_failed("table heatmap: " + name +
                                                  " has a summary but the table has no "
                                                  "summary column"));
        check_cell(row.summary, name + ", summary");
    }
    const ColorScale& scale = chart.color_scale;
    for (const std::optional<double>& bound : {scale.minimum, scale.maximum})
        if (bound && !std::isfinite(*bound))
            throw Error(cworks::validation_failed("table heatmap: the colour domain must be finite"));
    if (scale.minimum && scale.maximum && !(*scale.minimum < *scale.maximum))
        throw Error(cworks::validation_failed(
            "table heatmap: the colour domain needs minimum < maximum"));
}

/// WCAG relative luminance of an opaque colour.
double luminance(Color c) {
    const auto channel = [](std::uint8_t v) {
        const double s = v / 255.0;
        return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b);
}

double contrast(Color a, Color b) {
    const double la = luminance(a);
    const double lb = luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

/// The theme's text or background colour, whichever reads better on `fill`.
Color text_on(Color fill, const Theme& theme) {
    return contrast(fill, theme.text_color) >= contrast(fill, theme.background) ? theme.text_color
                                                                               : theme.background;
}

/// Everything the drawing needs, in the chart's own coordinates (origin at
/// the canvas' top left before centring).
struct Layout {
    Font font;
    Font bold;
    Font title_font;
    Font subtitle_font;
    double padding = 0.0;
    double title_height = 0.0;
    double subtitle_height = 0.0;
    std::vector<double> row_tops; // top of each row, row-group gaps included
    double row_height = 0.0;
    double cell_width = 0.0;
    double prefix_width = 0.0;
    double label_width = 0.0;
    bool rotate_headers = false;
    double header_band = 0.0;
    double grid_left = 0.0;
    double grid_top = 0.0;
    double summary_left = 0.0; // left edge of the summary cell column
    double content_right = 0.0;
    double legend_top = 0.0;
    double legend_height = 0.0;
    double width = 0.0;
    double height = 0.0;
    double domain_min = 0.0;
    double domain_max = 1.0;
    bool any_failed = false;
    bool any_empty = false;
    TickSet legend_ticks;
};

double text_width(const TextMeasurer& tm, const std::string& text, const Font& font) {
    return text.empty() ? 0.0 : tm.measure(text, font).width;
}

/// Width of the legend row from its left edge, for the canvas width.
double legend_width(const TableHeatmapChart& chart, const Layout& layout,
                    const TextMeasurer& tm) {
    double w = 0.0;
    if (!chart.legend_title.empty()) w += text_width(tm, chart.legend_title, layout.font) + 10.0;
    // The last tick label is centred on the gradient's right end.
    double overhang = 0.0;
    if (!layout.legend_ticks.ticks.empty())
        overhang = text_width(tm, layout.legend_ticks.ticks.back().label, layout.font) / 2.0;
    w += kGradientWidth + overhang;
    if (layout.any_failed)
        w += 24.0 + kSampleWidth + 6.0 + text_width(tm, chart.failed_label, layout.font);
    if (layout.any_empty)
        w += 24.0 + kSampleWidth + 6.0 + text_width(tm, chart.empty_label, layout.font);
    return w;
}

Layout lay_out(const TableHeatmapChart& chart, const Theme& theme) {
    validate(chart);
    const TextMeasurer& tm = default_text_measurer();
    Layout layout;
    layout.font = theme.tick_font();
    layout.bold = layout.font;
    layout.bold.weight = FontWeight::Bold;
    layout.title_font = theme.title_font();
    layout.padding = std::max(16.0, theme.padding);
    layout.subtitle_font = theme.subtitle_font();
    layout.title_height = chart.title.empty() ? 0.0 : layout.title_font.size * 2.0;
    layout.subtitle_height = chart.subtitle.empty() ? 0.0 : layout.subtitle_font.size * 1.7;
    layout.row_height = std::max(16.0, std::round(layout.font.size * 1.5));

    // The colour domain: the configured bounds, else the measured values.
    bool any_value = false;
    double lo = 0.0, hi = 0.0;
    const auto note = [&](const TableHeatmapCell& cell) {
        if (cell.state == TableHeatmapCellState::Failed) layout.any_failed = true;
        if (cell.state == TableHeatmapCellState::Empty) layout.any_empty = true;
        if (cell.state != TableHeatmapCellState::Value) return;
        lo = any_value ? std::min(lo, cell.value) : cell.value;
        hi = any_value ? std::max(hi, cell.value) : cell.value;
        any_value = true;
    };
    for (const TableHeatmapRow& row : chart.rows) {
        for (const TableHeatmapCell& cell : row.cells) note(cell);
        if (!chart.summary_column.empty()) note(row.summary);
    }
    if (!any_value) hi = 1.0;
    layout.domain_min = chart.color_scale.minimum.value_or(lo);
    layout.domain_max = chart.color_scale.maximum.value_or(hi);
    if (!(layout.domain_min < layout.domain_max)) layout.domain_max = layout.domain_min + 1.0;

    // Cells are as wide as the widest value written in them.
    double widest_value = 0.0;
    if (chart.show_values)
        for (const TableHeatmapRow& row : chart.rows) {
            for (const TableHeatmapCell& cell : row.cells)
                if (cell.state == TableHeatmapCellState::Value)
                    widest_value = std::max(
                        widest_value,
                        text_width(tm, format_table_heatmap_value(cell.value, chart.value_format),
                                   layout.font));
            if (!chart.summary_column.empty() && row.summary.state == TableHeatmapCellState::Value)
                widest_value = std::max(
                    widest_value,
                    text_width(tm, format_table_heatmap_value(row.summary.value, chart.value_format),
                               layout.bold));
        }
    layout.cell_width = std::max(std::round(layout.row_height * 1.8), std::ceil(widest_value + 10.0));

    for (const TableHeatmapRow& row : chart.rows) {
        layout.prefix_width = std::max(layout.prefix_width, text_width(tm, row.prefix, layout.font));
        layout.label_width = std::max(layout.label_width, text_width(tm, row.label, layout.font));
    }

    // Headers turn when any of them is wider than its cell.
    std::vector<std::string> headers = chart.columns;
    if (!chart.summary_column.empty()) headers.push_back(chart.summary_column);
    const double text_height = layout.font.size * 1.2;
    double widest_header = 0.0;
    for (const std::string& header : headers)
        widest_header = std::max(widest_header, text_width(tm, header, layout.font));
    layout.rotate_headers = widest_header > layout.cell_width - 4.0;
    layout.header_band = layout.rotate_headers ? widest_header * kCos45 + text_height * kCos45
                                               : text_height;

    layout.grid_left = layout.padding + layout.prefix_width +
                       (layout.prefix_width > 0.0 ? kPrefixGap : 0.0) + layout.label_width +
                       kLabelGap;
    layout.grid_top = layout.padding + layout.title_height + layout.subtitle_height +
                      layout.header_band + kHeaderGap;
    double row_top = layout.grid_top;
    for (const TableHeatmapRow& row : chart.rows) {
        if (row.separated) row_top += kGroupGap;
        layout.row_tops.push_back(row_top);
        row_top += layout.row_height;
    }
    const double columns_right =
        layout.grid_left + layout.cell_width * static_cast<double>(chart.columns.size());
    layout.summary_left = columns_right + kSummaryGap;
    double right = chart.summary_column.empty() ? columns_right
                                                : layout.summary_left + layout.cell_width;
    // A turned header reaches up and to the right of its column's centre.
    if (layout.rotate_headers) {
        for (std::size_t c = 0; c < headers.size(); ++c) {
            const bool summary = c == chart.columns.size();
            const double centre = summary ? layout.summary_left + layout.cell_width / 2.0
                                          : layout.grid_left + layout.cell_width *
                                                                   (static_cast<double>(c) + 0.5);
            right = std::max(right, centre + text_width(tm, headers[c], layout.font) * kCos45 +
                                        text_height * kCos45);
        }
    }

    const double table_bottom = layout.row_tops.back() + layout.row_height;
    if (chart.legend) {
        layout.legend_ticks = linear_ticks(layout.domain_min, layout.domain_max, 5, {}, false);
        for (Tick& tick : layout.legend_ticks.ticks)
            tick.label = format_table_heatmap_value(tick.value, chart.value_format);
        layout.legend_top = table_bottom + kLegendGap;
        layout.legend_height = kGradientHeight + 4.0 + text_height;
        right = std::max(right, layout.padding + legend_width(chart, layout, tm));
    }
    layout.content_right = right;
    layout.width = std::ceil(right + layout.padding);
    if (!chart.title.empty())
        layout.width = std::max(layout.width,
                                std::ceil(text_width(tm, chart.title, layout.title_font) +
                                          2.0 * layout.padding));
    if (!chart.subtitle.empty())
        layout.width = std::max(layout.width,
                                std::ceil(text_width(tm, chart.subtitle, layout.subtitle_font) +
                                          2.0 * layout.padding));
    layout.height = std::ceil((chart.legend ? layout.legend_top + layout.legend_height
                                            : table_bottom) +
                              layout.padding);
    return layout;
}

/// Diagonal hatching across `box`, rising to the right, clipped to it exactly.
void hatch(std::vector<SceneItem>& out, const RectF& box, Color color) {
    ShapeStyle line;
    line.stroke = color;
    line.stroke_width = 1.0;
    const double x0 = box.x, x1 = box.x + box.w, y0 = box.y, y1 = box.y + box.h;
    // Lines x + y = c, from the top-left corner to the bottom-right one.
    for (double c = x0 + y0 + kHatchSpacing / 2.0; c < x1 + y1; c += kHatchSpacing) {
        const double from = std::max(x0, c - y1);
        const double to = std::min(x1, c - y0);
        if (to - from < 0.5) continue;
        out.emplace_back(std::in_place_type<LineItem>,
                         LineItem{{from, c - from}, {to, c - to}, line});
    }
}

/// One cell: its fill, hatching or outline, and its value.
void draw_cell(PanelLayers& panel, const TableHeatmapChart& chart, const Layout& layout,
               const TableHeatmapCell& cell, const RectF& box, const Font& font,
               const Theme& theme) {
    switch (cell.state) {
    case TableHeatmapCellState::Value: {
        ShapeStyle fill;
        fill.fill = chart.color_scale.color(cell.value, layout.domain_min, layout.domain_max);
        panel.marks.emplace_back(std::in_place_type<RectItem>, RectItem{box, fill});
        if (chart.show_values)
            panel.marks.emplace_back(
                std::in_place_type<TextItem>,
                TextItem{{box.x + box.w / 2.0, box.y + box.h / 2.0},
                         format_table_heatmap_value(cell.value, chart.value_format), font,
                         text_on(*fill.fill, theme), HAlign::Center, VAlign::Middle});
        break;
    }
    case TableHeatmapCellState::Failed: {
        ShapeStyle frame;
        frame.fill = theme.background;
        panel.marks.emplace_back(std::in_place_type<RectItem>, RectItem{box, frame});
        hatch(panel.marks, box, theme.muted_text_color);
        break;
    }
    case TableHeatmapCellState::Empty: {
        ShapeStyle outline;
        outline.stroke = theme.grid_color;
        outline.stroke_width = 1.0;
        panel.marks.emplace_back(
            std::in_place_type<RectItem>,
            RectItem{{box.x + 0.5, box.y + 0.5, box.w - 1.0, box.h - 1.0}, outline});
        break;
    }
    }
}

void draw_legend(PanelLayers& panel, const TableHeatmapChart& chart, const Layout& layout,
                 double left, const Theme& theme) {
    const TextMeasurer& tm = default_text_measurer();
    const double top = layout.legend_top;
    const double middle = top + kGradientHeight / 2.0;
    double x = left;
    if (!chart.legend_title.empty()) {
        panel.over.emplace_back(std::in_place_type<TextItem>,
                                TextItem{{x, middle}, chart.legend_title, layout.font,
                                         theme.text_color, HAlign::Left, VAlign::Middle});
        x += text_width(tm, chart.legend_title, layout.font) + 10.0;
    }
    const double span = layout.domain_max - layout.domain_min;
    for (int i = 0; i < kGradientSteps; ++i) {
        const double t0 = static_cast<double>(i) / kGradientSteps;
        const double t1 = static_cast<double>(i + 1) / kGradientSteps;
        ShapeStyle fill;
        fill.fill = chart.color_scale.color(layout.domain_min + span * (t0 + t1) / 2.0,
                                            layout.domain_min, layout.domain_max);
        // Each step overlaps the next by a hair so no seam shows when scaled.
        panel.over.emplace_back(
            std::in_place_type<RectItem>,
            RectItem{{x + kGradientWidth * t0, top,
                      kGradientWidth * (t1 - t0) + (i + 1 < kGradientSteps ? 0.5 : 0.0),
                      kGradientHeight},
                     fill});
    }
    ShapeStyle frame;
    frame.stroke = theme.grid_color;
    frame.stroke_width = 1.0;
    panel.over.emplace_back(std::in_place_type<RectItem>,
                            RectItem{{x, top, kGradientWidth, kGradientHeight}, frame});
    ShapeStyle tick_style;
    tick_style.stroke = theme.axis_color;
    tick_style.stroke_width = 1.0;
    for (const Tick& tick : layout.legend_ticks.ticks) {
        const double at = x + kGradientWidth * (tick.value - layout.domain_min) / span;
        panel.over.emplace_back(
            std::in_place_type<LineItem>,
            LineItem{{at, top + kGradientHeight}, {at, top + kGradientHeight + 3.0}, tick_style});
        panel.over.emplace_back(std::in_place_type<TextItem>,
                                TextItem{{at, top + kGradientHeight + 4.0}, tick.label, layout.font,
                                         theme.muted_text_color, HAlign::Center, VAlign::Top});
    }
    x += kGradientWidth;
    if (!layout.legend_ticks.ticks.empty())
        x += text_width(tm, layout.legend_ticks.ticks.back().label, layout.font) / 2.0;

    const auto sample = [&](TableHeatmapCellState state, const std::string& label) {
        x += 24.0;
        const RectF box{x, top, kSampleWidth, kGradientHeight};
        TableHeatmapCell cell;
        cell.state = state;
        draw_cell(panel, chart, layout, cell, box, layout.font, theme);
        x += kSampleWidth + 6.0;
        panel.over.emplace_back(std::in_place_type<TextItem>,
                                TextItem{{x, middle}, label, layout.font, theme.text_color,
                                         HAlign::Left, VAlign::Middle});
        x += text_width(tm, label, layout.font);
    };
    if (layout.any_failed) sample(TableHeatmapCellState::Failed, chart.failed_label);
    if (layout.any_empty) sample(TableHeatmapCellState::Empty, chart.empty_label);
}

} // namespace

Scene build_scene(const Figure& fig, const TableHeatmapChart& chart) {
    const Theme& theme = fig.current_theme();
    const Layout layout = lay_out(chart, theme);
    if (fig.width() + 0.5 < layout.width || fig.height() + 0.5 < layout.height)
        throw Error(cworks::validation_failed(
            "figure is too small for the table heatmap: it needs " +
            std::to_string(static_cast<int>(layout.width)) + " x " +
            std::to_string(static_cast<int>(layout.height)) + " px"));

    Scene scene = base_scene(fig, chart.title);
    PanelLayers panel;

    // A larger figure centres the table; the layout's own origin is (0, 0).
    const double dx = std::floor((fig.width() - layout.width) / 2.0);
    const double dy = std::floor((fig.height() - layout.height) / 2.0);

    if (!chart.title.empty())
        panel.over.emplace_back(std::in_place_type<TextItem>,
                                TextItem{{fig.width() / 2.0, dy + layout.padding}, chart.title,
                                         layout.title_font, theme.text_color, HAlign::Center,
                                         VAlign::Top});
    if (!chart.subtitle.empty())
        panel.over.emplace_back(std::in_place_type<TextItem>,
                                TextItem{{fig.width() / 2.0, dy + layout.padding + layout.title_height},
                                         chart.subtitle, layout.subtitle_font,
                                         theme.muted_text_color, HAlign::Center, VAlign::Top});

    const double grid_left = dx + layout.grid_left;
    const double grid_top = dy + layout.grid_top;
    const double label_left = dx + layout.padding + layout.prefix_width +
                              (layout.prefix_width > 0.0 ? kPrefixGap : 0.0);
    const auto column_centre = [&](std::size_t c) {
        return c == chart.columns.size()
                   ? dx + layout.summary_left + layout.cell_width / 2.0
                   : grid_left + layout.cell_width * (static_cast<double>(c) + 0.5);
    };

    // Column headers: turned to rise to the right of the column's centre, or
    // centred above it when every header fits its cell.
    for (std::size_t c = 0; c <= chart.columns.size(); ++c) {
        const bool summary = c == chart.columns.size();
        if (summary && chart.summary_column.empty()) break;
        const std::string& text = summary ? chart.summary_column : chart.columns[c];
        TextItem header{{column_centre(c), grid_top - kHeaderGap}, text,
                        summary ? layout.bold : layout.font, theme.text_color,
                        layout.rotate_headers ? HAlign::Left : HAlign::Center,
                        layout.rotate_headers ? VAlign::Middle : VAlign::Bottom,
                        layout.rotate_headers ? kHeaderAngle : 0.0};
        panel.over.emplace_back(std::in_place_type<TextItem>, std::move(header));
    }

    for (std::size_t r = 0; r < chart.rows.size(); ++r) {
        const TableHeatmapRow& row = chart.rows[r];
        const double top = dy + layout.row_tops[r];
        const double middle = top + layout.row_height / 2.0;
        if (row.separated) {
            // A dashed rule across the labels and the cells, centred in the gap.
            ShapeStyle rule;
            rule.stroke = theme.muted_text_color;
            rule.stroke_width = 1.0;
            rule.dash = DashPattern{{4.0, 3.0}};
            const double y = top - kGroupGap / 2.0;
            const double right = chart.summary_column.empty()
                                     ? grid_left + layout.cell_width *
                                                       static_cast<double>(chart.columns.size())
                                     : dx + layout.summary_left + layout.cell_width;
            panel.over.emplace_back(std::in_place_type<LineItem>,
                                    LineItem{{dx + layout.padding, y}, {right, y}, rule});
        }
        if (!row.prefix.empty())
            panel.over.emplace_back(std::in_place_type<TextItem>,
                                    TextItem{{dx + layout.padding + layout.prefix_width, middle},
                                             row.prefix, layout.font, theme.muted_text_color,
                                             HAlign::Right, VAlign::Middle});
        panel.over.emplace_back(std::in_place_type<TextItem>,
                                TextItem{{label_left, middle}, row.label, layout.font,
                                         theme.text_color, HAlign::Left, VAlign::Middle});
        for (std::size_t c = 0; c < row.cells.size(); ++c) {
            const RectF box{grid_left + layout.cell_width * static_cast<double>(c) + kCellGap / 2.0,
                            top + kCellGap / 2.0, layout.cell_width - kCellGap,
                            layout.row_height - kCellGap};
            draw_cell(panel, chart, layout, row.cells[c], box, layout.font, theme);
        }
        double right = grid_left + layout.cell_width * static_cast<double>(row.cells.size());
        if (!chart.summary_column.empty()) {
            const RectF box{dx + layout.summary_left + kCellGap / 2.0, top + kCellGap / 2.0,
                            layout.cell_width - kCellGap, layout.row_height - kCellGap};
            draw_cell(panel, chart, layout, row.summary, box, layout.bold, theme);
            right = dx + layout.summary_left + layout.cell_width;
        }
        if (row.hit_id != 0)
            panel.hit_regions.push_back(
                {{dx + layout.padding, top, right - dx - layout.padding, layout.row_height},
                 row.hit_id});
    }

    if (chart.legend) {
        Layout shifted = layout;
        shifted.legend_top += dy;
        draw_legend(panel, chart, shifted, dx + layout.padding, theme);
    }
    scene.root.add(std::move(panel).build());
    return scene;
}

} // namespace detail

TableHeatmapSize table_heatmap_size(const TableHeatmapChart& chart, const Theme& theme) {
    const detail::Layout layout = detail::lay_out(chart, theme);
    return {layout.width, layout.height};
}

} // namespace cplot
