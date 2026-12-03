// ckdiagram — xychart / kanban / packet / requirement / gitGraph tests
// SPDX-FileCopyrightText: 2026 Dr. Christian Klukas
// SPDX-License-Identifier: MIT
#include <cworks/microtest.hpp>

#include <cmath>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include <cplot/svg.hpp>
#include <cworks/app_error.hpp>

#include "cdiagram/diagram.hpp"
#include "cdiagram/error.hpp"
#include "cdiagram/render.hpp"

using cdiagram::detect_type;
using cdiagram::DiagramType;
using cdiagram::render;

namespace {

template <class Item>
std::size_t count(const cplot::Scene& scene) {
    std::size_t n = 0;
    for (const cplot::PlacedItem& placed : cplot::collect_items(scene.root))
        if (std::holds_alternative<Item>(*placed.item)) ++n;
    return n;
}

/// The data marks of a single-panel chart, without the plot background
/// under them: cplot nests each panel's marks as the one group inside it.
template <class Item>
std::vector<const Item*> marks(const cplot::Scene& scene) {
    std::vector<const Item*> out;
    for (const cplot::Node& panel : scene.root.children) {
        if (!panel.is_group()) continue;
        for (const cplot::Node& layer : panel.group().children) {
            if (!layer.is_group()) continue;
            for (const cplot::PlacedItem& placed : cplot::collect_items(layer.group()))
                if (const auto* item = std::get_if<Item>(placed.item)) out.push_back(item);
            return out;
        }
    }
    return out;
}

/// The structured refusal a frontend receives for `source`.
cworks::AppError refusal(const std::string& source) {
    try {
        (void)render(source);
    } catch (const cworks::Error& e) {
        return e.structured() != nullptr ? *e.structured() : cworks::AppError{};
    }
    return cworks::AppError{};
}

/// The source text a refusal's caret covers.
std::string caret_text(const std::string& source, const cworks::AppError& error) {
    if (!error.source_span) return {};
    return source.substr(error.source_span->offset, error.source_span->length);
}

void check_deterministic(const std::string& src) {
    const std::string a = cplot::SvgRenderer().render(render(src));
    const std::string b = cplot::SvgRenderer().render(render(src));
    CHECK_EQ(a, b);
    CHECK(a.find("<svg") != std::string::npos);
}

} // namespace

TEST_CASE("new keywords are detected") {
    CHECK(detect_type("xychart-beta\n") == DiagramType::XyChart);
    CHECK(detect_type("kanban\n") == DiagramType::Kanban);
    CHECK(detect_type("packet-beta\n") == DiagramType::Packet);
    CHECK(detect_type("requirementDiagram\n") == DiagramType::Requirement);
    CHECK(detect_type("gitGraph\n") == DiagramType::Git);
}

TEST_CASE("xychart draws bars and a line") {
    const std::string src =
        "xychart-beta\n  title \"T\"\n  x-axis [A, B, C]\n"
        "  y-axis \"V\" 0 --> 10\n  bar [3, 6, 4]\n  line [2, 5, 3]\n";
    const cplot::Scene scene = render(src);
    CHECK(count<cplot::RectItem>(scene) >= 3u);      // 3 bars
    CHECK(count<cplot::PolylineItem>(scene) >= 1u);  // the line
    CHECK(count<cplot::CircleItem>(scene) == 3u);    // line dots
    check_deterministic(src);
}

TEST_CASE("xychart draws every bar and line statement as its own series") {
    const std::string src =
        "xychart-beta\n  x-axis [A, B, C]\n  bar [3, 6, 4]\n  bar [2, 5, 7]\n"
        "  line [1, 2, 3]\n  line [4, 4, 4]\n";
    const cplot::Scene scene = render(src);
    const std::vector<const cplot::RectItem*> bars = marks<cplot::RectItem>(scene);
    REQUIRE(bars.size() == 6u);
    // Grouped side by side: the second series' bar in each category stands
    // right of the first one's, at the same width, in its own colour.
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(bars[3 + i]->rect.x > bars[i]->rect.x);
        CHECK_APPROX(bars[3 + i]->rect.w, bars[i]->rect.w);
        CHECK(bars[3 + i]->rect.x + bars[3 + i]->rect.w <= bars[i]->rect.x + 2.0 * bars[i]->rect.w + 1e-9);
    }
    CHECK(bars[0]->style.fill != bars[3]->style.fill);
    CHECK_EQ(count<cplot::PolylineItem>(scene), 2u);
    CHECK_EQ(count<cplot::CircleItem>(scene), 6u);
    check_deterministic(src);
}

TEST_CASE("xychart horizontal lays the categories down the y axis") {
    const std::string src =
        "xychart-beta horizontal\n  x-axis \"Month\" [Jan, Feb, Mar]\n"
        "  y-axis \"Revenue\" 0 --> 10\n  bar [3, 6, 4]\n  line [2, 5, 3]\n";
    const cplot::Scene scene = render(src);
    const std::vector<const cplot::RectItem*> bars = marks<cplot::RectItem>(scene);
    const std::vector<const cplot::CircleItem*> dots = marks<cplot::CircleItem>(scene);
    REQUIRE(bars.size() == 3u);
    REQUIRE(dots.size() == 3u);
    // Bars grow along x from a shared baseline and share one thickness.
    CHECK_APPROX(bars[0]->rect.x, bars[1]->rect.x);
    CHECK_APPROX(bars[0]->rect.h, bars[1]->rect.h);
    CHECK(bars[1]->rect.w > bars[0]->rect.w);
    CHECK(bars[1]->rect.w > bars[2]->rect.w);
    // The line's points sit in the middle of their category's band.
    for (std::size_t i = 0; i < 3; ++i)
        CHECK_APPROX(dots[i]->center.y, bars[i]->rect.y + bars[i]->rect.h / 2.0);
    // The value axis title now reads along x, the category title along y.
    bool month = false, revenue = false;
    for (const cplot::PlacedItem& placed : cplot::collect_items(scene.root)) {
        if (const auto* text = std::get_if<cplot::TextItem>(placed.item)) {
            month = month || (text->text == "Month" && text->rotation != 0.0);
            revenue = revenue || (text->text == "Revenue" && text->rotation == 0.0);
        }
    }
    CHECK(month);
    CHECK(revenue);
    check_deterministic(src);

    // Mermaid's front-matter form says the same thing.
    const std::string configured =
        "---\nconfig:\n  xyChart:\n    chartOrientation: horizontal\n---\n"
        "xychart-beta\n  x-axis \"Month\" [Jan, Feb, Mar]\n"
        "  y-axis \"Revenue\" 0 --> 10\n  bar [3, 6, 4]\n  line [2, 5, 3]\n";
    CHECK_EQ(cplot::SvgRenderer().render(render(configured)),
             cplot::SvgRenderer().render(scene));
}

