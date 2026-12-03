---
description: "A heatmap example rendered by ckdocs: a table of values coloured by value, with failed and empty cells, a summary column and a colour legend. heatmap-beta is a CWorks extension that standard Mermaid does not render."
---
# Heatmap

[All diagram examples](../mermaid.md#diagram-examples)

A heatmap is a table whose cells are coloured by their value: rows of things
measured against columns of what they were measured on. `columns` comes first
and fixes the order every row is read in. A row names its label, quoted when a
prefix such as a rank stands before it, then one entry per column: a number,
`failed` for a measurement that was attempted and failed (drawn hatched), or
nothing for one that was not made (drawn as an empty outlined cell).
`summary "overall"` adds a column that stands apart after a gap; each row gives
its entry there as a second, one-entry list. Values are written inside the
cells in whichever text colour contrasts better with the fill.

`subtitle "text"` after the title adds a smaller line in the muted text
colour. A `separator` line between two rows starts a new group of rows: an
8-pixel gap with a dashed rule across the labels and the cells, such as
between ranked rows and the unranked ones after them. A separator before the
first row, after the last, or twice in one place is reported with its line
number, as is any text after the keyword.

The heatmap sizes itself: rows are 17 pixels high, every column is as wide as
the widest value, and column names wider than a cell turn 45 degrees. The
colour scale defaults to ColorBrewer's YlGnBu, which is sequential and safe for
the common forms of colour blindness. A legend below the table shows the scale
with ticks and samples of the failed and empty cells. Light and dark pages use
the same colour scale with their own text colours.

The front matter sets the rest under `config: heatmap:`:

| Key | Values | Default |
|---|---|---|
| `valueFormat` | `number`, or `percent` for a fraction written as a percentage (0.42 as 42%) | `number` |
| `decimals` | digits after the decimal point, 0 to 6 | shortest form; 0 for `percent` |
| `palette` | `ylgnbu`, `viridis`, `cividis`, `magma`, `plasma`, `blues`, `reds`, `greys`, `red_blue` | `ylgnbu` |
| `reversePalette` | `true` runs the scale from dark to light | `false` |
| `min`, `max` | the values at the two ends of the colour scale | the smallest and largest value |
| `showValues` | `false` leaves the cells without text | `true` |
| `showLegend` | `false` leaves the legend out | `true` |
| `legendTitle` | text before the legend's colour bar | none |
| `failedLabel`, `emptyLabel` | legend text beside the hatched and the empty sample | `failed`, `not measured` |

ckdocs reports, with the line number, a row before the columns, a row with
more or fewer cells than columns, a cell that is neither a number, `failed` nor
empty, a summary entry without a summary column, an unquoted prefix before a
quoted label, columns declared twice, and a separator that does not stand
between two rows.

> [!NOTE]
> Mermaid has no heatmap. `heatmap-beta` comes from the CWorks renderer that
> ckdocs embeds; Mermaid's own renderers, including the ones forges use to
> preview Markdown, reject it.

**Source**

````markdown
```mermaid
---
config:
  heatmap:
    valueFormat: percent
    min: 0
    max: 1
    legendTitle: "Share of the best result:"
---
heatmap-beta
    title "Share of the best result per task"
    subtitle "Rows in ranking order; the last column is the overall share."
    columns [parse_numbers, sort_records, pack_circles, route_tour]
    summary "overall"
    row "1" "model-a (fast)" [0.99, 0.87, 0.97, failed] [0.77]
    row "2" "model-b" [0.99, , 0.65, 1.0] [0.74]
    separator
    row "model-c (think)" [0.12, 0.05, 0.41, 0.33] [0.21]
```
````

**Diagram**

```mermaid
---
config:
  heatmap:
    valueFormat: percent
    min: 0
    max: 1
    legendTitle: "Share of the best result:"
---
heatmap-beta
    title "Share of the best result per task"
    subtitle "Rows in ranking order; the last column is the overall share."
    columns [parse_numbers, sort_records, pack_circles, route_tour]
    summary "overall"
    row "1" "model-a (fast)" [0.99, 0.87, 0.97, failed] [0.77]
    row "2" "model-b" [0.99, , 0.65, 1.0] [0.74]
    separator
    row "model-c (think)" [0.12, 0.05, 0.41, 0.33] [0.21]
```
