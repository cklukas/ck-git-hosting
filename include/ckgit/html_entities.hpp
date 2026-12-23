// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace ckgit {

// The characters the HTML entity `name` stands for ("nbsp", "copy", "ouml"),
// as UTF-8, or nullopt. The name comes without `&` and `;` and is matched
// exactly: HTML distinguishes `&Auml;` from `&auml;`.
std::optional<std::string_view> htmlEntity(std::string_view name);

// A character reference as Markdown and HTML write it, `&name;`, `&#1234;`
// or `&#x4d2;`: what it stands for and how many bytes it takes. A number
// that names no character stands for U+FFFD, as HTML has it.
struct CharacterReference {
  std::string characters;
  std::size_t length = 0;
};

// The reference at the very start of `text`, or nullopt: the closing
// semicolon is required, an unknown name is no reference.
std::optional<CharacterReference> characterReference(std::string_view text);

// `text` with every reference replaced by its characters.
std::string decodeCharacterReferences(std::string_view text);

}  // namespace ckgit