TEST_CASE("xychart refuses a series whose length differs from the categories") {
    const std::string src = "xychart-beta\n  x-axis [A, B, C]\n  bar [3, 6, 4]\n  line [1, 2]\n";
    const cworks::AppError error = refusal(src);
    CHECK(error.is(cworks::ErrorCode::ValidationFailed));
    CHECK(error.summary.find("(line 4)") != std::string::npos);
    CHECK(error.summary.find("line series has 2 values but the x axis has 3 categories") !=
          std::string::npos);
    CHECK_EQ(caret_text(src, error), std::string("[1, 2]"));

    // Without categories the first series sets the count.
    const std::string numeric = "xychart-beta\n  line [1, 2, 3]\n  line [1, 2]\n";
    CHECK(refusal(numeric).summary.find("the first series has 3") != std::string::npos);
}

TEST_CASE("xychart refusals point at the offending text") {
    const std::string bad_value = "xychart-beta\r\n  x-axis [A, B]\r\n  bar [3, x7]\r\n";
    const cworks::AppError value = refusal(bad_value);
    CHECK(value.summary.find("'x7' is not a finite number") != std::string::npos);
    CHECK_EQ(caret_text(bad_value, value), std::string("x7"));

    const std::string trailing = "xychart-beta\n  bar [3, 7] [1, 1]\n";
    CHECK_EQ(caret_text(trailing, refusal(trailing)), std::string("[1, 1]"));

    const std::string unclosed = "xychart-beta\n  bar [3, 7\n";
    CHECK_EQ(caret_text(unclosed, refusal(unclosed)), std::string("[3, 7"));
}

TEST_CASE("xychart bars on a numeric x axis cannot group or turn") {
    const std::string several = "xychart-beta\n  x-axis 0 --> 10\n  bar [1, 2]\n  bar [3, 4]\n";
    const cworks::AppError grouped = refusal(several);
    CHECK(grouped.summary.find("several bar series need categories") != std::string::npos);
    CHECK_EQ(caret_text(several, grouped), std::string("bar [3, 4]"));

    const std::string turned = "xychart-beta horizontal\n  x-axis 0 --> 10\n  bar [1, 2]\n";
    CHECK(refusal(turned).summary.find("horizontal bars need categories") != std::string::npos);

    // Lines on a numeric axis need no band, so both forms draw.
    CHECK_EQ(count<cplot::PolylineItem>(render(
                 "xychart-beta horizontal\n  x-axis 0 --> 10\n  line [1, 2]\n  line [2, 1]\n")),
             2u);
}

TEST_CASE("xychart reports an orientation it does not know") {
    const cworks::Diagnostics diagnostics =
        cdiagram::check("xychart-beta horizontl\n  x-axis [A]\n  bar [1]\n");
    bool found = false;
    for (const cworks::Diagnostic& d : diagnostics)
        found = found || d.message.find("did you mean 'horizontal'") != std::string::npos;
    CHECK(found);
}

TEST_CASE("xychart regions name the series statement that drew each mark") {
    // This copy has no editor scene map; the regions a renderer reports are
    // the same identities upstream resolves to series objects.
    const std::string src =
        "xychart-beta\n  x-axis [A, B, C]\n  bar [3, 6, 4]\n  line [1, 2, 3]\n"
        "  bar [2, 5, 7]\n";
    std::vector<cdiagram::DrawnRegion> regions;
    cdiagram::RenderOptions options;
    options.regions = &regions;
    const cplot::Scene scene = render(src, options);
    REQUIRE(regions.size() == 9u);
    // Paint order: the first bar series, the line's points, the second bars.
    const char* expected[] = {"#0", "#0", "#0", "#1", "#1", "#1", "#2", "#2", "#2"};
    for (std::size_t i = 0; i < regions.size(); ++i) CHECK_EQ(regions[i].key, std::string(expected[i]));
    // Each bar region is exactly a drawn bar, never the plot background.
    const auto bars = marks<cplot::RectItem>(scene);
    REQUIRE(bars.size() == 6u);
    CHECK_APPROX(regions[0].bounds.x, bars[0]->rect.x);
    CHECK_APPROX(regions[0].bounds.h, bars[0]->rect.h);
    CHECK_APPROX(regions[6].bounds.x, bars[3]->rect.x);
}

namespace {

/// The error whiskers of a chart: the stroked lines among its data marks.
std::vector<const cplot::LineItem*> whiskers(const cplot::Scene& scene) {
    return marks<cplot::LineItem>(scene);
}

} // namespace

