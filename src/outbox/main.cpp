// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

// ck-outboxd: the one server process that may open outgoing connections. The
// dashboard daemon is confined to this machine and stays so; whatever has to
// reach another one is written into a queue below the state root (see
// ckgit/outbox.hpp) and done here.

#include <csignal>
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

#include "ckgit/cli_help.hpp"
#include "ckgit/mirror.hpp"
#include "ckgit/mirror_service.hpp"
#include "ckgit/notify.hpp"
#include "ckgit/outbox.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/server_doctor.hpp"

namespace {

constexpr char kProgram[] = "ck-outboxd";

ckgit::StopSignal* g_stop = nullptr;
void onStop(int) { g_stop->request(); }

int usage(std::ostream& out, int code) {
  out << "usage:\n"
         "  ck-outboxd serve --config FILE [--once]\n"
         "  ck-outboxd check --config FILE\n"
         "\n"
         "serve does the server's outgoing work from the queues below the state root,\n"
         "in the foreground, until it gets SIGTERM or SIGINT. --once does what is due\n"
         "now and returns. check succeeds when the configuration gives it something to\n"
         "do; the service starts only then.\n";
  return code;
}

// Every kind of outgoing work this server is configured for. A feature that is
// not configured adds nothing, and without any the service stays off.
ckgit::OutboxParts configuredParts(const ckgit::ServerConfig& config, const std::filesystem::path& config_path) {
  ckgit::OutboxParts parts;
  ckgit::NotifyMonitorOptions messages;
  messages.state_root = *config.state_root;
  messages.repo_root = config.repo_root;
  messages.doctor = [config_path] {
    ckgit::ServerDoctorOptions options;
    options.config_path = config_path;
    return ckgit::runServerDoctor(options);
  };
  ckgit::addNotifyParts(parts, messages);
  // Last: when the service runs for any other reason, it also serves mirrors
  // that are added later.
  if (!parts.empty() || !ckgit::listMirrors(*config.state_root).empty()) {
    ckgit::MirrorServiceOptions mirrors;
    mirrors.repo_root = config.repo_root;
    mirrors.state_root = *config.state_root;
    if (!config.control_socket.empty()) mirrors.control_socket = config.control_socket;
    ckgit::addMirrorParts(parts, mirrors);
  }
  return parts;
}

int run(const std::string& command, const std::filesystem::path& config_path, bool once) {
  const ckgit::ServerConfig config = ckgit::loadServerConfig(config_path);
  if (!config.state_root.has_value() || config.state_root->empty()) {
    std::cerr << kProgram << ": state_root is not set in " << config_path.string() << "\n";
    return 2;
  }
  ckgit::OutboxParts parts = configuredParts(config, config_path);
  if (parts.empty()) {
    std::cerr << kProgram << ": nothing is configured that sends anything to another machine\n";
    return 1;
  }
  if (command == "check") return 0;

  static ckgit::StopSignal stop;
  g_stop = &stop;
  struct sigaction action {};
  action.sa_handler = onStop;
  ::sigaction(SIGTERM, &action, nullptr);
  ::sigaction(SIGINT, &action, nullptr);
  std::signal(SIGPIPE, SIG_IGN);
  if (!once) {
    ckgit::recordRuntimeComponent(*config.state_root, kProgram, ckgit::buildVersion());
    std::cout << kProgram << ": ready\n" << std::flush;
  }
  ckgit::runOutbox(*config.state_root, std::move(parts), stop, once);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const std::string command = argc >= 2 ? argv[1] : "";
    if (command == "-h" || command == "--help") return usage(std::cout, 0);
    if (command == "-V" || command == "--version") {
      std::cout << ckgit::versionLine(kProgram);
      return 0;
    }
    if (command != "serve" && command != "check") return usage(std::cerr, 2);
    std::filesystem::path config_path;
    bool once = false;
    for (int index = 2; index < argc; ++index) {
      const std::string option = argv[index];
      if (option == "--config") {
        if (++index >= argc) throw std::runtime_error("--config requires a value");
        config_path = argv[index];
      } else if (option == "--once" && command == "serve") {
        once = true;
      } else {
        throw std::runtime_error("unknown " + command + " option: " + option);
      }
    }
    if (config_path.empty()) {
      std::cerr << kProgram << ": " << command << " requires --config FILE\n";
      return usage(std::cerr, 2);
    }
    return run(command, config_path, once);
  } catch (const std::exception& error) {
    std::cerr << kProgram << ": " << error.what() << "\n";
    return 2;
  }
}
