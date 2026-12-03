// ckdiagram — Mermaid XY-chart syntax adapter
// SPDX-FileCopyrightText: 2026 Dr. Christian Klukas
// SPDX-License-Identifier: MIT
//
// Parsing and Mermaid diagnostics live here. cplot owns categorical/numeric
// axes, bar and line series, validation, layout, and scene construction.
//
// Every `bar` and `line` statement is a series of its own, in the order it
// was written: bars group side by side within a category, lines overlay
// them, and each takes the next colour of the theme. `xychart-beta
// horizontal` turns the whole chart on its side — the categories run down
// the y axis and the values along x — while `x-axis` and `y-axis` keep
// naming the category and the value axis, as they do in Mermaid.
//
// Extensions of this suite, which Mermaid's own renderers reject:
//
// - An `error` line directly below a series gives its error amounts — one
//   list for symmetric whiskers, two for the amount below and the amount
//   above each value.
// - `scatter` draws a point series: markers only, no connecting line. Its
//   list holds (x, y) points on a numeric x axis, and a `line` may be written
//   with points too. A point may carry a label, `(x, y, "name")`; labels are
//   placed clear of markers and of each other, and one that finds no room is
//   left out unless it is required, `(x, y, !"name")`.
// - `{marker: diamond, color: "#d62728", step: post}` after a series title
//   sets that series' marker shape, colour and (for a line) staircase.
// - Front matter `config.xyChart.xAxis.scale: log` (or `yAxis`) draws that
//   axis logarithmically; `showLegend: true` adds a legend of the titled
//   series, placed by `legendPosition`.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <cworks/app_error.hpp>
#include <cworks/format.hpp>
#include <cworks/text.hpp>
#include <cplot/color.hpp>

#include "builders.hpp"
#include "frontmatter.hpp"
#include "chart_adapter.hpp"
#include "cdiagram/error.hpp"
#include "diagnostics.hpp"
#include "source.hpp"

namespace cdiagram::detail {
namespace {

constexpr std::string_view kType = "xychart-beta";

/// Byte offset of each line's first character in the source exactly as the
/// caller wrote it, so a refusal can put its caret where the author looks.
class LineStarts {
public:
    explicit LineStarts(std::string_view source) {
        starts_.push_back(0);
        for (std::size_t i = 0; i < source.size(); ++i)
            if (source[i] == '\n') starts_.push_back(i + 1);
    }

    /// Where `column` of a significant line's trimmed text lies in the source.
    std::size_t offset(const SourceLine& line, std::size_t column) const {
        const std::size_t start = line.number - 1 < starts_.size() ? starts_[line.number - 1] : 0;
        return start + line.indent + column;
    }

private:
    std::vector<std::size_t> starts_;
};

/// A refusal anchored on the text that caused it: the message names the
/// line, and the structured error carries the span for a frontend's caret.
[[noreturn]] void refuse(const LineStarts& starts, const SourceLine& line, std::size_t column,
                         std::size_t length, const std::string& what) {
    cworks::AppError error = cworks::validation_failed(at_line(kType, line.number, what));
    error.source_span =
        cworks::SourceSpan{starts.offset(line, column), std::max<std::size_t>(length, 1)};
    throw Error(std::move(error));
}

/// One entry of a bracketed list, with where it sits in its line's text.
struct ListItem {
    std::string text;       ///< trimmed and unquoted
    std::size_t column = 0; ///< offset of the trimmed entry in the line
    std::size_t length = 0; ///< length of the trimmed entry
};

/// One bracketed list: its entries and the columns of its brackets.
struct BracketList {
    std::vector<ListItem> items;
    std::size_t open = 0;
    std::size_t close = 0;