TEST_CASE("xychart error lines draw whiskers on the series above them") {
    const std::string src =
        "xychart-beta\n  x-axis [a, b, c]\n  y-axis 0 --> 10\n"
        "  bar [3, 2.5, 4]\n  error [1.4, 0.3, 0.8]\n"
        "  line [2, 2.2, 3]\n  error [0.5, 0.5, 0.2] [0.9, 0.4, 0.2]\n";
    const cplot::Scene with = render(src);
    const cplot::Scene without = render(
        "xychart-beta\n  x-axis [a, b, c]\n  y-axis 0 --> 10\n"
        "  bar [3, 2.5, 4]\n  line [2, 2.2, 3]\n");
    CHECK(whiskers(without).empty());
    // Six whiskers, each a stem and two caps.
    CHECK_EQ(whiskers(with).size(), 18u);
    // The marks themselves are where they were: errors add whiskers only.
    const auto bars = marks<cplot::RectItem>(with);
    const auto plain = marks<cplot::RectItem>(without);
    REQUIRE(bars.size() == plain.size());
    for (std::size_t i = 0; i < bars.size(); ++i) {
        CHECK_APPROX(bars[i]->rect.x, plain[i]->rect.x);
        CHECK_APPROX(bars[i]->rect.y, plain[i]->rect.y);
        CHECK_APPROX(bars[i]->rect.h, plain[i]->rect.h);
    }

    // The first bar's stem runs from 3 - 1.4 to 3 + 1.4 through its centre
    // (the line's first stem shares that x, 0.5 + 0.9 long), drawn in the
    // axis colour so that its lower half shows against the bar.
    const cplot::RectItem& first = *bars[0];
    const double px_per_unit = first.rect.h / 3.0;
    std::vector<double> lengths;
    for (const cplot::LineItem* line : whiskers(with)) {
        if (std::abs(line->a.x - line->b.x) > 1e-9) continue; // caps are horizontal
        if (std::abs(line->a.x - (first.rect.x + first.rect.w / 2.0)) > 1e-6) continue;
        lengths.push_back(std::abs(line->a.y - line->b.y) / px_per_unit);
        if (lengths.size() == 1) CHECK(line->style.stroke != first.style.fill);
    }
    REQUIRE(lengths.size() == 2u);
    CHECK_APPROX_EPS(lengths[0], 2.8, 1e-9);
    CHECK_APPROX_EPS(lengths[1], 1.4, 1e-9);
    check_deterministic(src);
}

TEST_CASE("xychart error amounts are distances and an empty entry draws nothing") {
    // Asymmetric: the line's second point reaches 0.5 below and 1.5 above.
    const cplot::Scene scene = render(
        "xychart-beta\n  x-axis [a, b, c]\n  y-axis 0 --> 10\n"
        "  line [2, 4, 3]\n  error [, 0.5, ] [, 1.5, ]\n");
    const auto dots = marks<cplot::CircleItem>(scene);
    REQUIRE(dots.size() == 3u);
    std::vector<const cplot::LineItem*> stems;
    for (const cplot::LineItem* line : whiskers(scene))
        if (std::abs(line->a.x - line->b.x) <= 1e-9) stems.push_back(line);
    REQUIRE(stems.size() == 1u);
    CHECK_APPROX(stems[0]->a.x, dots[1]->center.x);
    const double top = std::min(stems[0]->a.y, stems[0]->b.y);
    const double bottom = std::max(stems[0]->a.y, stems[0]->b.y);
    // Above is three times as far as below.
    CHECK_APPROX_EPS(dots[1]->center.y - top, 3.0 * (bottom - dots[1]->center.y), 1e-6);
}

TEST_CASE("xychart error bars follow a horizontal chart onto the value axis") {
    const cplot::Scene scene = render(
        "xychart-beta horizontal\n  x-axis [a, b]\n  y-axis 0 --> 10\n"
        "  bar [3, 6]\n  error [1, 1]\n  line [2, 4]\n  error [0.5, 0.5]\n");
    std::size_t horizontal_stems = 0;
    for (const cplot::LineItem* line : whiskers(scene))
        if (std::abs(line->a.y - line->b.y) <= 1e-9 && std::abs(line->a.x - line->b.x) > 1.0)
            ++horizontal_stems;
    // Four whiskers lie along x; their caps stand upright.
    CHECK_EQ(horizontal_stems, 4u);
}

TEST_CASE("xychart error lines are refused with a caret on what is wrong") {
    struct Case {
        const char* source;
        const char* message;
        const char* caret;
    };
    const Case cases[] = {
        {"xychart-beta\n  x-axis [a, b]\n  error [1, 1]\n  bar [1, 2]\n",
         "there is no series yet", "error"},
        {"xychart-beta\n  bar [1, 2]\n  error [1, 1]\n  error [2, 2]\n",
         "already has error amounts on line 3", "error"},
        {"xychart-beta\n  bar [1, 2]\n  title T\n  error [1, 1]\n",
         "move this line up to follow its series", "error"},
        {"xychart-beta\n  x-axis [a, b, c]\n  line [1, 2, 3]\n  error [1, 1]\n",
         "the error list has 2 amounts but the line series above has 3 values", "[1, 1]"},
        {"xychart-beta\n  x-axis [a, b]\n  bar [1, 2]\n  error [1, 1] [1]\n",
         "the error list has 1 amounts but the bar series above has 2 values", "[1]"},
        {"xychart-beta\n  x-axis [a, b]\n  bar [1, 2]\n  error [1, -0.5]\n",
         "'-0.5' is negative: an error amount is a distance from the value, so write '0.5'",
         "-0.5"},
        {"xychart-beta\n  x-axis [a, b]\n  bar [1, 2]\n  error [1, wide]\n",
         "'wide' is not a number", "wide"},
        {"xychart-beta\n  x-axis [a, b]\n  bar [1, 2]\n  error [1, inf]\n",
         "'inf' is not a number", "inf"},
        {"xychart-beta\n  x-axis [a, b]\n  bar [1, 2]\n  error [1, 1] [1, 1] [1, 1]\n",
         "unexpected text after the error lists", "[1, 1]"},
        {"xychart-beta\n  x-axis 0 --> 10\n  bar [1, 2]\n  error [1, 1]\n",
         "error amounts on bars need categories", "error"},
    };
    for (const Case& c : cases) {
        const std::string source = c.source;
        const cworks::AppError error = refusal(source);
        if (error.summary.find(c.message) == std::string::npos)
            microtest::report_failure(__FILE__, __LINE__, c.message, error.summary.c_str());
        CHECK_EQ(caret_text(source, error), std::string(c.caret));
    }
}

// -- xychart point series (scatter, point lines, labels, log axes) --------

