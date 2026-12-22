---
description: "XY charts in ckdocs: several series, the horizontal form, and the CWorks extensions that standard Mermaid does not render: error bars, scatter series with point labels, series options, logarithmic axes and a legend."
---
# XY charts in depth

The [XY chart example](diagrams/xy-chart.md) shows the basic form. This page
covers several series and the horizontal form, which are standard Mermaid, and
the extensions of the CWorks renderer that ckdocs embeds: error bars, scatter
series and point lists with labels, series options, logarithmic axes and the
legend.

## Several series

Every `bar` and every `line` statement is a series of its own, drawn in the
order it is written. Bar series stand side by side within each category,
lines are drawn over them, and each series takes the next theme colour. A
series may carry a title before its values (`bar "Plan" [...]`); like
Mermaid, ckdocs draws no legend unless the front matter asks for one (see
[The legend](#the-legend)).

Each series needs exactly one value per category. A list that is shorter or
longer is reported with its line number instead of being drawn against the
wrong categories. Bars on a numeric x axis (`x-axis 0 --> 10`) stand at their
data positions, so only one bar series fits there; give the chart categories
for grouped or horizontal bars.

**Source**

````markdown
```mermaid
xychart-beta
    title "Quarterly revenue"
    x-axis "Quarter" [Q1, Q2, Q3, Q4]
    y-axis "Revenue (k)" 0 --> 100
    bar "Plan" [40, 55, 60, 80]
    bar "Actual" [35, 60, 52, 85]
    line [30, 45, 50, 70]
```
````

**Diagram**

```mermaid
xychart-beta
    title "Quarterly revenue"
    x-axis "Quarter" [Q1, Q2, Q3, Q4]
    y-axis "Revenue (k)" 0 --> 100
    bar "Plan" [40, 55, 60, 80]
    bar "Actual" [35, 60, 52, 85]
    line [30, 45, 50, 70]
```

A `subtitle "text"` line after the title adds a smaller line in the muted
text colour, an extension of the CWorks renderer like the ones further down.

## Horizontal charts

`xychart-beta horizontal` turns the chart on its side: the categories run
down the y axis, the first at the top, and the values along x. `x-axis` still
names the categories and `y-axis` the values, as in Mermaid. The front-matter
form `config: xyChart: chartOrientation: horizontal` is equivalent; the first
line wins when both are given.

**Source**

````markdown
```mermaid
xychart-beta horizontal
    title "Quarterly revenue"
    x-axis "Quarter" [Q1, Q2, Q3, Q4]
    y-axis "Revenue (k)" 0 --> 100
    bar [40, 55, 60, 80]
    bar [35, 60, 52, 85]
    line [30, 45, 50, 70]
```
````

**Diagram**

```mermaid
xychart-beta horizontal
    title "Quarterly revenue"
    x-axis "Quarter" [Q1, Q2, Q3, Q4]
    y-axis "Revenue (k)" 0 --> 100
    bar [40, 55, 60, 80]
    bar [35, 60, 52, 85]
    line [30, 45, 50, 70]
```

## Error bars (an extension of Mermaid)

Repeated measurements are reported as a value and its spread, such as a mean
and its standard deviation. An `error` line directly below a `bar` or `line`
statement gives that series error amounts, drawn as whiskers with caps along
the value axis.

One list gives symmetric amounts. Two lists give the amount below each value,
then the amount above it: `error [0.5] [0.9]` on a value of 2 reaches from 1.5
to 2.9. An amount is a distance from the value, a finite number of zero or
more. An empty entry, as in `error [1.4, , 0.8]`, draws no whisker at that
point. Comments may stand between a series and its error line; no other
statement may. A line's whiskers take its colour, a bar's take the axis colour
so that the half crossing the bar stays visible.

ckdocs reports the error line with its line number when it comes before any
series or after another statement, when a series already has one, when a list
has a different number of entries than the series has values, and when an
amount is negative or not a number. Bars on a numeric x axis take no error
amounts.

> [!NOTE]
> Standard Mermaid has no error-bar statement. `error` comes from the CWorks
> renderer that ckdocs embeds; Mermaid's own renderers, including the ones
> forges use to preview Markdown, reject a diagram that contains it. Removing
> the `error` lines leaves a diagram every Mermaid renderer draws.

**Source**

````markdown
```mermaid
xychart-beta
    title "Runs per configuration (mean, SD)"
    x-axis [a, b, c, d]
    y-axis "Score" 0 --> 6
    bar [3, 2.5, 4, 3.2]
    error [1.4, 0.3, 0.8, ]
    bar [2.4, 3.1, 3.6, 2.2]
    error [0.2, 0.6, 0.4, 0.5] [0.6, 0.9, 0.4, 1.1]
    line [2, 2.2, 3, 2.6]
    error [0.5, 0.5, 0.2, 0.3] [0.9, 0.4, 0.2, 0.3]
```
````

**Diagram**

```mermaid
xychart-beta
    title "Runs per configuration (mean, SD)"
    x-axis [a, b, c, d]
    y-axis "Score" 0 --> 6
    bar [3, 2.5, 4, 3.2]
    error [1.4, 0.3, 0.8, ]
    bar [2.4, 3.1, 3.6, 2.2]
    error [0.2, 0.6, 0.4, 0.5] [0.6, 0.9, 0.4, 1.1]
    line [2, 2.2, 3, 2.6]
    error [0.5, 0.5, 0.2, 0.3] [0.9, 0.4, 0.2, 0.3]
```

## Scatter series and point labels (an extension of Mermaid)

A `scatter` statement draws a series of markers with no line between them.
Its list holds `(x, y)` points, each at its own x on a numeric axis, which
suits one measure against another: the quality of each model against its
speed. A `line` may be written with points too, `line [(1, 8), (4, 6)]`, and
is then drawn through exactly those points. Points need a numeric x axis
(`x-axis "title" 0 --> 120`, or no `x-axis` line at all); a chart with
categories or a horizontal chart refuses them, and bars always take one value
per category.

A point may carry a label as its third entry, `(12, 80, model-a)`, quoted when
it contains a comma or a parenthesis. ckdocs places all labels of a chart
together, each beside its point where there is room, so that none covers a
marker of any series, another label, a line or the plot edge. Where the points
crowd, a label moves farther out and a thin grey connector line leads back to
its point. A label that still finds no room is left out, so a crowded chart
stays legible. Write `!` before a label that must show regardless,
`(4, 77, !"best model")`; it is drawn at the best position found.

`pointLabels` under `config: xyChart:` adjusts the connectors:
`leaderLines: false` keeps every label next to its point, and `maxDistance`
(160 by default) is the farthest a label may move out, in pixels.

## Series options (an extension of Mermaid)

Braces after a series title set how it is drawn:

| Option | Values | Applies to |
|---|---|---|
| `marker` | `circle` (default), `square`, `diamond`, `triangle`, `cross`, `plus`, `none` | lines and scatter series; a scatter series needs a marker |
| `color` | `#rgb`, `#rrggbb` or a CSS colour name | every series |
| `step` | `post`, `pre`, `mid` | lines on a numeric x axis of a vertical chart: a staircase through the points |
| `width` | pixels above 0, at most 20 (default 1.6) | lines and staircases |
| `bold` | `true`, `false` (default) | every series: its point labels and legend entry in bold |

A step line through the points that no other point beats in both measures
draws a Pareto front. ckdocs reports an unknown option, a value that is not
one of its choices (suggesting a near miss), an option given twice, and an
option that does not apply to the series, with the line number.

## Logarithmic axes and the legend (extensions of Mermaid)

Front matter sets an axis to a logarithmic scale: `xAxis: scale: log` or
`yAxis: scale: log` under `config: xyChart:`, `linear` being the default. The
axis is labelled at the powers of ten. It holds positive numbers only: a
point, value or range of zero or less is reported with its line number. A
category axis cannot be logarithmic, and bars cannot stand on a logarithmic
value axis because they grow from zero.

### Dotted and dashed gridlines

`yAxis: gridStyle: dotted` draws the gridlines at the ticks of the y axis
dotted, `dashed` dashed; `solid` is the default. `xAxis: gridStyle:` does the
same for the x axis. As with `scale`, `yAxis` is the value axis whichever way
the chart faces.

### The legend

`showLegend: true` draws a legend of the series that carry a title; untitled
series stay out of it. It stands inside the plot, in the corner the data
leaves free, unless `legendPosition` places it `top`, `bottom`, `left` or
`right` of the plot.

> [!NOTE]
> Standard Mermaid draws `xychart-beta` bars and lines from value lists only.
> `subtitle`, `scatter`, point lists, labels, series options, `scale`, `gridStyle`,
> `pointLabels` and the legend keys
> come from the CWorks renderer that ckdocs embeds; Mermaid's own renderers,
> including the ones forges use to preview Markdown, reject a diagram that
> uses them.

**Source**

````markdown
```mermaid
---
config:
  xyChart:
    xAxis:
      scale: log
    yAxis:
      gridStyle: dotted
    showLegend: true
    legendPosition: bottom
---
xychart-beta
    title "Quality against speed"
    x-axis "Tokens per second" 3 --> 300
    y-axis "Share of the best result (%)" 0 --> 100
    scatter "Other models" {color: "#9aa0b8"} [(8, 31, alpha), (15, 41, beta), (22, 54, gamma), (40, 33, delta), (55, 20, epsilon), (90, 12, zeta), (11, 48, eta), (30, 38, theta)]
    line {step: post, marker: none} [(4, 77), (9, 74), (25, 65), (150, 30), (250, 13)]
    scatter "Pareto front" {marker: diamond} [(4, 77, !"model a"), (9, 74, !"model b"), (25, 65, !"model c"), (150, 30, !"model d"), (250, 13, !"model e")]
```
````

**Diagram**

```mermaid
---
config:
  xyChart:
    xAxis:
      scale: log
    yAxis:
      gridStyle: dotted
    showLegend: true
    legendPosition: bottom
---
xychart-beta
    title "Quality against speed"
    x-axis "Tokens per second" 3 --> 300
    y-axis "Share of the best result (%)" 0 --> 100
    scatter "Other models" {color: "#9aa0b8"} [(8, 31, alpha), (15, 41, beta), (22, 54, gamma), (40, 33, delta), (55, 20, epsilon), (90, 12, zeta), (11, 48, eta), (30, 38, theta)]
    line {step: post, marker: none} [(4, 77), (9, 74), (25, 65), (150, 30), (250, 13)]
    scatter "Pareto front" {marker: diamond} [(4, 77, !"model a"), (9, 74, !"model b"), (25, 65, !"model c"), (150, 30, !"model d"), (250, 13, !"model e")]
```