    std::size_t length() const { return close - open + 1; }
};

/// Read the bracketed list that starts at `open` (a '['). Commas inside
/// double quotes belong to the entry. Returns nullopt when the list is never
/// closed.
std::optional<BracketList> read_list(const std::string& text, std::size_t open) {
    BracketList list;
    list.open = open;
    bool quoted = false;
    std::size_t entry = open + 1;
    const auto finish = [&](std::size_t end) {
        std::size_t first = entry;
        std::size_t last = end;
        while (first < last && (text[first] == ' ' || text[first] == '\t')) ++first;
        while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t')) --last;
        list.items.push_back(
            {unquote(std::string_view(text).substr(first, last - first)), first, last - first});
    };
    for (std::size_t i = open + 1; i < text.size(); ++i) {
        if (text[i] == '"') quoted = !quoted;
        if (quoted) continue;
        if (text[i] == ',') {
            finish(i);
            entry = i + 1;
        } else if (text[i] == ']') {
            finish(i);
            list.close = i;
            return list;
        }
    }
    return std::nullopt;
}

std::size_t skip_blanks(const std::string& text, std::size_t at) {
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at;
    return at;
}

/// The bracketed list that starts at or after `from`, refused with a caret
/// when it is missing or never closed.
BracketList required_list(const LineStarts& starts, const SourceLine& line, std::size_t from,
                          const std::string& what) {
    const std::string& text = line.text;
    const std::size_t open = text.find('[', from);
    if (open == std::string::npos)
        refuse(starts, line, from, text.size() - from, "expected " + what);
    const std::optional<BracketList> list = read_list(text, open);
    if (!list) refuse(starts, line, open, text.size() - open, "the list is never closed with ']'");
    return *list;
}

struct AxisSpec {
    std::string label;
    bool explicit_range = false;
    double minimum = 0.0;
    double maximum = 0.0;
};

bool parse_range(std::string text, AxisSpec& axis) {
    text = cworks::trim(text);
    const std::size_t arrow = text.find("-->");
    if (arrow == std::string::npos) {
        axis.label = unquote(text);
        return false;
    }
    const std::string right = cworks::trim(text.substr(arrow + 3));
    std::string left = cworks::trim(text.substr(0, arrow));
    const std::size_t separator = left.find_last_of(" \t");
    const std::string lower =
        separator == std::string::npos ? left : left.substr(separator + 1);
    double minimum = 0.0;
    double maximum = 0.0;
    if (!parse_number(lower, minimum) || !parse_number(right, maximum) ||
        !std::isfinite(minimum) || !std::isfinite(maximum)) {
        axis.label = unquote(left);
        return false;
    }
    if (!(minimum < maximum))
        throw Error(cworks::validation_failed("xychart-beta: axis range needs minimum < maximum"));
    axis.label = separator == std::string::npos
                     ? std::string{}
                     : unquote(cworks::trim(left.substr(0, separator)));
    axis.explicit_range = true;
    axis.minimum = minimum;
    axis.maximum = maximum;
    return true;
}

std::vector<double> positions(std::size_t count, const AxisSpec& axis) {
    std::vector<double> out(count);
    if (count == 0) return out;
    if (axis.explicit_range) {
        if (count == 1) {
            out[0] = (axis.minimum + axis.maximum) / 2.0;
        } else {
            const double step = (axis.maximum - axis.minimum) /
                                static_cast<double>(count - 1);
            for (std::size_t i = 0; i < count; ++i)
                out[i] = axis.minimum + static_cast<double>(i) * step;
        }
    } else {
        for (std::size_t i = 0; i < count; ++i)
            out[i] = static_cast<double>(i);
    }
    return out;
}

/// The `error` line of a series: distances below and above each value. A
/// symmetric line fills both from its one list. NaN marks an empty entry,
/// which is the engine's own "no whisker at this point".
struct ErrorAmounts {
    std::vector<double> lower;
    std::vector<double> upper;
    SourceLine line;
};

/// The text after a list that must end the statement.
void refuse_trailing(const LineStarts& starts, const SourceLine& line, std::size_t after,
                     const std::string& what) {
    after = skip_blanks(line.text, after);
    if (after < line.text.size())
        refuse(starts, line, after, line.text.size() - after, "unexpected text after " + what);
}

/// The numbers of a value list, each finite.
std::vector<double> list_values(const LineStarts& starts, const SourceLine& line,
                                const BracketList& list) {
    std::vector<double> values;
    values.reserve(list.items.size());
    for (const ListItem& item : list.items) {
        double value = 0.0;
        if (!parse_number(item.text, value) || !std::isfinite(value))
            refuse(starts, line, item.column, item.length,
                   "'" + item.text + "' is not a finite number");
        values.push_back(value);
    }
    return values;
}

enum class SeriesKind { Bar, Line, Scatter };

const char* kind_name(SeriesKind kind) {
    switch (kind) {
    case SeriesKind::Bar: return "bar";
    case SeriesKind::Line: return "line";
    case SeriesKind::Scatter: return "scatter";
    }
    return "bar";
}

/// Where a number was written, for a caret on it.
struct NumberSpan {
    std::size_t column = 0;
    std::size_t length = 0;
};

/// One (x, y) point of a point list, with its optional label.
struct DataPoint {
    double x = 0.0;
    double y = 0.0;
    NumberSpan x_span;
    NumberSpan y_span;
    std::string label;     ///< empty: the point has no label
    bool required = false; ///< `!"label"`: shown even where it cannot be placed clear
};

/// `{marker: diamond, color: "#d62728", step: post}` after a series title.
struct SeriesOptions {
    std::optional<cplot::Marker> marker;
    std::optional<cplot::Color> color;
    std::optional<cplot::StepMode> step;
    NumberSpan step_span; ///< where `step` was written, for a refusal
};

/// One `bar`, `line` or `scatter` statement, kept in source order. A series
/// is either a value list read against the x axis (`values`, with `list`
/// where it was written) or a point list (`points`).
struct Series {
    SeriesKind kind = SeriesKind::Bar;
    std::string title;
    SeriesOptions options;
    std::vector<double> values;
    std::vector<DataPoint> points;
    bool point_list = false;
    SourceLine line;
    BracketList list; ///< where the list was written, for diagnostics
    std::optional<ErrorAmounts> error;