namespace {

/// The point labels a chart drew: the text items among its data marks.
std::vector<std::string> label_texts(const cplot::Scene& scene) {
    std::vector<std::string> out;
    for (const cplot::TextItem* text : marks<cplot::TextItem>(scene)) out.push_back(text->text);
    return out;
}

bool contains(const std::vector<std::string>& texts, const std::string& text) {
    for (const std::string& t : texts)
        if (t == text) return true;
    return false;
}

} // namespace

TEST_CASE("xychart scatter draws markers without a line, each at its own x") {
    const std::string src =
        "xychart-beta\n  x-axis \"Speed\" 0 --> 100\n  y-axis 0 --> 10\n"
        "  scatter \"Models\" [(10, 2), (50, 8), (90, 5)]\n";
    const cplot::Scene scene = render(src);
    const auto dots = marks<cplot::CircleItem>(scene);
    REQUIRE(dots.size() == 3u);
    CHECK(marks<cplot::PolylineItem>(scene).empty());
    // Equal steps in x are equal steps in pixels on a linear axis.
    const double first = dots[1]->center.x - dots[0]->center.x;
    const double second = dots[2]->center.x - dots[1]->center.x;
    CHECK_APPROX_EPS(first, second, 1e-6);
    CHECK(dots[1]->center.y < dots[2]->center.y); // 8 stands above 5
    check_deterministic(src);
}

TEST_CASE("xychart point labels are placed beside their points, and required ones always") {
    const std::string src =
        "xychart-beta\n  x-axis 0 --> 10\n  y-axis 0 --> 10\n"
        "  scatter [(2, 2, alpha), (5, 5, \"beta, gamma\"), (8, 8, !delta)]\n";
    const std::vector<std::string> texts = label_texts(render(src));
    CHECK_EQ(texts.size(), 3u);
    CHECK(contains(texts, "alpha"));
    CHECK(contains(texts, "beta, gamma"));
    CHECK(contains(texts, "delta"));

    // Twelve labels on one spot: only a few fit around it. Pinned with `!`,
    // every one of them is drawn.
    std::string crowded = "xychart-beta\n  x-axis 0 --> 10\n  y-axis 0 --> 10\n  scatter [";
    std::string pinned = crowded;
    for (int i = 0; i < 12; ++i) {
        const std::string sep = i == 0 ? "" : ", ";
        crowded += sep + "(5, 5, \"label " + std::to_string(i) + "\")";
        pinned += sep + "(5, 5, !\"label " + std::to_string(i) + "\")";
    }
    crowded += "]\n";
    pinned += "]\n";
    const std::size_t optional = label_texts(render(crowded)).size();
    CHECK(optional >= 1u);
    CHECK(optional < 12u);
    CHECK_EQ(label_texts(render(pinned)).size(), 12u);
    check_deterministic(crowded);
}

TEST_CASE("xychart lines take points and draw a staircase with step") {
    const cplot::Scene plain = render(
        "xychart-beta\n  x-axis 0 --> 10\n  line [(1, 8), (4, 6), (9, 2)]\n");
    const cplot::Scene stepped = render(
        "xychart-beta\n  x-axis 0 --> 10\n  line {step: post} [(1, 8), (4, 6), (9, 2)]\n");
    const auto plain_lines = marks<cplot::PolylineItem>(plain);
    const auto stepped_lines = marks<cplot::PolylineItem>(stepped);
    REQUIRE(plain_lines.size() == 1u);
    REQUIRE(stepped_lines.size() == 1u);
    CHECK_EQ(plain_lines[0]->points.size(), 3u);
    // A post staircase holds each value until the next x: a corner between
    // every pair of points.
    CHECK_EQ(stepped_lines[0]->points.size(), 5u);
    CHECK_APPROX(stepped_lines[0]->points[1].y, stepped_lines[0]->points[0].y);
    CHECK_APPROX(stepped_lines[0]->points[1].x, stepped_lines[0]->points[2].x);
    // Markers stand at the data points, not at the corners.
    CHECK_EQ(marks<cplot::CircleItem>(stepped).size(), 3u);
}

TEST_CASE("xychart series options set the marker shape and colour") {
    const cplot::Scene scene = render(
        "xychart-beta\n  x-axis 0 --> 10\n"
        "  scatter \"Front\" {marker: diamond, color: \"#d62728\"} [(1, 1), (2, 2)]\n"
        "  line {marker: none} [(1, 3), (2, 4)]\n");
    const auto diamonds = marks<cplot::PolygonItem>(scene);
    REQUIRE(diamonds.size() == 2u);
    CHECK_EQ(diamonds[0]->points.size(), 4u);
    CHECK(diamonds[0]->style.fill == cplot::Color::rgb(0xD62728));
    CHECK(marks<cplot::CircleItem>(scene).empty()); // the line draws no markers
}

TEST_CASE("xychart log axes space decades evenly and refuse non-positive data") {
    const std::string log_x = "---\nconfig:\n  xyChart:\n    xAxis:\n      scale: log\n---\n";
    const cplot::Scene scene =
        render(log_x + "xychart-beta\n  scatter [(1, 1), (10, 1), (100, 1), (1000, 1)]\n");
    const auto dots = marks<cplot::CircleItem>(scene);
    REQUIRE(dots.size() == 4u);
    const double decade = dots[1]->center.x - dots[0]->center.x;
    CHECK(decade > 1.0);
    CHECK_APPROX_EPS(dots[2]->center.x - dots[1]->center.x, decade, 1e-6);
    CHECK_APPROX_EPS(dots[3]->center.x - dots[2]->center.x, decade, 1e-6);

    const std::string log_y = "---\nconfig:\n  xyChart:\n    yAxis:\n      scale: log\n---\n";
    const cplot::Scene values = render(log_y + "xychart-beta\n  x-axis [a, b, c]\n  line [1, 10, 100]\n");
    const auto points = marks<cplot::CircleItem>(values);
    REQUIRE(points.size() == 3u);
    CHECK_APPROX_EPS(points[0]->center.y - points[1]->center.y,
                     points[1]->center.y - points[2]->center.y, 1e-6);
}

