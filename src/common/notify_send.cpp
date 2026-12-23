// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/notify_send.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <charconv>
#include <ctime>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <optional>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "ckgit/private_store.hpp"
#include "ckgit/process.hpp"

namespace ckgit {
namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;
using std::chrono::steady_clock;

// A target that refuses a message has to be repaired by a person; trying every
// few seconds until then helps nobody.
constexpr seconds kRefusedDelay{30 * 60};

std::string withBackslash(std::string_view characters, std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (characters.find(c) != std::string_view::npos) out += '\\';
    out += c;
  }
  return out;
}

// "@all" and the like in a branch name must not call a whole channel: a
// zero-width space after the sign keeps it from being one.
std::string withoutMentions(const std::string& text) {
  std::string out;
  for (const char c : text) {
    out += c;
    if (c == '@') out += "\xE2\x80\x8B";
  }
  return out;
}

std::string escapeSlack(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else out += c;
  }
  return out;
}

std::string escapeMarkdown(std::string_view text) { return withoutMentions(withBackslash("\\`*_~|[]()<>#", text)); }

std::string joinedText(const NotifyText& text) { return text.body.empty() ? text.title : text.title + "\n" + text.body; }

struct ProgramResult {
  std::optional<int> exit;  // none: it had to be ended
  bool stopped = false;     // because the service stops
  std::string output;
};

// curl with its whole configuration on standard input.
ProgramResult runCurl(const std::string& curl, const std::string& configuration, seconds limit, const StopSignal& stop) {
  ProgramResult result;
  ProcessStream process({curl, "--disable", "--silent", "--config", "-"});
  const auto deadline = steady_clock::now() + limit;
  std::string_view left = configuration;
  char buffer[1024];
  for (;;) {
    bool idle = true;
    // Asked before reading: once curl has ended, everything it wrote is in the
    // pipe. The end of the output says less. Whatever else has the pipe open
    // would turn a message that arrived into one that is sent again.
    const auto exit = process.poll();
    if (!left.empty()) {
      const auto written = process.write(left);
      if (written < 0) left = {};  // it ended without reading everything; its exit status says why
      else { left.remove_prefix(static_cast<std::size_t>(written)); idle = written == 0; }
      if (left.empty()) process.closeInput();
    }
    const auto received = process.read(buffer, sizeof(buffer));
    if (received > 0) {
      result.output.append(buffer, std::min(static_cast<std::size_t>(received), 256 - std::min<std::size_t>(256, result.output.size())));
      idle = false;
    } else if (exit) {
      result.exit = exit;
      return result;
    }
    if (stop.requested()) { result.stopped = true; return result; }
    if (steady_clock::now() >= deadline) return result;
    if (idle) std::this_thread::sleep_for(milliseconds(10));
  }
}

// A value in curl's configuration syntax.
std::string curlValue(std::string_view value) {
  std::string out = "\"";
  for (const char c : value) {
    if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else { if (c == '"' || c == '\\') out += '\\'; out += c; }
  }
  return out + "\"";
}

std::string curlFailure(int status) {
  switch (status) {
    case 5: case 6: return "its name could not be resolved";
    case 7: return "no connection could be made";
    case 28: return "it did not answer in time";
    case 35: return "the encrypted connection failed";
    case 52: case 56: return "the connection was closed without an answer";
    case 60: return "its certificate is not trusted";
    case 126: case 127: return "curl could not be started";
    default: return "curl failed with status " + std::to_string(status);
  }
}

// The addresses to pin an unencrypted connection to: every one must be on this
// machine or a private network, and curl then uses exactly these.
std::optional<std::string> privateAddresses(const NotifyAddress& address, std::string* problem) {
  addrinfo hints {};
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  if (::getaddrinfo(address.host.c_str(), nullptr, &hints, &found) != 0 || found == nullptr) {
    *problem = "its name could not be resolved";
    return std::nullopt;
  }
  const std::unique_ptr<addrinfo, void (*)(addrinfo*)> owner(found, ::freeaddrinfo);
  std::string list;
  for (const addrinfo* entry = found; entry != nullptr; entry = entry->ai_next) {
    if (!isPrivateNetworkAddress(entry->ai_addr)) {
      *problem = "an address outside the private network needs https://";
      return std::nullopt;
    }
    char text[INET6_ADDRSTRLEN];
    const void* bytes = entry->ai_family == AF_INET
                            ? static_cast<const void*>(&reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr)
                            : static_cast<const void*>(&reinterpret_cast<const sockaddr_in6*>(entry->ai_addr)->sin6_addr);
    if (::inet_ntop(entry->ai_family, bytes, text, sizeof(text)) == nullptr) continue;
    const std::string one = entry->ai_family == AF_INET ? std::string(text) : "[" + std::string(text) + "]";
    list += (list.empty() ? "" : ",") + one;
  }
  if (list.empty()) { *problem = "its name could not be resolved"; return std::nullopt; }
  return list;
}