    std::size_t count() const { return point_list ? points.size() : values.size(); }
};

/// One list of an `error` line: a finite distance >= 0 per value, or an
/// empty entry for no whisker there.
std::vector<double> error_list(const LineStarts& starts, const SourceLine& line,
                               const BracketList& list, const Series& owner) {
    std::vector<double> amounts;
    amounts.reserve(list.items.size());
    for (const ListItem& item : list.items) {
        if (item.text.empty()) {
            amounts.push_back(std::nan(""));
            continue;
        }
        double amount = 0.0;
        if (!parse_number(item.text, amount) || !std::isfinite(amount))
            refuse(starts, line, item.column, item.length,
                   "'" + item.text + "' is not a number: write a distance >= 0, or leave the "
                   "entry empty for no whisker");
        if (amount < 0.0)
            refuse(starts, line, item.column, item.length,
                   "'" + item.text + "' is negative: an error amount is a distance from the "
                   "value, so write '" + item.text.substr(1) + "'");
        amounts.push_back(amount);
    }
    if (amounts.size() != owner.count())
        refuse(starts, line, list.open, list.length(),
               "the error list has " + std::to_string(amounts.size()) + " amounts but the " +
                   kind_name(owner.kind) + " series above has " +
                   std::to_string(owner.count()) + (owner.point_list ? " points" : " values"));
    return amounts;
}

/// `error [e, ...]` or `error [lower, ...] [upper, ...]` for `owner`, the
/// series directly above it.
ErrorAmounts error_amounts(const LineStarts& starts, const SourceLine& line,
                           const Series& owner) {
    const std::string& text = line.text;
    ErrorAmounts out;
    out.line = line;
    const BracketList first = required_list(starts, line, 5, "an [amount, ...] list");
    out.lower = error_list(starts, line, first, owner);
    std::size_t after = skip_blanks(text, first.close + 1);
    if (after < text.size() && text[after] == '[') {
        const BracketList second = required_list(starts, line, after, "an [amount, ...] list");
        out.upper = error_list(starts, line, second, owner);
        after = skip_blanks(text, second.close + 1);
    } else {
        out.upper = out.lower;
    }
    if (after < text.size())
        refuse(starts, line, after, text.size() - after,
               "unexpected text after the error lists: write one list for symmetric "
               "amounts or two for the amounts below and above");
    return out;
}

/// The column just past the quoted text that opens at `open`, or npos when
/// the quote is never closed.
std::size_t past_quote(const std::string& text, std::size_t open) {
    const std::size_t close = text.find('"', open + 1);
    return close == std::string::npos ? std::string::npos : close + 1;
}

/// Split `text[from, to)` at the commas that stand outside double quotes,
/// each part trimmed, with where it lies.
std::vector<ListItem> split_parts(const std::string& text, std::size_t from, std::size_t to) {
    std::vector<ListItem> parts;
    bool quoted = false;
    std::size_t start = from;
    const auto finish = [&](std::size_t end) {
        std::size_t first = start;
        std::size_t last = end;
        while (first < last && (text[first] == ' ' || text[first] == '\t')) ++first;
        while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t')) --last;
        parts.push_back({text.substr(first, last - first), first, last - first});
    };
    for (std::size_t i = from; i < to; ++i) {
        if (text[i] == '"') quoted = !quoted;
        if (!quoted && text[i] == ',') {
            finish(i);
            start = i + 1;
        }
    }
    finish(to);
    return parts;
}

const std::vector<std::string>& option_keys() {
    static const std::vector<std::string> keys = {"marker", "color", "step"};
    return keys;
}

const std::vector<std::string>& marker_names() {
    static const std::vector<std::string> names = {"circle", "square", "diamond", "triangle",
                                                   "cross",  "plus",   "none"};
    return names;
}

cplot::Marker marker_from(std::string_view name) {
    if (name == "square") return cplot::Marker::Square;
    if (name == "diamond") return cplot::Marker::Diamond;
    if (name == "triangle") return cplot::Marker::TriangleUp;
    if (name == "cross") return cplot::Marker::Cross;
    if (name == "plus") return cplot::Marker::Plus;
    if (name == "none") return cplot::Marker::None;
    return cplot::Marker::Circle;
}

/// Refuse `value` (written at `part`) as not one of `known`, suggesting the
/// closest spelling.
[[noreturn]] void refuse_choice(const LineStarts& starts, const SourceLine& line,
                                const ListItem& part, const std::string& what,
                                const std::string& value, const std::vector<std::string>& known) {
    std::string message = "'" + value + "' is not " + what + ": write one of " +
                          cworks::joined(known);
    const std::string suggestion = cworks::closest_match(value, known);
    if (!suggestion.empty()) message += " (did you mean '" + suggestion + "'?)";
    refuse(starts, line, part.column, part.length, message);
}

/// The options block `{key: value, ...}` from `open` (a '{') to `close`.
SeriesOptions series_options(const LineStarts& starts, const SourceLine& line, SeriesKind kind,
                             std::size_t open, std::size_t close) {
    const std::string& text = line.text;
    SeriesOptions options;
    std::vector<std::string> seen;
    for (const ListItem& part : split_parts(text, open + 1, close)) {
        if (part.text.empty()) {
            if (close == open + 1 || skip_blanks(text, open + 1) == close) break;
            refuse(starts, line, part.column, 1, "an empty option: write key: value");
        }
        const std::size_t colon = part.text.find(':');
        if (colon == std::string::npos)
            refuse(starts, line, part.column, part.length,
                   "an option is written key: value, as in marker: diamond");
        const std::string key = cworks::trim(part.text.substr(0, colon));
        const std::string value = unquote(cworks::trim(part.text.substr(colon + 1)));
        const ListItem key_part{key, part.column, key.size()};
        const std::size_t value_at = skip_blanks(text, part.column + colon + 1);
        const ListItem value_part{value, value_at, part.column + part.length - value_at};
        if (std::find(option_keys().begin(), option_keys().end(), key) == option_keys().end())
            refuse_choice(starts, line, key_part, "a series option", key, option_keys());
        if (std::find(seen.begin(), seen.end(), key) != seen.end())
            refuse(starts, line, key_part.column, key_part.length,
                   "the option '" + key + "' is given twice");
        seen.push_back(key);
        if (key == "marker") {
            if (kind == SeriesKind::Bar)
                refuse(starts, line, key_part.column, key_part.length,
                       "a bar has no marker: only color applies to bars");
            if (std::find(marker_names().begin(), marker_names().end(), value) ==
                marker_names().end())
                refuse_choice(starts, line, value_part, "a marker shape", value, marker_names());
            if (kind == SeriesKind::Scatter && value == "none")
                refuse(starts, line, value_part.column, value_part.length,
                       "a scatter series draws only its markers, so it needs one");
            options.marker = marker_from(value);
        } else if (key == "color") {
            options.color = cplot::parse_css_color(value);
            if (!options.color)
                refuse(starts, line, value_part.column, value_part.length,
                       "'" + value + "' is not a colour: write #rgb, #rrggbb or a CSS colour name");
        } else {
            if (kind != SeriesKind::Line)
                refuse(starts, line, key_part.column, key_part.length,
                       std::string("only a line can be drawn as steps, not a ") +
                           kind_name(kind));
            static const std::vector<std::string> modes = {"post", "pre", "mid"};
            options.step_span = {key_part.column, key_part.length};
            if (value == "post") options.step = cplot::StepMode::Post;
            else if (value == "pre") options.step = cplot::StepMode::Pre;
            else if (value == "mid") options.step = cplot::StepMode::Mid;
            else refuse_choice(starts, line, value_part, "a step mode", value, modes);
        }
    }
    return options;
}

/// A point list `[(x, y), (x, y, label), ...]` that opens at `open` (a '[').
/// Returns the points and sets `close` to the closing bracket.
std::vector<DataPoint> point_list(const LineStarts& starts, const SourceLine& line, std::size_t open,
                              std::size_t& close) {
    const std::string& text = line.text;
    std::vector<DataPoint> points;
    std::size_t at = skip_blanks(text, open + 1);
    if (at < text.size() && text[at] == ']')
        refuse(starts, line, open, at - open + 1, "the point list is empty");
    while (true) {
        if (at >= text.size())
            refuse(starts, line, open, text.size() - open, "the list is never closed with ']'");
        if (text[at] != '(')
            refuse(starts, line, at, 1,
                   "expected a point (x, y): a list holds either values or points, not both");
        // The point's closing parenthesis, outside any quoted label.
        std::size_t end = at + 1;
        bool quoted = false;
        while (end < text.size() && (quoted || text[end] != ')')) {
            if (text[end] == '"') quoted = !quoted;
            ++end;
        }
        if (end >= text.size())
            refuse(starts, line, at, text.size() - at, "the point is never closed with ')'");
        const std::vector<ListItem> parts = split_parts(text, at + 1, end);
        if (parts.size() < 2 || parts.size() > 3)
            refuse(starts, line, at, end - at + 1,
                   "a point is (x, y) or (x, y, label), this one has " +
                       std::to_string(parts.size()) + (parts.size() == 1 ? " entry" : " entries"));
        DataPoint point;
        for (int axis = 0; axis < 2; ++axis) {
            const ListItem& part = parts[static_cast<std::size_t>(axis)];
            double value = 0.0;
            if (!parse_number(part.text, value) || !std::isfinite(value))
                refuse(starts, line, part.column, std::max<std::size_t>(part.length, 1),
                       "'" + part.text + "' is not a finite number");
            (axis == 0 ? point.x : point.y) = value;
            (axis == 0 ? point.x_span : point.y_span) = {part.column, part.length};
        }
        if (parts.size() == 3) {
            std::string label = parts[2].text;
            if (!label.empty() && label.front() == '!') {
                point.required = true;
                label = cworks::trim(label.substr(1));
            }
            point.label = unquote(label);
            if (point.label.empty())
                refuse(starts, line, parts[2].column, std::max<std::size_t>(parts[2].length, 1),
                       "the point's label is empty: write a label or leave the entry out");
        }
        points.push_back(std::move(point));
        at = skip_blanks(text, end + 1);
        if (at < text.size() && text[at] == ']') {
            close = at;
            return points;
        }
        if (at >= text.size() || text[at] != ',')
            refuse(starts, line, at, at < text.size() ? 1 : 0,
                   "expected ',' or ']' after a point");
        at = skip_blanks(text, at + 1);
    }
}

/// A `bar`, `line` or `scatter` statement: `kind ["title"] [{options}] [list]`.
Series read_series(const LineStarts& starts, const SourceLine& line, SeriesKind kind,
                   std::size_t keyword_length) {
    const std::string& text = line.text;
    Series series;
    series.kind = kind;
    series.line = line;
    std::size_t at = skip_blanks(text, keyword_length);
    // The title: quoted text, or the words before the options or the list.
    if (at < text.size() && text[at] == '"') {
        const std::size_t past = past_quote(text, at);
        if (past == std::string::npos)
            refuse(starts, line, at, text.size() - at, "the title's quote is never closed");
        series.title = text.substr(at + 1, past - at - 2);
        at = skip_blanks(text, past);
    } else {
        const std::size_t stop = text.find_first_of("{[", at);
        const std::size_t end = stop == std::string::npos ? text.size() : stop;
        series.title = cworks::trim(text.substr(at, end - at));
        at = end;
    }
    if (at < text.size() && text[at] == '{') {
        std::size_t close = at + 1;
        bool quoted = false;
        while (close < text.size() && (quoted || text[close] != '}')) {
            if (text[close] == '"') quoted = !quoted;
            ++close;
        }
        if (close >= text.size())
            refuse(starts, line, at, text.size() - at, "the options are never closed with '}'");
        series.options = series_options(starts, line, kind, at, close);
        at = skip_blanks(text, close + 1);
    }
    if (at >= text.size() || text[at] != '[')
        refuse(starts, line, at, text.size() > at ? text.size() - at : 0,
               kind == SeriesKind::Scatter ? "expected a non-empty [(x, y), ...] point list"
                                           : "expected a non-empty [value, ...] list");
    const std::size_t inside = skip_blanks(text, at + 1);
    series.point_list = inside < text.size() && text[inside] == '(';
    if (series.point_list) {
        if (kind == SeriesKind::Bar)
            refuse(starts, line, at, 1,
                   "bars take one value per category, not points: write bar [value, ...]");
        std::size_t close = at;
        series.points = point_list(starts, line, at, close);
        series.list.open = at;
        series.list.close = close;
        refuse_trailing(starts, line, close + 1, "the point list");
    } else {
        if (kind == SeriesKind::Scatter)
            refuse(starts, line, at, 1,
                   "a scatter series is a list of points: write [(x, y), ...]");
        series.list = required_list(starts, line, at, "a non-empty [value, ...] list");
        refuse_trailing(starts, line, series.list.close + 1, "the value list");
        series.values = list_values(starts, line, series.list);
    }
    return series;
}

/// `xychart-beta [vertical|horizontal]`, then config.xyChart.chartOrientation.
/// The keyword line is what the author reads, so it wins over front matter.
bool horizontal_orientation(const SourceLine& header, const FrontMatter& matter,
                            const RenderOptions& options) {
    static const std::vector<std::string> known = {"vertical", "horizontal"};
    const std::size_t space = header.text.find_first_of(" \t");
    const std::string written =
        space == std::string::npos ? std::string{} : cworks::trim(header.text.substr(space));
    if (written == "horizontal") return true;
    if (written == "vertical") return false;
    if (!written.empty()) {
        diagnose_unrecognized(options, kType, header.number, written, known);
        return false;
    }
    const std::optional<std::string> configured = matter.text("chartOrientation");
    if (!configured || *configured == "vertical") return false;
    if (*configured == "horizontal") return true;
    diagnose_unrecognized(options, kType, 1, *configured, known);
    return false;
}

/// config.xyChart.<axis>.scale: true for `log`, false for `linear` or none.
bool log_scale(const FrontMatter& matter, const RenderOptions& options, const char* axis) {
    const std::string key = std::string(axis) + ".scale";
    const std::optional<std::string> scale = matter.text(key);
    if (!scale || *scale == "linear") return false;
    if (*scale == "log") return true;
    diagnose_unsupported(options, kType, 1, key,
                         "expects linear or log, got '" + *scale + "'");
    return false;
}

/// config.xyChart.legendPosition, Auto (inside the plot) when absent.
cplot::LegendPosition legend_position(const FrontMatter& matter, const RenderOptions& options) {
    const std::optional<std::string> written = matter.text("legendPosition");
    if (!written || *written == "auto") return cplot::LegendPosition::Auto;
    if (*written == "top") return cplot::LegendPosition::Top;
    if (*written == "bottom") return cplot::LegendPosition::Bottom;
    if (*written == "left") return cplot::LegendPosition::Left;
    if (*written == "right") return cplot::LegendPosition::Right;
    diagnose_unsupported(options, kType, 1, "legendPosition",
                         "expects auto, top, bottom, left or right, got '" + *written + "'");
    return cplot::LegendPosition::Auto;
}

/// A log axis holds positive numbers only: refuse the first value that is
/// not, with a caret on it.
void require_positive(const LineStarts& starts, const Series& series, bool x, const char* axis) {
    const auto refuse_at = [&](const NumberSpan& span, double value) {
        refuse(starts, series.line, span.column, span.length,
               cworks::format_double(value) + " cannot be drawn on the logarithmic " + axis +
                   " axis, which holds positive numbers only");
    };
    if (series.point_list) {
        for (const DataPoint& point : series.points) {
            if (x && !(point.x > 0.0)) refuse_at(point.x_span, point.x);
            if (!x && !(point.y > 0.0)) refuse_at(point.y_span, point.y);
        }
        return;
    }
    if (x) return; // a value list's x positions are checked with the axis range
    for (std::size_t i = 0; i < series.values.size(); ++i)
        if (!(series.values[i] > 0.0))
            refuse_at({series.list.items[i].column, series.list.items[i].length},
                      series.values[i]);
}

/// Draw one series into the panel; `id` is its hit identity.
void draw_series(cplot::Figure& figure, cplot::Axes& panel, const Series& entry,
                 std::uint64_t id, bool horizontal, const std::vector<std::string>& categories,
                 const AxisSpec& x_axis, bool titled_legend) {
    const std::string label = titled_legend ? entry.title : std::string{};
    if (entry.kind == SeriesKind::Bar && !categories.empty()) {
        cplot::BarSeries& bar = horizontal ? panel.barh(categories, entry.values)
                                           : panel.bar(categories, entry.values);
        bar.hit_id(id).label(label);
        if (entry.options.color) bar.color(*entry.options.color);
        // A bar's whisker runs along the value axis whichever way the bar
        // faces. Its lower half crosses the bar, so it takes the axis colour:
        // in the bar's own colour it would vanish where it matters.
        if (entry.error)
            bar.value_error(entry.error->lower, entry.error->upper)
                .error_color(figure.current_theme().axis_color);
        return;
    }
    if (entry.kind == SeriesKind::Bar) {
        auto& bar = panel.xbar(positions(entry.values.size(), x_axis), entry.values);
        bar.hit_id(id).label(label);
        if (entry.options.color) bar.color(*entry.options.color);
        return;
    }

    if (entry.point_list) {
        std::vector<double> xs, ys;
        std::vector<std::string> names;
        std::vector<bool> required;
        bool labelled = false;
        for (const DataPoint& point : entry.points) {
            xs.push_back(point.x);
            ys.push_back(point.y);
            names.push_back(point.label);
            required.push_back(point.required);
            labelled = labelled || !point.label.empty();
        }
        const auto finish = [&](auto& series, cplot::Marker marker, double size) {
            series.hit_id(id).label(label);
            series.marker(marker, size);
            if (entry.options.color) series.color(*entry.options.color);
            if (labelled) series.point_labels(names).required_point_labels(required);
            if (entry.error) series.y_error(entry.error->lower, entry.error->upper);
        };
        if (entry.kind == SeriesKind::Scatter) {
            cplot::ScatterSeries& scatter = panel.scatter(xs, ys);
            scatter.hit_id(id).label(label);
            scatter.marker(entry.options.marker.value_or(cplot::Marker::Circle)).marker_size(4.0);
            if (entry.options.color) scatter.color(*entry.options.color);
            if (labelled) scatter.point_labels(names).required_point_labels(required);
            if (entry.error) scatter.y_error(entry.error->lower, entry.error->upper);
        } else if (entry.options.step) {
            finish(panel.step(xs, ys, *entry.options.step),
                   entry.options.marker.value_or(cplot::Marker::Circle), 3.5);
        } else {
            finish(panel.line(xs, ys), entry.options.marker.value_or(cplot::Marker::Circle), 3.5);
        }
        return;
    }

    const cplot::Marker marker = entry.options.marker.value_or(cplot::Marker::Circle);
    if (entry.options.step) {
        // Refused on categories and on a chart on its side, so the value
        // list stands at the numeric axis' evenly spaced positions.
        const std::vector<double> xs = positions(entry.values.size(), x_axis);
        cplot::StepSeries& step = panel.step(xs, entry.values, *entry.options.step);
        step.marker(marker, 3.5).hit_id(id).label(label);
        if (entry.options.color) step.color(*entry.options.color);
        if (entry.error) step.y_error(entry.error->lower, entry.error->upper);
        return;
    }
    cplot::LineSeries& line =
        !categories.empty()
            ? panel.line(categories, entry.values).horizontal(horizontal)
        : horizontal ? panel.line(entry.values, positions(entry.values.size(), x_axis))
                     : panel.line(positions(entry.values.size(), x_axis), entry.values);
    line.marker(marker, 3.5).hit_id(id).label(label);
    if (entry.options.color) line.color(*entry.options.color);
    // A line's values run along x once the chart is on its side.
    if (entry.error) {
        if (horizontal)
            line.x_error(entry.error->lower, entry.error->upper);
        else
            line.y_error(entry.error->lower, entry.error->upper);
    }
}

} // namespace

cplot::Scene build_xychart(std::string_view source,
                           const RenderOptions& options) {
    const std::vector<SourceLine> lines = significant_lines(source);
    const LineStarts starts(source);
    const FrontMatter matter(source, options, "xyChart");
    const bool horizontal =
        !lines.empty() && horizontal_orientation(lines.front(), matter, options);
    std::string title;
    std::string subtitle;
    AxisSpec x_axis;
    AxisSpec y_axis;
    std::optional<SourceLine> x_axis_line;
    std::optional<SourceLine> y_axis_line;
    std::optional<SourceLine> categories_line;
    std::vector<std::string> categories;
    std::vector<Series> series;
    // The series an `error` line may still attach to: the statement right
    // above it, and only while that series has no error line yet.
    bool series_above = false;
    static const std::vector<std::string> known = {
        "title", "subtitle", "x-axis", "y-axis", "bar", "line", "scatter", "error"};

    for (std::size_t index = 1; index < lines.size(); ++index) {
        const SourceLine& source_line = lines[index];
        const std::string& line = source_line.text;
        const std::string keyword = line.substr(0, line.find_first_of(" \t[{\""));
        if (keyword == "error") {
            if (series.empty())
                refuse(starts, source_line, 0, keyword.size(),
                       "error amounts belong to the series directly above them, and there "
                       "is no series yet: move this line below its series");
            if (!series_above)
                refuse(starts, source_line, 0, keyword.size(),
                       "error amounts belong to the series directly above them: move this "
                       "line up to follow its series");
            const Series& owner = series.back();
            if (owner.error)
                refuse(starts, source_line, 0, keyword.size(),
                       "the " + std::string(kind_name(owner.kind)) + " series on line " +
                           std::to_string(owner.line.number) +
                           " already has error amounts on line " +
                           std::to_string(owner.error->line.number) +
                           ": give one error line both lists, [below] [above]");
            series.back().error = error_amounts(starts, source_line, owner);
            continue;
        }
        series_above = keyword == "bar" || keyword == "line" || keyword == "scatter";
        if (keyword == "title") {
            title = unquote(cworks::trim(line.substr(5)));
        } else if (keyword == "subtitle") {
            subtitle = unquote(cworks::trim(line.substr(8)));
        } else if (keyword == "x-axis") {
            x_axis_line = source_line;
            const std::string rest = cworks::trim(line.substr(6));
            const std::size_t bracket = rest.find('[');
            if (bracket != std::string::npos) {
                x_axis.label = unquote(cworks::trim(rest.substr(0, bracket)));
                const BracketList list =
                    required_list(starts, source_line, 6, "an [a, b, ...] category list");
                categories.clear();
                for (const ListItem& item : list.items) categories.push_back(item.text);
                if (categories.size() == 1 && categories.front().empty())
                    refuse(starts, source_line, list.open, list.length(),
                           "x-axis category list is empty");
                categories_line = source_line;
            } else if (!parse_range(rest, x_axis)) {
                diagnose_unrecognized(options, kType, source_line.number, line, known);
            }
        } else if (keyword == "y-axis") {
            y_axis_line = source_line;
            const std::string rest = cworks::trim(line.substr(6));
            (void)parse_range(rest, y_axis);
        } else if (series_above) {
            const SeriesKind kind = keyword == "bar"    ? SeriesKind::Bar
                                    : keyword == "line" ? SeriesKind::Line
                                                        : SeriesKind::Scatter;
            series.push_back(read_series(starts, source_line, kind, keyword.size()));
        } else {
            diagnose_unrecognized(options, kType, source_line.number, keyword, known);
        }
    }
    if (series.empty())
        throw Error(cworks::validation_failed("xychart-beta: no bar, line or scatter data"));

    // A point series stands on a numeric x axis of its own values.
    const Series* first_points = nullptr;
    for (const Series& entry : series)
        if (entry.point_list && first_points == nullptr) first_points = &entry;
    if (first_points != nullptr) {
        if (!categories.empty())
            refuse(starts, first_points->line, first_points->list.open, 1,
                   "points need a numeric x axis, but line " +
                       std::to_string(categories_line->number) +
                       " declares categories: write the x axis as x-axis \"title\" min --> max, "
                       "or leave it out");
        if (horizontal)
            refuse(starts, lines.front(), 0, lines.front().text.size(),
                   "points are drawn on a vertical chart: remove 'horizontal'");
    }

    // A staircase steps along a numeric x axis; a category axis has no
    // positions between its categories to hold a value until.
    for (const Series& entry : series) {
        if (!entry.options.step) continue;
        const NumberSpan& at = entry.options.step_span;
        if (horizontal)
            refuse(starts, entry.line, at.column, at.length,
                   "a staircase is drawn on a vertical chart: remove 'horizontal' or the step");
        if (!entry.point_list && !categories.empty())
            refuse(starts, entry.line, at.column, at.length,
                   "a staircase needs a numeric x axis, but line " +
                       std::to_string(categories_line->number) +
                       " declares categories: draw this as a plain line");
    }

    // Every value list reads against the same x order, so each needs exactly
    // one value per category. Without categories, the first value list fixes
    // how many evenly spaced positions the axis has.
    const Series* first_values = nullptr;
    for (const Series& entry : series)
        if (!entry.point_list && first_values == nullptr) first_values = &entry;
    const std::size_t expected = categories.empty()
                                     ? (first_values ? first_values->values.size() : 0)
                                     : categories.size();
    for (const Series& entry : series) {
        if (entry.point_list || entry.values.size() == expected) continue;
        const std::string axis = categories.empty()
            ? "the first series has " + std::to_string(expected)
            : "the x axis has " + std::to_string(expected) + " categories";
        refuse(starts, entry.line, entry.list.open, entry.list.length(),
               std::string(kind_name(entry.kind)) + " series has " +
                   std::to_string(entry.values.size()) + " values but " + axis);
    }

    std::vector<const Series*> bars;
    for (const Series& entry : series)
        if (entry.kind == SeriesKind::Bar) bars.push_back(&entry);
    if (categories.empty() && !bars.empty()) {
        // Numeric-axis bars stand at the data positions themselves; there is
        // no category band to share or to lay sideways.
        if (horizontal)
            refuse(starts, lines.front(), 0, lines.front().text.size(),
                   "horizontal bars need categories: write the x axis as x-axis [a, b, ...]");
        if (bars.size() > 1)
            refuse(starts, bars[1]->line, 0, bars[1]->line.text.size(),
                   "several bar series need categories to group in: write the x axis as "
                   "x-axis [a, b, ...]");
        if (bars.front()->error)
            refuse(starts, bars.front()->error->line, 0, 5,
                   "error amounts on bars need categories: write the x axis as "
                   "x-axis [a, b, ...]");
    }
    if (!bars.empty() && y_axis.explicit_range &&
        (y_axis.minimum > 0.0 || y_axis.maximum < 0.0)) {
        throw Error(cworks::validation_failed(
            "xychart-beta: a bar chart's y-axis range must include zero"));
    }

    // Logarithmic axes: Mermaid's x axis is the category axis and its y axis
    // the value axis, whichever way the chart faces.
    const bool log_x = log_scale(matter, options, "xAxis");
    const bool log_y = log_scale(matter, options, "yAxis");
    if (log_x) {
        if (!categories.empty())
            refuse(starts, *categories_line, 0, categories_line->text.size(),
                   "config xyChart.xAxis.scale is log, but this x axis holds categories: "
                   "a logarithmic axis needs numbers");
        if (x_axis.explicit_range && !(x_axis.minimum > 0.0))
            refuse(starts, *x_axis_line, 0, x_axis_line->text.size(),
                   "the logarithmic x axis needs a range of positive numbers");
        if (!x_axis.explicit_range && first_values != nullptr)
            refuse(starts, first_values->line, first_values->list.open,
                   first_values->list.length(),
                   "a value list on a logarithmic x axis needs the axis range, since its "
                   "positions start at 0: write x-axis \"title\" min --> max");
        for (const Series& entry : series) require_positive(starts, entry, true, "x");
    }
    if (log_y) {
        if (!bars.empty())
            refuse(starts, bars.front()->line, 0, bars.front()->line.text.size(),
                   "config xyChart.yAxis.scale is log, but bars grow from zero, which a "
                   "logarithmic axis cannot show: draw these values as a line");
        if (y_axis.explicit_range && !(y_axis.minimum > 0.0))
            refuse(starts, *y_axis_line, 0, y_axis_line->text.size(),
                   "the logarithmic y axis needs a range of positive numbers");
        for (const Series& entry : series) require_positive(starts, entry, false, "y");
    }

    const bool show_legend = matter.boolean("showLegend").value_or(false);
    const cplot::LegendPosition legend_at = legend_position(matter, options);
    const double width = matter.dimension("width", 760.0);
    const double height = matter.dimension("height", 460.0);
    cplot::Scene scene = render_chart(
        options, "xychart-beta", width, height,
        [horizontal, log_x, log_y, show_legend, legend_at, title = std::move(title),
         subtitle = std::move(subtitle),
         x_axis = std::move(x_axis), y_axis = std::move(y_axis),
         categories = std::move(categories),
         series = std::move(series)](cplot::Figure& figure) mutable {
            cplot::Axes& panel = figure.axes();
            panel.title(std::move(title));
            panel.subtitle(std::move(subtitle));
            cplot::Axis& category_axis = horizontal ? panel.y_axis() : panel.x_axis();
            cplot::Axis& value_axis = horizontal ? panel.x_axis() : panel.y_axis();
            category_axis.label(x_axis.label);
            value_axis.label(y_axis.label);
            // Read top down, as Mermaid lays a horizontal chart out: the
            // first category stands at the top.
            if (horizontal) category_axis.reverse();
            if (log_x) category_axis.log10();
            if (log_y) value_axis.log10();
            if (x_axis.explicit_range) category_axis.range(x_axis.minimum, x_axis.maximum);
            if (y_axis.explicit_range) value_axis.range(y_axis.minimum, y_axis.maximum);
            panel.legend(show_legend ? legend_at : cplot::LegendPosition::None);

            // Each series carries its source ordinal + 1 as a hit identity, so
            // a bar or a line's point resolves to the statement that drew it.
            for (std::size_t ordinal = 0; ordinal < series.size(); ++ordinal)
                draw_series(figure, panel, series[ordinal], ordinal + 1, horizontal, categories,
                            x_axis, show_legend);
        });
    if (options.regions != nullptr) {
        for (const cplot::HitRegion& hit : cplot::collect_hit_regions(scene)) {
            DrawnRegion region;
            region.key = "#" + std::to_string(hit.id - 1);
            region.bounds = hit.bbox;
            options.regions->push_back(std::move(region));
        }
    }
    return scene;
}

} // namespace cdiagram::detail