TEST_CASE("xychart showLegend draws a legend of the titled series only when asked") {
    const std::string chart =
        "xychart-beta\n  x-axis 0 --> 10\n"
        "  scatter \"Models\" [(1, 1), (2, 2)]\n  line \"Front\" [(1, 3), (2, 4)]\n";
    const std::string with = cplot::SvgRenderer().render(
        render("---\nconfig:\n  xyChart:\n    showLegend: true\n---\n" + chart));
    const std::string without = cplot::SvgRenderer().render(render(chart));
    CHECK(with.find(">Models<") != std::string::npos);
    CHECK(with.find(">Front<") != std::string::npos);
    CHECK(without.find(">Models<") == std::string::npos);
}

TEST_CASE("xychart point series and options are refused with a caret on what is wrong") {
    struct Case {
        const char* source;
        const char* message;
        const char* caret;
    };
    const std::string log_x = "---\nconfig:\n  xyChart:\n    xAxis:\n      scale: log\n---\n";
    const std::string log_y = "---\nconfig:\n  xyChart:\n    yAxis:\n      scale: log\n---\n";
    const std::string with_log_x = log_x + "xychart-beta\n  scatter [(10, 1), (0, 2)]\n";
    const std::string with_log_y = log_y + "xychart-beta\n  x-axis [a, b]\n  bar [1, 2]\n";
    const Case cases[] = {
        {"xychart-beta\n  x-axis [a, b]\n  scatter [(1, 2), (2, 3)]\n",
         "points need a numeric x axis, but line 2 declares categories", "["},
        {"xychart-beta\n  bar [(1, 2)]\n", "bars take one value per category, not points", "["},
        {"xychart-beta\n  scatter [1, 2]\n", "a scatter series is a list of points", "["},
        {"xychart-beta\n  scatter [(1, 2), (1)]\n",
         "a point is (x, y) or (x, y, label), this one has 1 entry", "(1)"},
        {"xychart-beta\n  scatter [(1, 2), (a, 3)]\n", "'a' is not a finite number", "a"},
        {"xychart-beta\n  scatter [(1, 2) (2, 3)]\n", "expected ',' or ']' after a point", "("},
        {"xychart-beta\n  scatter [(1, 2), 4]\n",
         "expected a point (x, y): a list holds either values or points", "4"},
        {"xychart-beta\n  scatter [(1, 2, !\"\")]\n", "the point's label is empty", "!\"\""},
        {"xychart-beta\n  scatter {shape: diamond} [(1, 2)]\n",
         "'shape' is not a series option", "shape"},
        {"xychart-beta\n  scatter {marker: diamon} [(1, 2)]\n",
         "(did you mean 'diamond'?)", "diamon"},
        {"xychart-beta\n  scatter {marker: none} [(1, 2)]\n",
         "a scatter series draws only its markers", "none"},
        {"xychart-beta\n  scatter {step: post} [(1, 2)]\n",
         "only a line can be drawn as steps, not a scatter", "step"},
        {"xychart-beta\n  x-axis [a]\n  bar {marker: circle} [1]\n", "a bar has no marker",
         "marker"},
        {"xychart-beta\n  line {color: blurple} [(1, 2)]\n", "'blurple' is not a colour",
         "blurple"},
        {"xychart-beta\n  line {color: red, color: blue} [(1, 2)]\n",
         "the option 'color' is given twice", "color"},
        {"xychart-beta\n  line {step: sideways} [(1, 2)]\n", "'sideways' is not a step mode",
         "sideways"},
        {"xychart-beta horizontal\n  line [(1, 2)]\n", "points are drawn on a vertical chart",
         "xychart-beta horizontal"},
        {"xychart-beta\n  x-axis [a, b]\n  line {step: post} [1, 2]\n",
         "a staircase needs a numeric x axis, but line 2 declares categories", "step"},
        {"xychart-beta horizontal\n  line {step: pre} [1, 2]\n",
         "a staircase is drawn on a vertical chart", "step"},
        {"xychart-beta\n  scatter [(1, 2), (2, 3)]\n  error [1]\n",
         "the error list has 1 amounts but the scatter series above has 2 points", "[1]"},
    };
    for (const Case& c : cases) {
        const std::string source = c.source;
        const cworks::AppError error = refusal(source);
        if (error.summary.find(c.message) == std::string::npos)
            microtest::report_failure(__FILE__, __LINE__, c.message, error.summary.c_str());
        CHECK_EQ(caret_text(source, error), std::string(c.caret));
    }

    const cworks::AppError zero = refusal(with_log_x);
    CHECK(zero.summary.find("0 cannot be drawn on the logarithmic x axis") != std::string::npos);
    CHECK_EQ(caret_text(with_log_x, zero), "0");
    const cworks::AppError bars = refusal(with_log_y);
    CHECK(bars.summary.find("bars grow from zero") != std::string::npos);
    CHECK_EQ(caret_text(with_log_y, bars), "bar [1, 2]");
}

TEST_CASE("xychart front matter keys of the wrong shape are diagnosed, not fatal") {
    const cworks::Diagnostics d = cdiagram::check(
        "---\nconfig:\n  xyChart:\n    xAxis:\n      scale: logarithmic\n"
        "    legendPosition: middle\n---\n"
        "xychart-beta\n  scatter [(1, 2)]\n");
    bool scale = false, legend = false;
    for (const cworks::Diagnostic& diag : d) {
        scale = scale || diag.message.find("xAxis.scale") != std::string::npos;
        legend = legend || diag.message.find("legendPosition") != std::string::npos;
    }
    CHECK(scale);
    CHECK(legend);
}

// -- heatmap-beta ---------------------------------------------------------

namespace {

const char* const kHeatmap =
    "heatmap-beta\n"
    "  title \"Share\"\n"
    "  columns [parse, sort, \"pack, tight\"]\n"
    "  summary \"overall\"\n"
    "  row \"1\" \"model-a\" [0.98, 0.42, failed] [0.7]\n"
    "  row \"2\" \"model-b\" [0.10, , 0.55] [0.3]\n";

} // namespace