OutboxOutcome sendToWeb(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                        const NotifySendOptions& options, const StopSignal& stop) {
  const NotifyRequest request = renderNotifyRequest(target, events, options.dashboard_url);
  std::string configuration = "url = " + curlValue(target.address.url) + "\ngloboff\nno-location\ndata-raw = " +
                              curlValue(request.body) + "\n";
  if (target.address.encrypted) {
    configuration += "proto = \"=https\"\n";
  } else {
    std::string problem;
    const auto addresses = privateAddresses(target.address, &problem);
    if (!addresses) return OutboxOutcome::retry(problem, problem.ends_with("https://") ? std::optional(kRefusedDelay) : std::nullopt);
    configuration += "proto = \"=http\"\nnoproxy = \"*\"\n";
    if (!target.address.ipv6) {
      configuration += "resolve = " + curlValue(target.address.host + ":" + std::to_string(target.address.port) + ":" + *addresses) + "\n";
    }
  }
  for (const std::string& header : request.headers) configuration += "header = " + curlValue(header) + "\n";
  if (!target.token.empty()) configuration += "header = " + curlValue("Authorization: Bearer " + target.token) + "\n";
  configuration += "user-agent = \"ck-git-hosting\"\nconnect-timeout = 10\nmax-time = " +
                   std::to_string(options.time_limit.count()) +
                   "\nmax-filesize = 1048576\noutput = \"/dev/null\"\nwrite-out = \"%{http_code} %header{retry-after}\\n\"\n";

  const ProgramResult result = runCurl(options.curl, configuration, options.time_limit + seconds(5), stop);
  if (result.stopped) return OutboxOutcome::interrupted();
  if (!result.exit) return OutboxOutcome::retry("it did not answer in time");
  int status = 0;
  std::from_chars(result.output.data(), result.output.data() + result.output.size(), status);
  // The answer counts even when the rest of it was too long or too slow.
  if (status >= 200 && status < 300) return OutboxOutcome::done();
  if (status < 100) return OutboxOutcome::retry(*result.exit == 0 ? "it gave no valid answer" : curlFailure(*result.exit));
  const std::string answer = "it answered with HTTP status " + std::to_string(status);
  if (status < 400) {
    return OutboxOutcome::retry(answer + ", a redirect; enter the address it really has", kRefusedDelay);
  }
  std::optional<seconds> after;
  if (const auto space = result.output.find(' '); space != std::string::npos) {
    unsigned wait = 0;
    const char* const begin = result.output.data() + space + 1;
    const auto [end, error] = std::from_chars(begin, result.output.data() + result.output.size(), wait);
    if (error == std::errc{} && end != begin) after = seconds(std::min(wait, 86400U));
  }
  if (status < 500 && status != 408 && status != 425 && status != 429) {
    return OutboxOutcome::retry(answer + " and refused the message", std::max(after.value_or(kRefusedDelay), kRefusedDelay));
  }
  return OutboxOutcome::retry(answer, after);
}

OutboxOutcome sendToProgram(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                            const NotifySendOptions& options, const StopSignal& stop) {
  if (::access(target.command.front().c_str(), X_OK) != 0) {
    return OutboxOutcome::retry("its command does not exist or cannot be run by the service account", kRefusedDelay);
  }
  // A regular file, not a pipe: a program may read it as often and as slowly
  // as it likes, and one that reads nothing blocks nobody.
  const PrivateDirectory sending = PrivateDirectory(options.state_root).ensure("outbox").ensure("messages").ensure("sending");
  const std::string name = options.file_name;
  sending.write(name, target.type == NotifyTargetType::kMail
                          ? renderNotifyMail(target, events, options.dashboard_url,
                                             static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr))))
                          : renderNotifyJson(events, options.dashboard_url) + "\n");
  ProcessOptions process;
  process.timeout = options.time_limit;
  // Only its exit status counts, not when the last of its helpers lets go of
  // the output: a mail program may go on delivering in the background.
  process.discard_output = true;
  process.input_file = sending.path() / name;
  process.should_continue = [&stop] { return !stop.requested(); };
  std::optional<ProcessResult> result;
  try {
    result = runProcess(target.command, process);
  } catch (const std::exception&) {
    // What it says could name an argument, and an argument can be a secret.
  }
  static_cast<void>(sending.remove(name));
  if (!result) return OutboxOutcome::retry("its command could not be started");
  if (result->cancelled) return OutboxOutcome::interrupted();
  if (result->timed_out) {
    return OutboxOutcome::retry("its command did not finish within " + std::to_string(options.time_limit.count()) + " seconds");
  }
  if (result->exit_code != 0) {
    return OutboxOutcome::retry("its command ended with status " + std::to_string(result->exit_code));
  }
  return OutboxOutcome::done();
}

}  // namespace

