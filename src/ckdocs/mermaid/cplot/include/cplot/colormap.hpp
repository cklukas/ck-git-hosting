// ckplot — professional charts for modern C++
// SPDX-FileCopyrightText: 2026 Dr. Christian Klukas
// SPDX-License-Identifier: MIT
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "color.hpp"

namespace cplot {

enum class Colormap {
    Viridis,
    Cividis,
    Magma,
    Plasma,
    Blues,
    Reds,
    Greys,
    /// ColorBrewer's YlGnBu: light yellow through green to dark blue.
    /// Sequential, colour-blind safe and legible in grey-scale print.
    YlGnBu,
    RedBlue,
};

/// Every colormap, in declaration order — the list a consumer offers, names
/// with colormap_name() and suggests from, so it never keeps a copy of the
/// enumeration that could fall behind it.
const std::vector<Colormap>& colormaps();

Colormap colormap_from_name(const std::string& name);
std::string colormap_name(Colormap map);
Color sample_colormap(Colormap map, double t);

struct ColorScale {
    Colormap colormap = Colormap::Viridis;
    std::optional<double> minimum;
    std::optional<double> maximum;
    std::optional<double> midpoint;
    Color missing = Color::rgb(0xE6E6E6);
    bool reverse = false;

    Color color(double value, double data_min, double data_max) const;
};

} // namespace cplot
