// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
//
// Hostile input as large as it may be takes work in proportion to its size.
// The work is counted, not timed: in this program, every branch of the
// highlighter and of the formula converter calls a counter
// (-fsanitize-coverage=trace-pc). So neither the machine nor what else it does
// changes the result.

#include "ckgit/highlight.hpp"
#include "ckgit/math.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

// Where a scan would not end, this does.
constexpr std::uint64_t kHopeless = 20'000'000'000;
std::uint64_t steps = 0;

}  // namespace

extern "C" void __sanitizer_cov_trace_pc();
extern "C" void __sanitizer_cov_trace_pc() {
  if (++steps < kHopeless) return;
  std::cerr << "work: stopped after " << steps << " steps\n";
  std::abort();
}

// Searching, comparing and copying happen in the C library, which has no
// counter in it. A search of the whole text at every character would look like
// a few steps. So the program brings its own four functions for that, and each
// 16 bytes are a step. AddressSanitizer brings its own, and keeps them.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CKGIT_SANITIZED
#endif
#endif
#if !defined(CKGIT_SANITIZED) && !defined(__SANITIZE_ADDRESS__)

#define CKGIT_STRING(x) #x
#define CKGIT_LABEL(prefix, name) CKGIT_STRING(prefix) name
#define CKGIT_INSTEAD_OF(name) __asm__(CKGIT_LABEL(__USER_LABEL_PREFIX__, name))

extern "C" {
void* countedFind(const void*, int, std::size_t) CKGIT_INSTEAD_OF("memchr");
int countedCompare(const void*, const void*, std::size_t) CKGIT_INSTEAD_OF("memcmp");
void* countedCopy(void*, const void*, std::size_t) CKGIT_INSTEAD_OF("memcpy");
void* countedMove(void*, const void*, std::size_t) CKGIT_INSTEAD_OF("memmove");

void* countedFind(const void* in, int value, std::size_t size) {
  const auto* bytes = static_cast<const unsigned char*>(in);
  std::size_t at = 0;
  while (at < size && bytes[at] != static_cast<unsigned char>(value)) ++at;
  steps += at / 16;
  return at < size ? const_cast<unsigned char*>(bytes + at) : nullptr;
}

int countedCompare(const void* a, const void* b, std::size_t size) {
  const auto* left = static_cast<const unsigned char*>(a);
  const auto* right = static_cast<const unsigned char*>(b);
  std::size_t at = 0;
  while (at < size && left[at] == right[at]) ++at;
  steps += at / 16;
  return at < size ? static_cast<int>(left[at]) - static_cast<int>(right[at]) : 0;
}

void* countedMove(void* to, const void* from, std::size_t size) {
  auto* out = static_cast<unsigned char*>(to);
  const auto* in = static_cast<const unsigned char*>(from);
  steps += size / 16;
  // The __asm__ keeps the compiler from making a call to this very function
  // out of the loop.
  if (reinterpret_cast<std::uintptr_t>(out) <= reinterpret_cast<std::uintptr_t>(in)) {
    for (std::size_t at = 0; at < size; ++at) {
      out[at] = in[at];
      __asm__ volatile("" ::: "memory");
    }
  } else {
    for (std::size_t at = size; at > 0; --at) {
      out[at - 1] = in[at - 1];
      __asm__ volatile("" ::: "memory");
    }
  }
  return to;
}

void* countedCopy(void* to, const void* from, std::size_t size) { return countedMove(to, from, size); }
}

#endif

namespace {

void require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

std::string filled(std::string_view unit, std::size_t bytes) {
  std::string out;
  while (out.size() + unit.size() <= bytes) out += unit;
  return out;
}

template <class Read>
double stepsPerByte(const std::string& input, Read read) {
  steps = 0;
  read(input);
  return static_cast<double>(steps) / static_cast<double>(input.size());
}

// A byte takes no more steps in the largest input than in one of half its size.
// It would take twice as many if each of them looked at the whole input.
template <class Read>
void requireInProportion(const std::string& what, std::string_view unit, std::size_t bytes, Read read) {
  const double half = stepsPerByte(filled(unit, bytes / 2), read);
  const double whole = stepsPerByte(filled(unit, bytes), read);
  const std::string found = what + " of " + std::string(unit) + ": " + std::to_string(half) + " steps per byte, and " +
                            std::to_string(whole) + " for twice the text";
  if (std::getenv("CKGIT_SHOW_WORK") != nullptr) std::cerr << found << '\n';
  require(half > 0.0, "no step was counted");
  require(whole < 1.3 * half + 1.0, found);
}

// Unclosed comment and string openers, interpolations and brackets by the ten
// thousand, for every language.
void testHighlight() {
  for (const std::string_view unit : {"/*", "\"", "${", "'x ", "<a [`*#{(*\\"}) {
    for (const auto& entry : ckgit::highlightLanguages()) {
      requireInProportion(std::string(entry.name), unit, ckgit::kMaximumHighlightBytes, [&](const std::string& input) {
        static_cast<void>(ckgit::highlightHtml(input, entry.language));
      });
    }
  }
}

void testMath() {
  for (const std::string_view unit : {"{", "}", "^", "\\frac", "\\left(", "\\not", "x'", "&", "\\\\", "a_b^c",
                                       "\\sqrt[", "\\text{", "\\begin{matrix}", "\\color{red}"}) {
    for (const bool display : {false, true}) {
      requireInProportion("a formula", unit, ckgit::kMaximumMathSourceBytes, [&](const std::string& input) {
        static_cast<void>(ckgit::renderTexMath(input, display));
      });
    }
  }
}

}  // namespace

int main() {
  try {
    testHighlight();
    testMath();
  } catch (const std::exception& error) {
    std::cerr << "work: " << error.what() << '\n';
    return 1;
  }
  std::cout << "work: ok\n";
  return 0;
}
