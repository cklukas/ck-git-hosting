// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace ckgit {

// The code point that starts at text[index] (which must exist); `index` moves
// past it. A malformed byte reads as U+FFFD and is passed one at a time.
char32_t nextCodePoint(std::string_view text, std::size_t& index);

// The code point that ends right before text[index]; `index` must not be 0.
char32_t previousCodePoint(std::string_view text, std::size_t index);

void appendUtf8(std::string& output, char32_t character);

// CommonMark's character classes: a space separator (Zs), tab, line feed,
// form feed or carriage return; and the general categories P (punctuation)
// and S (symbols), ASCII punctuation included.
bool isUnicodeWhitespace(char32_t character);
bool isUnicodePunctuation(char32_t character);

// Full Unicode case folding, for comparing without regard to case: two texts
// are the same when their foldings are ("STRASSE" and "Straße").
std::string foldCase(std::string_view text);

}  // namespace ckgit
