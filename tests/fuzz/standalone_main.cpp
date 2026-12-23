// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// A main() for the fuzz targets that needs no libFuzzer: Apple's clang and GCC
// have none, and the normal test run should not depend on one.  It understands
// the libFuzzer options the Makefile uses, so both are started the same way:
//
//   -runs=N             variations to try after the given inputs (default 0)
//   -max_total_time=S   variations for S seconds instead
//   -timeout=S          an input that takes longer is a failure (default 20)
//   -max_len=N          bound of a variation (default 4096)
//   -seed=N             another sequence of variations (default 1)
//   -artifact_prefix=P  where a failing input is written: P + "crash"
//
// Everything else names an input file or a directory of them.  Each input is
// run as it is.  The variations are chosen without knowing what an input
// reaches, so this finds less than libFuzzer; the same seed always gives the
// same ones.

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

// A sanitizer handles memory faults itself, and its reports end the program
// without a signal that could be handled here.
#if defined(__SANITIZE_ADDRESS__)
#define CKGIT_FUZZ_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CKGIT_FUZZ_SANITIZED 1
#endif
#endif
#ifdef CKGIT_FUZZ_SANITIZED
extern "C" void __sanitizer_set_death_callback(void (*callback)());
#endif

namespace {

// Read by the failure handler, which may only use what is already in memory.
std::string current_input;
std::string current_name;
std::string artifact_path = "crash";

void write_all(int file, const char* data, std::size_t size) {
  while (size != 0) {
    const ssize_t written = ::write(file, data, size);
    if (written <= 0) return;
    data += written;
    size -= static_cast<std::size_t>(written);
  }
}

void report_failure() {
  const auto say = [](std::string_view text) { write_all(STDERR_FILENO, text.data(), text.size()); };
  say("fuzz target failed on ");
  say(current_name);
  const int file = ::open(artifact_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (file >= 0) {
    write_all(file, current_input.data(), current_input.size());
    ::close(file);
    say("; the input is in ");
    say(artifact_path);
  }
  say("\n");
}

extern "C" void handle_signal(int signal) {
  if (signal == SIGALRM) write_all(STDERR_FILENO, "the input takes too long: ", 26);
  report_failure();
  std::signal(signal, SIG_DFL);
  std::raise(signal);
}

void run(const std::string& input, unsigned timeout) {
  current_input = input;
  ::alarm(timeout);
  LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(input.data()), input.size());
  ::alarm(0);
}

// xorshift64*: small, and the same everywhere.
class Random {
 public:
  explicit Random(std::uint64_t seed) : state_(seed == 0 ? 1 : seed) {}
  std::size_t below(std::size_t bound) {
    state_ ^= state_ >> 12;
    state_ ^= state_ << 25;
    state_ ^= state_ >> 27;
    return static_cast<std::size_t>((state_ * 0x2545f4914f6cdd1dULL) >> 32) % bound;
  }