TEST_CASE("heatmap draws one cell per entry with its value, hatching and outlines") {
    const std::string percent =
        std::string("---\nconfig:\n  heatmap:\n    valueFormat: percent\n    min: 0\n"
                    "    max: 1\n---\n") + kHeatmap;
    const cplot::Scene scene = render(percent);
    const std::string svg = cplot::SvgRenderer().render(scene);
    for (const char* text : {">98%<", ">42%<", ">10%<", ">55%<", ">70%<", ">30%<", ">model-a<",
                             ">model-b<", ">overall<", ">pack, tight<", ">Share<"})
        if (svg.find(text) == std::string::npos)
            microtest::report_failure(__FILE__, __LINE__, text, "missing from the heatmap");
    // The failed cell is hatched with diagonal lines.
    std::size_t diagonals = 0;
    for (const cplot::PlacedItem& placed : cplot::collect_items(scene.root))
        if (const auto* line = std::get_if<cplot::LineItem>(placed.item))
            if (std::abs(std::abs(line->a.x - line->b.x) - std::abs(line->a.y - line->b.y)) < 1e-6 &&
                std::abs(line->a.x - line->b.x) > 0.1)
                ++diagonals;
    CHECK(diagonals >= 4u);
    check_deterministic(percent);
}

TEST_CASE("heatmap sizes itself from its rows and columns") {
    const cplot::Scene two = render(kHeatmap);
    const cplot::Scene three =
        render(std::string(kHeatmap) + "  row \"3\" \"model-c\" [0.5, 0.5, 0.5] [0.5]\n");
    CHECK_APPROX(two.width, three.width);
    const double row = three.height - two.height;
    CHECK(row >= 16.0);
    CHECK(row <= 18.0);
}

TEST_CASE("heatmap writes each value in the colour that contrasts better with its cell") {
    const cplot::Scene scene = render(
        "---\nconfig:\n  heatmap:\n    showLegend: false\n---\n"
        "heatmap-beta\n  columns [low, high]\n  row \"r\" [0, 1]\n");
    std::vector<const cplot::TextItem*> values;
    for (const cplot::PlacedItem& placed : cplot::collect_items(scene.root))
        if (const auto* text = std::get_if<cplot::TextItem>(placed.item))
            if (text->text == "0" || text->text == "1") values.push_back(text);
    REQUIRE(values.size() == 2u);
    // The lightest YlGnBu cell takes dark text, the darkest light text.
    CHECK(values[0]->color != values[1]->color);
    CHECK(values[0]->color.r < 128);
    CHECK(values[1]->color.r > 128);
}

TEST_CASE("heatmap rows resolve to their statements") {
    std::vector<cdiagram::DrawnRegion> regions;
    cdiagram::RenderOptions options;
    options.regions = &regions;
    (void)render(kHeatmap, options);
    REQUIRE(regions.size() == 2u);
    CHECK_EQ(regions[0].key, "#0");
    CHECK_EQ(regions[1].key, "#1");
    CHECK(regions[1].bounds.y > regions[0].bounds.y);
}

TEST_CASE("heatmap is refused with a caret on what is wrong") {
    struct Case {
        const char* source;
        const char* message;
        const char* caret;
    };
    const Case cases[] = {
        {"heatmap-beta\n  row \"a\" [1]\n  columns [x]\n",
         "the rows come after the columns", "row"},
        {"heatmap-beta\n  columns [x, y]\n  row \"a\" [1]\n",
         "the row has 1 cells but line 2 declares 2 columns", "[1]"},
        {"heatmap-beta\n  columns [x, y]\n  row \"a\" [1, fialed]\n",
         "(did you mean 'failed'?)", "fialed"},
        {"heatmap-beta\n  columns [x]\n  row \"a\" [1] [2]\n",
         "a summary entry needs a summary column", "[2]"},
        {"heatmap-beta\n  columns [x]\n  summary \"all\"\n  row \"a\" [1] [2, 3]\n",
         "the summary list holds one entry, this one has 2", "[2, 3]"},
        {"heatmap-beta\n  columns [x]\n  row 1 \"a\" [1]\n",
         "a row with a prefix quotes both", "\"a\" "},
        {"heatmap-beta\n  columns [x]\n  row [1]\n", "the row has no label", "row"},
        {"heatmap-beta\n  columns [x]\n  columns [y]\n",
         "the columns were declared on line 2 already", "columns"},
        {"heatmap-beta\n  columns [x, ]\n", "a column needs a name", "]"},
        {"heatmap-beta\n  columns [x]\n  row \"a\" [1] extra\n",
         "unexpected text after the cells", "extra"},
        {"heatmap-beta\n  columns [x]\n  row \"a\" [1\n", "the list is never closed", "[1"},
    };
    for (const Case& c : cases) {
        const std::string source = c.source;
        const cworks::AppError error = refusal(source);
        if (error.summary.find(c.message) == std::string::npos)
            microtest::report_failure(__FILE__, __LINE__, c.message, error.summary.c_str());
        CHECK_EQ(caret_text(source, error), std::string(c.caret));
    }
    CHECK(refusal("heatmap-beta\n  title T\n").summary.find("no columns") != std::string::npos);
    CHECK(refusal("heatmap-beta\n  columns [x]\n").summary.find("no row statements") !=
          std::string::npos);
}

