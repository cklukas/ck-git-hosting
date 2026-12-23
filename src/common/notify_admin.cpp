// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <ctime>
#include <ostream>

#include "ckgit/notify.hpp"
#include "ckgit/server_config.hpp"

namespace ckgit {

int notifyCommand(const std::vector<std::string>& arguments, std::ostream& out, std::ostream& errors) {
  constexpr int kUsage = 2;
  const auto usage = [&] {
    errors << "ckgit-admin: usage: ckgit-admin notify test [--target NAME] --config FILE\n"
              "                    ckgit-admin notify status [--json] --config FILE\n";
    return kUsage;
  };
  const std::string action = arguments.empty() ? std::string{} : arguments.front();
  if (action != "test" && action != "status") return usage();
  std::optional<std::string> config_path, target;
  bool json = false;
  for (std::size_t index = 1; index < arguments.size(); ++index) {
    const std::string& argument = arguments[index];
    if (argument == "--config" || (argument == "--target" && action == "test")) {
      if (index + 1 == arguments.size()) {
        errors << "ckgit-admin: " << argument << " requires a value\n";
        return kUsage;
      }
      (argument == "--config" ? config_path : target) = arguments[++index];
    } else if (argument == "--json" && action == "status") {
      json = true;
    } else {
      errors << "ckgit-admin: unknown notify " << action << " option: " << argument << "\n";
      return kUsage;
    }
  }
  if (!config_path) return usage();
  const ServerConfig config = loadServerConfig(*config_path);
  if (!config.state_root) {
    errors << "ckgit-admin: state_root is not set in " << *config_path << "\n";
    return kUsage;
  }
  if (action == "test") return sendNotifyTest({*config.state_root, target}, out, errors) ? 0 : 1;
  const NotifyStatus status = readNotifyStatus(*config.state_root);
  const auto now = static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
  out << (json ? renderNotifyStatusJson(status) : renderNotifyStatusText(status, now));
  return 0;
}

}  // namespace ckgit
