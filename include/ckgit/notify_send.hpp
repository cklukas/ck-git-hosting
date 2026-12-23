// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "ckgit/notify_config.hpp"
#include "ckgit/notify_event.hpp"
#include "ckgit/outbox.hpp"

struct sockaddr;

namespace ckgit {

struct NotifySendOptions {
  // Where a message for a program is laid down for its standard input.
  std::filesystem::path state_root;
  std::string file_name = "message";  // no two messages under way at once share it
  std::string dashboard_url;
  // The whole attempt, whatever the other side does.
  std::chrono::seconds time_limit{30};
  std::string curl = "curl";
};

// Gives one message to one target. A program gets it on standard input and no
// shell is involved; a web address is contacted with curl, which learns the
// address and the token from its standard input and never follows a redirect.
//
// The reason of a failure says what happened and never where: no address, no
// token, and nothing of what the other side or the program answered.
OutboxOutcome sendNotifyMessage(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                                const NotifySendOptions& options, const StopSignal& stop);

// Loopback, link-local and private networks (RFC 1918, RFC 4193): the only
// ones a message is sent to without encryption.
bool isPrivateNetworkAddress(const struct sockaddr* address);

// What a type sends, for tests and for a look at it.
std::string renderNotifyMail(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                             const std::string& dashboard_url, std::uint64_t now);
struct NotifyRequest {
  std::vector<std::string> headers;
  std::string body;
};
NotifyRequest renderNotifyRequest(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                                  const std::string& dashboard_url);

}  // namespace ckgit