TEST_CASE("heatmap subtitle and separator draw a muted line and a dashed group rule") {
    const std::string plain = kHeatmap;
    const std::string grouped =
        std::string(kHeatmap) + "  separator\n  row \"model-c\" [0.5, 0.5, 0.5] [0.5]\n";
    const std::string ungrouped =
        std::string(kHeatmap) + "  row \"model-c\" [0.5, 0.5, 0.5] [0.5]\n";
    const cplot::Scene with = render(grouped);
    const cplot::Scene without = render(ungrouped);
    // The group gap adds 8 px and one dashed rule.
    CHECK_APPROX(with.height - without.height, 8.0);
    std::size_t dashed = 0;
    for (const cplot::PlacedItem& placed : cplot::collect_items(with.root))
        if (const auto* line = std::get_if<cplot::LineItem>(placed.item))
            if (!line->style.dash.empty()) ++dashed;
    CHECK_EQ(dashed, 1u);

    const std::string subtitled = "heatmap-beta\n  title \"T\"\n  subtitle \"Rows in order\"\n"
                                  "  columns [a]\n  row \"r\" [1]\n";
    const cplot::Scene sub = render(subtitled);
    const cplot::Scene bare = render("heatmap-beta\n  title \"T\"\n  columns [a]\n  row \"r\" [1]\n");
    CHECK(sub.height > bare.height);
    const cplot::TextItem* subtitle = nullptr;
    const cplot::TextItem* title = nullptr;
    for (const cplot::PlacedItem& placed : cplot::collect_items(sub.root))
        if (const auto* text = std::get_if<cplot::TextItem>(placed.item)) {
            if (text->text == "Rows in order") subtitle = text;
            if (text->text == "T") title = text;
        }
    REQUIRE(subtitle != nullptr);
    REQUIRE(title != nullptr);
    CHECK(subtitle->pos.y > title->pos.y);
    CHECK(subtitle->font.size < title->font.size);
    CHECK(subtitle->color != title->color);
    (void)plain;
    check_deterministic(grouped);
}

TEST_CASE("heatmap separators stand between two rows") {
    struct Case {
        const char* source;
        const char* message;
        const char* caret;
    };
    const Case cases[] = {
        {"heatmap-beta\n  columns [x]\n  separator\n  row \"a\" [1]\n",
         "there is no row above it yet", "separator"},
        {"heatmap-beta\n  columns [x]\n  row \"a\" [1]\n  separator\n",
         "no row follows it", "separator"},
        {"heatmap-beta\n  columns [x]\n  row \"a\" [1]\n  separator\n  separator\n"
         "  row \"b\" [2]\n",
         "line 4 already separates these rows", "separator"},
        {"heatmap-beta\n  columns [x]\n  row \"a\" [1]\n  separator \"group\"\n  row \"b\" [2]\n",
         "a separator takes nothing after it", " \"group\""},
    };
    for (const Case& c : cases) {
        const std::string source = c.source;
        const cworks::AppError error = refusal(source);
        if (error.summary.find(c.message) == std::string::npos)
            microtest::report_failure(__FILE__, __LINE__, c.message, error.summary.c_str());
        CHECK_EQ(caret_text(source, error), std::string(c.caret));
    }
}

TEST_CASE("xychart subtitle stands under the title") {
    const std::string svg = cplot::SvgRenderer().render(render(
        "xychart-beta\n  title \"Main\"\n  subtitle \"Smaller line\"\n  x-axis [a, b]\n"
        "  bar [1, 2]\n"));
    CHECK(svg.find(">Smaller line<") != std::string::npos);
    CHECK(svg.find(">Main<") < svg.find(">Smaller line<"));
}

TEST_CASE("heatmap configuration sets format, palette and domain") {
    const auto svg_of = [](const std::string& config) {
        return cplot::SvgRenderer().render(
            render("---\nconfig:\n  heatmap:\n" + config + "---\n" + std::string(kHeatmap)));
    };
    CHECK(svg_of("    valueFormat: percent\n    decimals: 1\n").find(">42.0%<") !=
          std::string::npos);
    CHECK(svg_of("    decimals: 2\n").find(">0.42<") != std::string::npos);
    CHECK(svg_of("    showValues: false\n").find(">0.42<") == std::string::npos);
    // Another palette, another fill for the same values.
    CHECK(svg_of("    palette: viridis\n") != svg_of("    palette: ylgnbu\n"));
    CHECK(svg_of("    min: 0\n    max: 10\n") != svg_of(""));

    const cworks::Diagnostics d = cdiagram::check(
        "---\nconfig:\n  heatmap:\n    palette: viridiss\n    valueFormat: permille\n"
        "    decimals: 9\n---\n" + std::string(kHeatmap));
    std::string all;
    for (const cworks::Diagnostic& diag : d) all += diag.message + "\n";
    CHECK(all.find("did you mean 'viridis'") != std::string::npos);
    CHECK(all.find("valueFormat") != std::string::npos);
    CHECK(all.find("decimals") != std::string::npos);
}

TEST_CASE("kanban lays out columns and cards") {
    const std::string src =
        "kanban\n  a[To Do]\n    c1[Task 1]\n    c2[Task 2]\n  b[Done]\n    c3[Task 3]\n";
    const cplot::Scene scene = render(src);
    // 2 column backgrounds + 2 headers + 3 cards (rounded-rect paths)
    CHECK(count<cplot::PathItem>(scene) >= 5u);
    check_deterministic(src);
}

TEST_CASE("monochrome themes render kanban categories in grayscale") {
    const std::string src =
        "kanban\n  todo[To Do]\n    draft[Draft]\n  done[Done]\n    ship[Ship]\n";
    cdiagram::RenderOptions options;
    options.theme = cplot::Theme::monochrome();
    options.theme_name = "monochrome";
    options.mode = cdiagram::ThemeMode::Light;
    const std::string svg = cplot::SvgRenderer().render(render(src, options));

    // The named monochrome theme overrides an earlier Light mode rather than
    // leaving the familiar blue/orange series behind.
    CHECK(svg.find("#555555") != std::string::npos);
    CHECK(svg.find("#888888") != std::string::npos);
    CHECK(svg.find("#4C78A8") == std::string::npos);
    CHECK(svg.find("#F58518") == std::string::npos);
}

TEST_CASE("packet lays fields on a bit grid") {
    const std::string src =
        "packet-beta\n  0-15: \"A\"\n  16-31: \"B\"\n  32-63: \"C\"\n";
    const cplot::Scene scene = render(src);
    CHECK(count<cplot::RectItem>(scene) >= 3u);  // one cell per field
    check_deterministic(src);
}

TEST_CASE("requirement links a requirement and an element") {
    const std::string src =
        "requirementDiagram\n"
        "  requirement r { id: 1 }\n"
        "  element e { type: test }\n"
        "  e - satisfies -> r\n";
    const cplot::Scene scene = render(src);
    CHECK(count<cplot::RectItem>(scene) >= 2u);      // two boxes
    CHECK(count<cplot::PolylineItem>(scene) >= 1u);  // the relation
    check_deterministic(src);
}

