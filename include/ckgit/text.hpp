// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ckgit {

// Strict UTF-8: overlong encodings, surrogates, and code points above
// U+10FFFF are rejected so a value is safe to store and render later.
bool isValidUtf8(std::string_view value);
// Bytes of the character `value` starts with, 0 when it is not valid UTF-8.
std::size_t utf8CharacterLength(std::string_view value);

// The longest beginning of `value` that is at most `maximum_bytes` long and
// ends between two characters, never inside one: the one way to shorten text
// that is stored, indexed or shown. Valid UTF-8 stays valid.
std::string_view utf8Prefix(std::string_view value, std::size_t maximum_bytes);

// True when any byte is an ASCII control character, including DEL.
bool hasControlCharacter(std::string_view value);

// A compact clock rendering of a duration for CI timings: "M:SS" under an hour
// (e.g. "3:20"), "H:MM:SS" from an hour up (e.g. "1:02:03"), and with the days
// in front from a day up (e.g. "5 d 14:36:50"). Shared by the web dashboard and
// the CLI so a run's elapsed or total time reads the same
// everywhere. Callers add any unit suffix ("min") themselves.
std::string formatDuration(std::uint64_t seconds);

// Lowercase hexadecimal, two digits per byte: the encoding every stored record
// and control response uses for free text (refs, details, names, notes), so
// arbitrary bytes travel as a single safe token.
std::string hexEncode(std::string_view bytes);
// Strict inverse of hexEncode: lowercase digits only, an even length, and at
// most `maximum_bytes` decoded bytes. std::nullopt for anything else.
std::optional<std::string> hexDecode(std::string_view hex, std::size_t maximum_bytes);

// The choice a mistyped word most likely meant: the one with the fewest
// inserted, dropped, replaced, or swapped letters, or the only one the word
// abbreviates. Empty when nothing is close, or when two are equally close and
// a suggestion would be a guess.
std::string closestMatch(std::string_view word, const std::vector<std::string>& choices);

// `text` without the byte order mark (U+FEFF as EF BB BF) some editors write
// at the start of a UTF-8 file. The mark says how the file is encoded and is
// no part of its text, so whatever reads a file's first line drops it first.
std::string_view withoutByteOrderMark(std::string_view text);

// The content of a JSON string, without the quotation marks around it.
std::string escapeJson(std::string_view value);

}  // namespace ckgit
