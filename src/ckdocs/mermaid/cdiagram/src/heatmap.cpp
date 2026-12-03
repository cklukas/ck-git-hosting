// ckdiagram — table heatmap syntax adapter (`heatmap-beta`)
// SPDX-FileCopyrightText: 2026 Dr. Christian Klukas
// SPDX-License-Identifier: MIT
//
// A heatmap is a table of numbers whose cells are coloured by value: rows of
// things measured against columns of what they were measured on. Mermaid has
// no such diagram; this is this suite's extension, named like Mermaid's other
// chart types that entered as `-beta` (`xychart-beta`, `sankey-beta`,
// `radar-beta`, `treemap-beta`), and Mermaid's own renderers reject it.
//
//     heatmap-beta
//         title "Share of the best gain"
//         subtitle "Rows in ranking order"
//         columns [bin_packing, max_cut, "tsp heuristic"]
//         summary "overall"
//         row "1" "model-a" [0.99, 0.87, failed] [0.77]
//         row "2" "model-b" [0.99, , 0.65] [0.74]
//         separator
//         row "" "model-c" [0.10, 0.20, 0.30] [0.20]
//
// A row names its label (quoted when it stands after a quoted prefix such as
// a rank), then one entry per column: a number, `failed` for a hatched cell,
// or nothing for a cell that was not measured. A second list holds the row's
// entry in the summary column, which stands apart after a gap. A `separator`
// line between two rows starts a new group of rows: a gap with a dashed rule.
// A `subtitle` stands under the title in smaller, muted text. Parsing and
// diagnostics live here; cplot's TableHeatmapChart owns layout and drawing.

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <cplot/colormap.hpp>
#include <cplot/structured_charts.hpp>
#include <cworks/app_error.hpp>
#include <cworks/text.hpp>

#include "builders.hpp"
#include "cdiagram/error.hpp"
#include "chart_adapter.hpp"
#include "diagnostics.hpp"
#include "frontmatter.hpp"
#include "source.hpp"
#include "style.hpp"

namespace cdiagram::detail {
namespace {

constexpr std::string_view kType = "heatmap-beta";

/// Byte offset of each line's first character, so a refusal can put its
/// caret on the text that caused it.
class LineStarts {
public:
    explicit LineStarts(std::string_view source) {
        starts_.push_back(0);
        for (std::size_t i = 0; i < source.size(); ++i)
            if (source[i] == '\n') starts_.push_back(i + 1);
    }