bool isPrivateNetworkAddress(const struct sockaddr* address) {
  const auto isPrivateV4 = [](std::uint32_t value) {
    return value >> 24 == 127 || value >> 24 == 10 || value >> 20 == 0xAC1 || value >> 16 == 0xC0A8 || value >> 16 == 0xA9FE;
  };
  if (address == nullptr) return false;
  if (address->sa_family == AF_INET) {
    return isPrivateV4(ntohl(reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr));
  }
  if (address->sa_family != AF_INET6) return false;
  const auto& bytes = reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr.s6_addr;
  if (std::all_of(bytes, bytes + 10, [](unsigned char byte) { return byte == 0; })) {
    if (bytes[10] == 0xFF && bytes[11] == 0xFF) {
      return isPrivateV4(std::uint32_t{bytes[12]} << 24 | std::uint32_t{bytes[13]} << 16 | std::uint32_t{bytes[14]} << 8 | bytes[15]);
    }
    return std::all_of(bytes + 10, bytes + 15, [](unsigned char byte) { return byte == 0; }) && bytes[15] == 1;
  }
  return (bytes[0] & 0xFE) == 0xFC || (bytes[0] == 0xFE && (bytes[1] & 0xC0) == 0x80);
}

NotifyRequest renderNotifyRequest(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                                  const std::string& dashboard_url) {
  NotifyRequest request;
  NotifyTextOptions options;
  options.dashboard_url = dashboard_url;
  if (target.type == NotifyTargetType::kNtfy) {
    const NotifyText text = renderNotifyText(events, options);
    const auto priority = notifyPriority(events);
    request.headers = {"Content-Type: text/plain; charset=utf-8", "Title: " + notifyHeaderText(text.title),
                       "Priority: " + std::string(priority),
                       "Tags: " + std::string(priority == "low" ? "white_check_mark" : "warning")};
    if (events.size() == 1 && !dashboard_url.empty() && !events.front().problem.page.empty()) {
      request.headers.push_back("Click: " + dashboard_url + events.front().problem.page);
    }
    request.body = text.body.empty() ? text.title : text.body;
    return request;
  }
  request.headers = {"Content-Type: application/json"};
  switch (target.type) {
    case NotifyTargetType::kSlack: {
      options.escape = escapeSlack;
      NotifyText text = renderNotifyText(events, options);
      text.title = escapeSlack(text.title);
      request.body = "{\"text\":" + notifyJsonString(joinedText(text)) + ",\"mrkdwn\":false}";
      break;
    }
    case NotifyTargetType::kMattermost: {
      options.escape = escapeMarkdown;
      NotifyText text = renderNotifyText(events, options);
      text.title = escapeMarkdown(text.title);
      request.body = "{\"text\":" + notifyJsonString(joinedText(text)) + "}";
      break;
    }
    case NotifyTargetType::kDiscord: {
      // Discord takes at most 2000 characters.
      options.maximum_bytes = 1500;
      options.escape = escapeMarkdown;
      NotifyText text = renderNotifyText(events, options);
      text.title = escapeMarkdown(text.title);
      request.body = "{\"content\":" + notifyJsonString(joinedText(text)) + ",\"allowed_mentions\":{\"parse\":[]}}";
      break;
    }
    default: request.body = renderNotifyJson(events, dashboard_url); break;
  }
  return request;
}

std::string renderNotifyMail(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                             const std::string& dashboard_url, std::uint64_t now) {
  const NotifyText text = renderNotifyText(events, {16000, dashboard_url, {}});
  const auto time = static_cast<std::time_t>(now);
  std::tm fields {};
  char date[64] = "";
  if (localtime_r(&time, &fields) != nullptr) std::strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S %z", &fields);
  std::string recipients;
  for (const std::string& to : target.to) recipients += (recipients.empty() ? "" : ",\n ") + to;
  std::uint64_t newest = 0;
  for (const auto& event : events) newest = std::max(newest, event.sequence);
  std::string mail = "From: " + target.from + "\nTo: " + recipients + "\nSubject: " + notifyHeaderText(text.title) +
                     "\nDate: " + date + "\nMessage-ID: <ck-git-hosting." + std::to_string(now) + "." +
                     std::to_string(newest) + target.from.substr(target.from.find('@')) +
                     ">\nAuto-Submitted: auto-generated\nMIME-Version: 1.0\n"
                     "Content-Type: text/plain; charset=utf-8\nContent-Transfer-Encoding: base64\n\n";
  // Base64 keeps lines short and needs nothing of the mail servers on the way.
  const std::string body = base64Encode(joinedText(text) + "\n");
  for (std::size_t start = 0; start < body.size(); start += 76) mail += body.substr(start, 76) + "\n";
  return mail;
}

OutboxOutcome sendNotifyMessage(const NotifyTarget& target, const std::vector<NotifyEvent>& events,
                                const NotifySendOptions& options, const StopSignal& stop) {
  if (events.empty()) return OutboxOutcome::done();
  const bool program = target.type == NotifyTargetType::kCommand || target.type == NotifyTargetType::kMail;
  return program ? sendToProgram(target, events, options, stop) : sendToWeb(target, events, options, stop);
}

}  // namespace ckgit