 private:
  std::uint64_t state_;
};

std::string vary(std::string text, const std::vector<std::string>& inputs, Random& random, std::size_t maximum) {
  static constexpr std::string_view kSpecial("\0\t\n\r !\"#$%&'()*+,-./0:;<=>?@A[\\]^_`a{|}~\x7f\x80\xbf\xc2\xe2\xf0\xff", 45);
  const std::size_t changes = 1 + random.below(6);
  for (std::size_t change = 0; change < changes; ++change) {
    const std::size_t at = random.below(text.size() + 1);
    const std::size_t length = text.empty() ? 0 : std::min(1 + random.below(random.below(4) == 0 ? 64 : 8), text.size() - std::min(at, text.size()));
    switch (random.below(7)) {
      case 0:
        if (at < text.size()) text[at] = static_cast<char>(random.below(256));
        break;
      case 1:
        if (at < text.size()) text[at] = kSpecial[random.below(kSpecial.size())];
        break;
      case 2: text.insert(at, 1, kSpecial[random.below(kSpecial.size())]); break;
      case 3: text.erase(at, length); break;
      case 4: {
        const std::string piece = text.substr(at, length);
        const std::size_t times = 1 + random.below(random.below(8) == 0 ? 200 : 4);
        std::string repeated;
        for (std::size_t i = 0; i < times; ++i) repeated += piece;
        text.insert(at, repeated);
        break;
      }
      case 5: {
        const std::string& other = inputs[random.below(inputs.size())];
        if (other.empty()) break;
        const std::size_t from = random.below(other.size());
        text.insert(at, other, from, 1 + random.below(other.size() - from));
        break;
      }
      default: text.resize(at); break;
    }
    if (text.size() > maximum) text.resize(maximum);
  }
  return text;
}

std::uint64_t number(std::string_view text, std::string_view option) {
  std::uint64_t value = 0;
  if (text.empty() || text.size() > 12) throw std::invalid_argument(std::string(option) + " needs a number");
  for (const char digit : text) {
    if (digit < '0' || digit > '9') throw std::invalid_argument(std::string(option) + " needs a number");
    value = value * 10 + static_cast<std::uint64_t>(digit - '0');
  }
  return value;
}

int run_all(int argc, char** argv) {
  namespace fs = std::filesystem;
  std::uint64_t runs = 0, seconds = 0, timeout = 20, maximum = 4096, seed = 1;
  std::vector<fs::path> files;
  for (int i = 1; i < argc; ++i) {
    const std::string_view argument = argv[i];
    if (argument.starts_with("-")) {
      const auto equals = argument.find('=');
      const auto option = argument.substr(0, equals);
      const auto value = equals == std::string_view::npos ? std::string_view() : argument.substr(equals + 1);
      if (option == "-runs") runs = number(value, option);
      else if (option == "-max_total_time") seconds = number(value, option);
      else if (option == "-timeout") timeout = number(value, option);
      else if (option == "-max_len") maximum = number(value, option);
      else if (option == "-seed") seed = number(value, option);
      else if (option == "-artifact_prefix") artifact_path = std::string(value) + "crash";
      else throw std::invalid_argument("unknown option " + std::string(argument));
      continue;
    }
    const fs::path path = argument;
    if (fs::is_directory(path)) {
      for (const auto& entry : fs::directory_iterator(path)) if (entry.is_regular_file()) files.push_back(entry.path());
    } else if (fs::is_regular_file(path)) {
      files.push_back(path);
    } else {
      throw std::invalid_argument("no such input: " + path.string());
    }
  }
  // A corpus that went missing must not look like one that passed.
  if (files.empty()) throw std::invalid_argument("no inputs were given");
  std::sort(files.begin(), files.end());

#ifdef CKGIT_FUZZ_SANITIZED
  __sanitizer_set_death_callback(report_failure);
#else
  for (const int signal : {SIGBUS, SIGFPE, SIGILL, SIGSEGV}) std::signal(signal, handle_signal);
#endif
  for (const int signal : {SIGABRT, SIGALRM, SIGTRAP}) std::signal(signal, handle_signal);

  std::vector<std::string> inputs;
  for (const auto& path : files) {
    std::ifstream stream(path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (!stream) throw std::runtime_error("cannot read " + path.string());
    current_name = path.string();
    run(content, static_cast<unsigned>(timeout));
    inputs.push_back(std::move(content));
  }

  Random random(seed);
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  std::uint64_t done = 0;
  for (; seconds != 0 ? std::chrono::steady_clock::now() < end : done < runs; ++done) {
    const std::size_t chosen = random.below(inputs.size());
    const std::string input = vary(inputs[chosen], inputs, random, static_cast<std::size_t>(maximum));
    current_name = "variation " + std::to_string(done + 1) + " with seed " + std::to_string(seed) + ", from " + files[chosen].string();
    run(input, static_cast<unsigned>(timeout));
  }
  std::cout << fs::path(argv[0]).filename().string() << ": " << inputs.size() << " inputs";
  if (done != 0) std::cout << " and " << done << " variations";
  std::cout << " passed\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run_all(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << argv[0] << ": " << error.what() << '\n';
    return 2;
  }
}