TEST_CASE("gitGraph places commits on branch lanes") {
    const std::string src =
        "gitGraph\n  commit\n  branch dev\n  commit\n  checkout main\n  commit\n"
        "  merge dev\n";
    const cplot::Scene scene = render(src);
    CHECK(count<cplot::CircleItem>(scene) >= 4u);  // commit dots
    check_deterministic(src);
}

TEST_CASE("new types report errors on empty bodies") {
    CHECK_THROWS_AS(render("xychart-beta\n  title \"x\"\n"), cdiagram::Error);
    CHECK_THROWS_AS(render("kanban\n"), cdiagram::Error);
    CHECK_THROWS_AS(render("packet-beta\n"), cdiagram::Error);
    CHECK_THROWS_AS(render("requirementDiagram\n"), cdiagram::Error);
    CHECK_THROWS_AS(render("gitGraph\n"), cdiagram::Error);
}

TEST_CASE("quadrant per-point styling never costs the data point (S0)") {
    const cplot::Scene scene = render(
        "quadrantChart\n"
        "  title T\n"
        "  A: [0.2, 0.4] radius: 12\n"
        "  B: [0.7, 0.6]\n");
    CHECK(count<cplot::CircleItem>(scene) == 2u);  // both points survive
}

TEST_CASE("block and quadrant styling directives apply (S3)") {
    const std::string block = cplot::SvgRenderer().render(
        render("block-beta\n  columns 2\n  A[\"Store\"] B[\"Query\"]\n"
               "  style A fill:#f96,stroke:#333\n"));
    CHECK(block.find("#FF9966") != std::string::npos);
    const cplot::Scene quadrant = render(
        "quadrantChart\n  title T\n  classDef big radius: 12\n"
        "  A:::big: [0.2, 0.4]\n  B: [0.7, 0.6] color: #ff0000\n");
    // A's radius comes from the classDef, B's colour from the inline tail.
    std::size_t big = 0, red = 0;
    for (const cplot::PlacedItem& placed : cplot::collect_items(quadrant.root)) {
        if (const auto* circle = std::get_if<cplot::CircleItem>(placed.item)) {
            if (circle->radius == 12.0) ++big;
            if (circle->style.fill && circle->style.fill->hex() == "#FF0000") ++red;
        }
    }
    CHECK(big == 1u);
    CHECK(red == 1u);
}

TEST_CASE("quadrant rgb() classDefs and lone stroke-width apply (review)") {
    const cplot::Scene scene = render(
        "quadrantChart\n  classDef hot color: rgb(255,0,0)\n"
        "  A:::hot: [0.2, 0.4]\n  B: [0.7, 0.6] stroke-width: 3\n");
    std::size_t red = 0, stroked = 0;
    for (const cplot::PlacedItem& placed : cplot::collect_items(scene.root)) {
        if (const auto* circle = std::get_if<cplot::CircleItem>(placed.item)) {
            if (circle->style.fill && circle->style.fill->hex() == "#FF0000") ++red;
            if (circle->style.stroke && circle->style.stroke_width == 3.0) ++stroked;
        }
    }
    CHECK(red == 1u);
    CHECK(stroked == 1u);
}

TEST_CASE("gitgraph commit types, ids, and cherry-picks render (S5)") {
    const std::string src =
        "gitGraph\n"
        "  commit id: \"base\"\n"
        "  commit type: HIGHLIGHT tag: \"v1\"\n"
        "  branch feature\n"
        "  commit type: REVERSE\n"
        "  checkout main\n"
        "  cherry-pick id: \"base\"\n";
    const cplot::Scene scene = render(src);
    CHECK(count<cplot::RectItem>(scene) >= 1u);   // the HIGHLIGHT square
    const std::string svg = cplot::SvgRenderer().render(render(src));
    CHECK(svg.find(">base<") != std::string::npos);  // id label under the dot
    CHECK(svg.find("stroke-dasharray") != std::string::npos);  // cherry-pick link
    CHECK(cdiagram::check(src).empty());
}

TEST_CASE("timeline sections group and colour their periods (S5)") {
    const std::string src =
        "timeline\n"
        "  title History\n"
        "  section Ancient\n"
        "  3000 BC : writing\n"
        "  500 BC : philosophy\n"
        "  section Modern\n"
        "  1900 : flight\n";
    const std::string svg = cplot::SvgRenderer().render(render(src));
    CHECK(svg.find(">Ancient<") != std::string::npos);
    CHECK(svg.find(">Modern<") != std::string::npos);
    CHECK(cdiagram::check(src).empty());
}

TEST_CASE("gantt and journey colours follow the render mode (S5)") {
    const std::string src =
        "gantt\n  title T\n  section S\n  Task A : done, 2026-01-01, 3d\n"
        "  Task B : active, 2026-01-04, 2d\n";
    cdiagram::RenderOptions dark;
    dark.mode = cdiagram::ThemeMode::Dark;
    const std::string svg = cplot::SvgRenderer().render(cdiagram::render(src, dark));
    CHECK(svg.find("#4C78A8") == std::string::npos);  // light-mode active blue
    CHECK(svg.find("#5B8DBE") != std::string::npos);  // dark-mode active blue
}

TEST_CASE("engine high contrast theme strengthens semantic diagram colours") {
    const std::string source =
        "gantt\n  title T\n  section S\n"
        "  Task A : active, 2026-01-01, 3d\n";
    cdiagram::RenderOptions light;
    light.theme = cplot::Theme::high_contrast();
    const std::string light_svg =
        cplot::SvgRenderer().render(cdiagram::render(source, light));
    CHECK(light_svg.find("#003B73") != std::string::npos);
    CHECK(light_svg.find("#4C78A8") == std::string::npos);

    cdiagram::RenderOptions dark = light;
    dark.mode = cdiagram::ThemeMode::Dark;
    const std::string dark_svg =
        cplot::SvgRenderer().render(cdiagram::render(source, dark));
    CHECK(dark_svg.find("#73B7FF") != std::string::npos);
    CHECK(dark_svg.find("#5B8DBE") == std::string::npos);
}