    std::size_t offset(const SourceLine& line, std::size_t column) const {
        const std::size_t start = line.number - 1 < starts_.size() ? starts_[line.number - 1] : 0;
        return start + line.indent + column;
    }

private:
    std::vector<std::size_t> starts_;
};

[[noreturn]] void refuse(const LineStarts& starts, const SourceLine& line, std::size_t column,
                         std::size_t length, const std::string& what) {
    cworks::AppError error = cworks::validation_failed(at_line(kType, line.number, what));
    error.source_span =
        cworks::SourceSpan{starts.offset(line, column), std::max<std::size_t>(length, 1)};
    throw Error(std::move(error));
}

std::size_t skip_blanks(const std::string& text, std::size_t at) {
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at;
    return at;
}

/// One entry of a bracketed list, trimmed, with where it was written.
struct Entry {
    std::string text;       ///< trimmed; still quoted when it was
    std::size_t column = 0; ///< offset of the trimmed entry in the line
    std::size_t length = 0;
};

/// A bracketed list opening at `open` (a '['); commas inside double quotes
/// belong to their entry. Refused when it is never closed.
std::vector<Entry> read_list(const LineStarts& starts, const SourceLine& line, std::size_t open,
                             std::size_t& close) {
    const std::string& text = line.text;
    std::vector<Entry> entries;
    bool quoted = false;
    std::size_t entry = open + 1;
    const auto finish = [&](std::size_t end) {
        std::size_t first = entry;
        std::size_t last = end;
        while (first < last && (text[first] == ' ' || text[first] == '\t')) ++first;
        while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t')) --last;
        entries.push_back({text.substr(first, last - first), first, last - first});
    };
    for (std::size_t i = open + 1; i < text.size(); ++i) {
        if (text[i] == '"') quoted = !quoted;
        if (quoted) continue;
        if (text[i] == ',') {
            finish(i);
            entry = i + 1;
        } else if (text[i] == ']') {
            finish(i);
            close = i;
            return entries;
        }
    }
    refuse(starts, line, open, text.size() - open, "the list is never closed with ']'");
}

/// One cell entry: a number, `failed`, or nothing (not measured).
cplot::TableHeatmapCell cell_entry(const LineStarts& starts, const SourceLine& line,
                                   const Entry& entry) {
    if (entry.text.empty()) return cplot::TableHeatmapCell::empty();
    if (entry.text == "failed") return cplot::TableHeatmapCell::failed();
    double value = 0.0;
    if (!parse_number(entry.text, value) || !std::isfinite(value)) {
        std::string message = "'" + entry.text +
                              "' is not a cell: write a number, 'failed', or nothing for a "
                              "cell that was not measured";
        if (cworks::closest_match(entry.text, {"failed"}) == "failed")
            message += " (did you mean 'failed'?)";
        refuse(starts, line, entry.column, entry.length, message);
    }
    return cplot::TableHeatmapCell::measured(value);
}

/// A label or prefix at `at`: quoted text, or the words up to `stop`.
/// Advances `at` past it.
std::string label_token(const LineStarts& starts, const SourceLine& line, std::size_t& at,
                        std::size_t stop) {
    const std::string& text = line.text;
    if (text[at] == '"') {
        const std::size_t close = text.find('"', at + 1);
        if (close == std::string::npos || close > stop)
            refuse(starts, line, at, stop - at, "the quote is never closed");
        std::string token = text.substr(at + 1, close - at - 1);
        at = skip_blanks(text, close + 1);
        return token;
    }
    std::string token = cworks::trim(text.substr(at, stop - at));
    at = stop;
    return token;
}

/// `row ["prefix"] label [cells] [summary]`.
cplot::TableHeatmapRow read_row(const LineStarts& starts, const SourceLine& line,
                                std::size_t column_count, const std::optional<SourceLine>& columns,
                                bool has_summary) {
    const std::string& text = line.text;
    cplot::TableHeatmapRow row;
    // The cell list opens at the first '[' outside quotes.
    std::size_t open = std::string::npos;
    bool quoted = false;
    for (std::size_t i = 3; i < text.size(); ++i) {
        if (text[i] == '"') quoted = !quoted;
        if (!quoted && text[i] == '[') {
            open = i;
            break;
        }
    }
    if (open == std::string::npos)
        refuse(starts, line, 0, text.size(), "a row needs its cells: row \"label\" [1, 2, ...]");
    std::size_t at = skip_blanks(text, 3);
    if (at >= open) refuse(starts, line, 0, 3, "the row has no label: row \"label\" [...]");
    const std::size_t first_at = at;
    std::string first = label_token(starts, line, at, open);
    if (text[first_at] != '"') {
        const std::size_t quote = text.find('"', first_at);
        if (quote < open)
            refuse(starts, line, quote, open - quote,
                   "a row with a prefix quotes both: row \"prefix\" \"label\" [...]");
    }
    if (at < open) {
        // A second token: the first was the prefix, this is the label.
        if (text[skip_blanks(text, 3)] != '"' || text[at] != '"')
            refuse(starts, line, at, open - at,
                   "a row with a prefix quotes both: row \"prefix\" \"label\" [...]");
        row.prefix = std::move(first);
        row.label = label_token(starts, line, at, open);
        if (at < open)
            refuse(starts, line, at, open - at,
                   "a row has at most a prefix and a label before its cells");
    } else {
        row.label = std::move(first);
    }
    if (row.label.empty()) refuse(starts, line, 0, open, "the row's label is empty");

    if (!columns)
        refuse(starts, line, 0, 3,
               "the rows come after the columns: declare columns [a, b, ...] first");
    std::size_t close = open;
    const std::vector<Entry> cells = read_list(starts, line, open, close);
    if (cells.size() != column_count)
        refuse(starts, line, open, close - open + 1,
               "the row has " + std::to_string(cells.size()) + " cells but line " +
                   std::to_string(columns->number) + " declares " +
                   std::to_string(column_count) + " columns");
    for (const Entry& entry : cells) row.cells.push_back(cell_entry(starts, line, entry));

    std::size_t after = skip_blanks(text, close + 1);
    if (after < text.size() && text[after] == '[') {
        if (!has_summary)
            refuse(starts, line, after, text.size() - after,
                   "a summary entry needs a summary column: declare summary \"title\" first");
        std::size_t summary_close = after;
        const std::vector<Entry> summary = read_list(starts, line, after, summary_close);
        if (summary.size() != 1)
            refuse(starts, line, after, summary_close - after + 1,
                   "the summary list holds one entry, this one has " +
                       std::to_string(summary.size()));
        row.summary = cell_entry(starts, line, summary.front());
        after = skip_blanks(text, summary_close + 1);
    }
    if (after < text.size())
        refuse(starts, line, after, text.size() - after,
               "unexpected text after the cells: a row ends with its cells and, optionally, "
               "its [summary] entry");
    return row;
}

/// Apply the front-matter configuration (config.heatmap) to the chart.
void configure(cplot::TableHeatmapChart& chart, const FrontMatter& matter,
               const RenderOptions& options) {
    if (const std::optional<std::string> style = matter.text("valueFormat")) {
        if (*style == "percent")
            chart.value_format.style = cplot::TableHeatmapValueStyle::Percent;
        else if (*style != "number")
            diagnose_unsupported(options, kType, 1, "valueFormat",
                                 "expects number or percent, got '" + *style + "'");
    }
    if (const std::optional<double> decimals = matter.number("decimals")) {
        if (*decimals >= 0.0 && *decimals <= 6.0 && *decimals == std::floor(*decimals))
            chart.value_format.decimals = static_cast<int>(*decimals);
        else
            diagnose_unsupported(options, kType, 1, "decimals",
                                 "expects a whole number from 0 to 6");
    }
    if (const std::optional<std::string> palette = matter.text("palette")) {
        std::vector<std::string> names;
        for (const cplot::Colormap map : cplot::colormaps())
            names.push_back(cplot::colormap_name(map));
        if (std::find(names.begin(), names.end(), *palette) != names.end()) {
            chart.color_scale.colormap = cplot::colormap_from_name(*palette);
        } else {
            std::string note = "expects one of " + cworks::joined(names) + ", got '" +
                               *palette + "'";
            const std::string suggestion = cworks::closest_match(*palette, names);
            if (!suggestion.empty()) note += " (did you mean '" + suggestion + "'?)";
            diagnose_unsupported(options, kType, 1, "palette", note);
        }
    }
    if (const std::optional<bool> reverse = matter.boolean("reversePalette"))
        chart.color_scale.reverse = *reverse;
    const std::optional<double> minimum = matter.number("min");
    const std::optional<double> maximum = matter.number("max");
    if (minimum && maximum && !(*minimum < *maximum)) {
        diagnose_unsupported(options, kType, 1, "min",
                             "must be less than max; both were ignored");
    } else {
        chart.color_scale.minimum = minimum;
        chart.color_scale.maximum = maximum;
    }
    chart.show_values = matter.boolean("showValues").value_or(true);
    chart.legend = matter.boolean("showLegend").value_or(true);
    if (const std::optional<std::string> title = matter.text("legendTitle"))
        chart.legend_title = *title;
    if (const std::optional<std::string> label = matter.text("failedLabel"))
        chart.failed_label = *label;
    if (const std::optional<std::string> label = matter.text("emptyLabel"))
        chart.empty_label = *label;
}

} // namespace

cplot::Scene build_heatmap(std::string_view source, const RenderOptions& options) {
    const std::vector<SourceLine> lines = significant_lines(source);
    const LineStarts starts(source);
    const FrontMatter matter(source, options, "heatmap");
    static const std::vector<std::string> known = {"title",   "subtitle", "columns",
                                                   "summary", "row",      "separator"};

    cplot::TableHeatmapChart chart;
    chart.title = matter.title();
    std::optional<SourceLine> columns_line;
    std::optional<SourceLine> summary_line;
    // A separator waiting for the row it stands above.
    std::optional<SourceLine> separator_line;
    for (std::size_t index = 1; index < lines.size(); ++index) {
        const SourceLine& line = lines[index];
        const std::string& text = line.text;
        const std::string keyword = text.substr(0, text.find_first_of(" \t[\""));
        if (keyword == "title") {
            chart.title = unquote(cworks::trim(text.substr(5)));
        } else if (keyword == "subtitle") {
            chart.subtitle = unquote(cworks::trim(text.substr(8)));
        } else if (keyword == "separator") {
            if (skip_blanks(text, keyword.size()) < text.size())
                refuse(starts, line, keyword.size(), text.size() - keyword.size(),
                       "a separator takes nothing after it: write separator on its own line");
            if (chart.rows.empty())
                refuse(starts, line, 0, keyword.size(),
                       "a separator stands between two rows, and there is no row above it yet");
            if (separator_line)
                refuse(starts, line, 0, keyword.size(),
                       "line " + std::to_string(separator_line->number) +
                           " already separates these rows");
            separator_line = line;
        } else if (keyword == "columns") {
            if (columns_line)
                refuse(starts, line, 0, keyword.size(),
                       "the columns were declared on line " +
                           std::to_string(columns_line->number) + " already");
            if (!chart.rows.empty())
                refuse(starts, line, 0, keyword.size(), "declare the columns before the rows");
            const std::size_t open = text.find('[');
            if (open == std::string::npos)
                refuse(starts, line, 0, text.size(), "expected columns [a, b, ...]");
            if (skip_blanks(text, keyword.size()) != open)
                refuse(starts, line, keyword.size(), open - keyword.size(),
                       "expected the column list right after 'columns'");
            std::size_t close = open;
            for (const Entry& entry : read_list(starts, line, open, close)) {
                if (entry.text.empty())
                    refuse(starts, line, entry.column, entry.length,
                           "a column needs a name");
                chart.columns.push_back(unquote(entry.text));
            }
            if (skip_blanks(text, close + 1) < text.size())
                refuse(starts, line, close + 1, text.size() - close - 1,
                       "unexpected text after the column list");
            columns_line = line;
        } else if (keyword == "summary") {
            if (summary_line)
                refuse(starts, line, 0, keyword.size(),
                       "the summary column was declared on line " +
                           std::to_string(summary_line->number) + " already");
            if (!chart.rows.empty())
                refuse(starts, line, 0, keyword.size(),
                       "declare the summary column before the rows");
            chart.summary_column = unquote(cworks::trim(text.substr(keyword.size())));
            if (chart.summary_column.empty())
                refuse(starts, line, 0, keyword.size(),
                       "the summary column needs a title: summary \"overall\"");
            summary_line = line;
        } else if (keyword == "row") {
            chart.rows.push_back(read_row(starts, line, chart.columns.size(), columns_line,
                                          summary_line.has_value()));
            chart.rows.back().hit_id = chart.rows.size();
            chart.rows.back().separated = separator_line.has_value();
            separator_line.reset();
        } else {
            diagnose_unrecognized(options, kType, line.number, keyword, known);
        }
    }
    if (separator_line)
        refuse(starts, *separator_line, 0, 9,
               "a separator stands between two rows, and no row follows it");
    if (!columns_line)
        throw Error(cworks::validation_failed("heatmap-beta: no columns [a, b, ...] statement"));
    if (chart.rows.empty())
        throw Error(cworks::validation_failed("heatmap-beta: no row statements"));
    configure(chart, matter, options);

    // The table sizes itself; the canvas is exactly what it asks for.
    // As in render_chart: rethrow after the handler, never from inside it.
    cplot::TableHeatmapSize size;
    std::optional<cworks::AppError> failure;
    try {
        size = cplot::table_heatmap_size(chart, chart_theme_for(options));
    } catch (const cplot::Error& error) {
        failure = error.structured() != nullptr ? *error.structured() : cworks::validation_failed({});
        failure->summary = std::string(kType) + ": " + error.what();
    }
    if (failure) throw Error(std::move(*failure));
    cplot::Scene scene = render_chart(options, kType, size.width, size.height,
                                      [chart = std::move(chart)](cplot::Figure& figure) mutable {
                                          figure.table_heatmap(std::move(chart));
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
