// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/text.hpp"

#include <algorithm>
#include <cstdio>

namespace ckgit {

std::string formatDuration(std::uint64_t seconds) {
  const auto days = static_cast<unsigned long long>(seconds / 86400);
  const auto hours = static_cast<unsigned long long>(seconds % 86400 / 3600);
  const auto minutes = static_cast<unsigned long long>(seconds % 3600 / 60);
  const auto secs = static_cast<unsigned long long>(seconds % 60);
  char buffer[48];
  if (days > 0) {
    std::snprintf(buffer, sizeof(buffer), "%llu d %llu:%02llu:%02llu", days, hours, minutes, secs);
  } else if (hours > 0) {
    std::snprintf(buffer, sizeof(buffer), "%llu:%02llu:%02llu", hours, minutes, secs);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%llu:%02llu", minutes, secs);
  }
  return buffer;
}

std::size_t utf8CharacterLength(std::string_view value) {
  if (value.empty()) return 0;
  const unsigned char first = static_cast<unsigned char>(value.front());
  if (first <= 0x7f) return 1;
  std::size_t width = 0;
  unsigned int code_point = 0;
  if (first >= 0xc2 && first <= 0xdf) {
    width = 2;
    code_point = first & 0x1f;
  } else if (first >= 0xe0 && first <= 0xef) {
    width = 3;
    code_point = first & 0x0f;
  } else if (first >= 0xf0 && first <= 0xf4) {
    width = 4;
    code_point = first & 0x07;
  } else {
    return 0;
  }
  if (width > value.size()) return 0;
  for (std::size_t continuation = 1; continuation < width; ++continuation) {
    const unsigned char byte = static_cast<unsigned char>(value[continuation]);
    if ((byte & 0xc0) != 0x80) return 0;
    code_point = (code_point << 6) | (byte & 0x3f);
  }
  if ((width == 3 && code_point < 0x800) || (width == 4 && code_point < 0x10000) ||
      (code_point >= 0xd800 && code_point <= 0xdfff) || code_point > 0x10ffff) {
    return 0;
  }
  return width;
}

bool isValidUtf8(std::string_view value) {
  while (!value.empty()) {
    const std::size_t width = utf8CharacterLength(value);
    if (width == 0) return false;
    value.remove_prefix(width);
  }
  return true;
}

std::string_view utf8Prefix(std::string_view value, std::size_t maximum_bytes) {
  if (value.size() <= maximum_bytes) return value;
  // The byte after the cut tells: a continuation byte belongs to a character
  // that began before it, which then has to go as a whole.
  std::size_t end = maximum_bytes;
  while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80) --end;
  return value.substr(0, end);
}

std::string hexEncode(std::string_view bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(bytes.size() * 2);
  for (const unsigned char byte : bytes) {
    encoded.push_back(kDigits[byte >> 4]);
    encoded.push_back(kDigits[byte & 0x0f]);
  }
  return encoded;
}

std::optional<std::string> hexDecode(std::string_view hex, std::size_t maximum_bytes) {
  if (hex.size() % 2 != 0 || hex.size() / 2 > maximum_bytes) return std::nullopt;
  const auto nibble = [](unsigned char character) {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    return -1;
  };
  std::string decoded;
  decoded.reserve(hex.size() / 2);
  for (std::size_t index = 0; index < hex.size(); index += 2) {
    const int high = nibble(static_cast<unsigned char>(hex[index]));
    const int low = nibble(static_cast<unsigned char>(hex[index + 1]));
    if (high < 0 || low < 0) return std::nullopt;
    decoded.push_back(static_cast<char>((high << 4) | low));
  }
  return decoded;
}

std::string_view withoutByteOrderMark(std::string_view text) {
  if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
  return text;
}

bool hasControlCharacter(std::string_view value) {
  return std::any_of(value.begin(), value.end(), [](unsigned char character) {
    return character < 0x20 || character == 0x7f;
  });
}

std::string closestMatch(std::string_view word, const std::vector<std::string>& choices) {
  constexpr std::size_t kMaximumLength = 40;
  if (word.size() < 2 || word.size() > kMaximumLength) return {};
  const std::size_t tolerated = word.size() <= 3 ? 1 : word.size() <= 7 ? 2 : 3;
  std::string best;
  std::size_t best_distance = tolerated + 1;
  bool tied = false;
  std::string abbreviated;
  std::size_t abbreviations = 0;
  for (const auto& choice : choices) {
    if (choice.empty() || choice.size() > kMaximumLength) continue;
    if (choice.size() > word.size() && choice.compare(0, word.size(), word) == 0) {
      abbreviated = choice;
      ++abbreviations;
    }
    // Three rows of the usual edit-distance table; the oldest one is needed
    // for two swapped neighbours.
    std::vector<std::size_t> before(choice.size() + 1), previous(choice.size() + 1), current(choice.size() + 1);
    for (std::size_t column = 0; column <= choice.size(); ++column) previous[column] = column;
    for (std::size_t row = 1; row <= word.size(); ++row) {
      current[0] = row;
      for (std::size_t column = 1; column <= choice.size(); ++column) {
        const std::size_t replaced = previous[column - 1] + (word[row - 1] == choice[column - 1] ? 0 : 1);
        current[column] = std::min({replaced, previous[column] + 1, current[column - 1] + 1});
        if (row > 1 && column > 1 && word[row - 1] == choice[column - 2] && word[row - 2] == choice[column - 1]) {
          current[column] = std::min(current[column], before[column - 2] + 1);
        }
      }
      std::swap(before, previous);
      std::swap(previous, current);
    }
    const std::size_t distance = previous[choice.size()];
    if (distance < best_distance) {
      best = choice;
      best_distance = distance;
      tied = false;
    } else if (distance == best_distance && choice != best) {
      tied = true;
    }
  }
  if (best_distance <= 1 && !tied) return best;
  if (abbreviations == 1) return abbreviated;
  return best_distance <= tolerated && !tied ? best : std::string{};
}

std::string escapeJson(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 8);
  for (const unsigned char c : input) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

}  // namespace ckgit
