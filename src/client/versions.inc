// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// Included inside main.cpp's anonymous namespace. Whether this client and its
// server are of the same version. The paired server is the only one asked.

// The three release numbers a build identifier starts with ("1.1.6+g12ab...").
// nullopt for a build without them, which can then not be compared.
std::optional<std::array<unsigned int, 3>> releaseNumbers(std::string_view version) {
  std::array<unsigned int, 3> numbers{};
  const char* position = version.data();
  const char* const end = version.data() + version.size();
  for (std::size_t index = 0; index < numbers.size(); ++index) {
    if (index != 0) {
      if (position == end || *position != '.') return std::nullopt;
      ++position;
    }
    const auto [next, error] = std::from_chars(position, end, numbers[index]);
    if (error != std::errc{}) return std::nullopt;
    position = next;
  }
  return position == end || *position == '+' || *position == '-' ? std::optional(numbers) : std::nullopt;
}

// Negative when this client is older than the server, positive when it is
// newer, and 0 when both are the same release or cannot be compared.
int compareWithServerVersion(std::string_view server_version) {
  const auto client = releaseNumbers(ckgit::buildVersion());
  const auto server = releaseNumbers(server_version);
  if (!client.has_value() || !server.has_value() || *client == *server) return 0;
  return *client < *server ? -1 : 1;
}

// One sentence for people, or nothing when there is nothing to say.
std::string versionAdvice(std::string_view server_version) {
  const int order = compareWithServerVersion(server_version);
  if (order == 0) return {};
  std::string server(server_version);
  for (auto& character : server) {
    if (static_cast<unsigned char>(character) <= 0x20 || static_cast<unsigned char>(character) > 0x7e) character = '?';
  }
  return order < 0 ? "this client (" + ckgit::buildVersion() + ") is older than the server (" + server +
                         "); install the current ckgit on this device"
                   : "the server (" + server + ") is older than this client (" + ckgit::buildVersion() +
                         "); some commands may need it upgraded";
}

// When the server's version was last read and when an old client was last
// mentioned, so that both happen at most once a day. Losing this file only
// means asking once more.
struct VersionMemory {
  std::uint64_t checked{0};
  std::uint64_t mentioned{0};
};

VersionMemory loadVersionMemory(const std::filesystem::path& file) {
  VersionMemory memory;
  std::ifstream input(file, std::ios::binary);
  std::string line;
  for (int count = 0; count < 3 && std::getline(input, line); ++count) {
    const auto read = [&](std::string_view key, std::uint64_t* value) {
      if (line.rfind(key, 0) != 0) return;
      std::uint64_t number = 0;
      const auto [end, error] = std::from_chars(line.data() + key.size(), line.data() + line.size(), number);
      if (error == std::errc{} && end == line.data() + line.size()) *value = number;
    };
    read("checked=", &memory.checked);
    read("mentioned=", &memory.mentioned);
  }
  return memory;
}

// After a command that people run and that reached the server: mentions an
// outdated client, at most once a day and only on a terminal. Never delays or
// fails the command itself.
void mentionOutdatedClient(const std::string& command, const std::vector<std::string>& arguments) noexcept {
  static const std::set<std::string> kSilent{"version", "doctor", "setup", "completion", "config", "__complete"};
  constexpr std::uint64_t kDay = 24 * 60 * 60;
  try {
    if (!reached_server.has_value() || kSilent.contains(command) || isatty(STDERR_FILENO) == 0 || isatty(STDOUT_FILENO) == 0 ||
        std::find(arguments.begin(), arguments.end(), "--json") != arguments.end()) {
      return;
    }
    const auto& config = *reached_server;
    const auto file = config.config_directory / "version-check";
    auto memory = loadVersionMemory(file);
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                    std::chrono::system_clock::now().time_since_epoch()).count());
    const auto due = [&](std::uint64_t last) { return last > now || now - last >= kDay; };
    if (seen_server_version.empty()) {
      if (!due(memory.checked)) return;
      const auto reply = controlRpc(config, "version");
      if (reply.exit_code == 0 && !reply.timed_out && reply.output.rfind("ok ", 0) == 0 && reply.output.back() == '\n') {
        seen_server_version = reply.output.substr(3, reply.output.size() - 4);
      }
    }
    const bool outdated = compareWithServerVersion(seen_server_version) < 0;
    const bool mention = outdated && due(memory.mentioned);
    if (!mention && !due(memory.checked)) return;
    if (mention) {
      std::cerr << "note: " << versionAdvice(seen_server_version) << "\n";
      memory.mentioned = now;
    }
    memory.checked = now;
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output << "schema_version=1\nchecked=" << memory.checked << "\nmentioned=" << memory.mentioned << "\n";
  } catch (const std::exception&) {
    // Only a courtesy.
  }
}
