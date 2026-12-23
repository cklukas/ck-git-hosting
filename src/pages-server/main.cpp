// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
//
// ck-pagesd serves published static sites ("Pages") on their own port, a
// distinct origin from the dashboard. It is a separate, minimal process on
// purpose: it serves arbitrary project-generated content, so it is kept away
// from the daemon's control socket, admin surface, and metadata store. It only
// ever reads regular files under pages_root and never executes anything.

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "ckgit/cli_help.hpp"
#include "ckgit/http_guard.hpp"
#include "ckgit/http_request.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/validation.hpp"

namespace {

volatile std::sig_atomic_t g_stop = 0;
void onStop(int) { g_stop = 1; }

constexpr std::size_t kMaximumRequestBytes = 16 * 1024;
// Matches kMaximumPagesFileBytes; files are streamed in bounded 64 KiB chunks.
// 1 GiB comfortably serves large PDFs without holding them in memory.
constexpr std::size_t kMaximumServedBytes = static_cast<std::size_t>(1) << 30;   // 1 GiB per file

int usage(std::ostream& out, int code) {
  out << "usage:\n"
         "  ck-pagesd serve --config FILE\n"
         "  ck-pagesd check --config FILE\n"
         "\n"
         "serve serves published static sites from pages_root on pages_http_port; both\n"
         "must be set in the configuration file. check exits 0 when they are both set,\n"
         "printing nothing, and 1 with a one-line reason otherwise -- used by the\n"
         "packaged unit's ExecCondition so the service stays cleanly inactive, rather\n"
         "than restart-looping, when Pages is not configured.\n";
  return code;
}

// Reads the next request header block (up to the blank line), preserving any
// pipelined trailing bytes in `buffer`, bounded in both bytes and wall-clock time.
bool readHeaders(int fd, std::string* buffer, std::string* request_out, std::chrono::seconds timeout) {
  char chunk[4096];
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    const std::size_t end = buffer->find("\r\n\r\n");
    if (end != std::string::npos) {
      *request_out = buffer->substr(0, end + 4);
      buffer->erase(0, end + 4);
      return true;
    }
    if (buffer->size() >= kMaximumRequestBytes) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline || g_stop != 0) return false;
    const int remaining_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    pollfd pfd{fd, POLLIN, 0};
    const int ready = ::poll(&pfd, 1, std::min(std::max(1, remaining_ms), 250));
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) return false;
    if (ready == 0) continue;
    const std::size_t room = std::min(sizeof(chunk), kMaximumRequestBytes - buffer->size());
    const ssize_t received = ::read(fd, chunk, room);
    if (received < 0 && errno == EINTR) continue;
    if (received <= 0) return false;
    buffer->append(chunk, static_cast<std::size_t>(received));
  }
}

bool writeAll(int fd, std::string_view data) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    const ssize_t written = ::write(fd, data.data() + offset, data.size() - offset);
    if (written < 0 && errno == EINTR) continue;
    if (written <= 0) return false;
    offset += static_cast<std::size_t>(written);
  }
  return true;
}

std::string responseHeaders(int status, std::string_view reason, std::string_view content_type,
                            std::uintmax_t content_length, std::string_view etag = {},
                            std::string_view cache_control = "no-cache",
                            std::string_view extra_headers = {}, bool keep_alive = false) {
  std::string headers = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) + "\r\n";
  if (!content_type.empty()) headers += "Content-Type: " + std::string(content_type) + "\r\n";
  headers += "Content-Length: " + std::to_string(content_length) + "\r\n";
  if (!etag.empty()) headers += "ETag: " + std::string(etag) + "\r\n";
  if (!extra_headers.empty()) headers += std::string(extra_headers);
  headers += "X-Content-Type-Options: nosniff"
             "\r\nReferrer-Policy: no-referrer"
             "\r\nCache-Control: " + std::string(cache_control) +
             (keep_alive ? "\r\nConnection: keep-alive\r\nKeep-Alive: timeout=3, max=64\r\n\r\n"
                         : "\r\nConnection: close\r\n\r\n");
  return headers;
}

bool sendResponse(int fd, int status, std::string_view reason, std::string_view content_type,
                  std::string_view body, bool head_only, std::string_view extra_headers = {},
                  bool keep_alive = false) {
  const std::string headers =
      responseHeaders(status, reason, content_type, body.size(), {}, "no-cache", extra_headers, keep_alive);
  if (!writeAll(fd, headers)) return false;
  return head_only || writeAll(fd, body);
}

bool sendError(int fd, int status, std::string_view reason, bool head_only,
               std::string_view extra_headers = {}, bool keep_alive = false) {
  const std::string body = "<!doctype html><meta charset=utf-8><title>" + std::to_string(status) +
                           "</title><p>" + std::string(reason) + "</p>\n";
  return sendResponse(fd, status, reason, "text/html; charset=utf-8", body, head_only, extra_headers, keep_alive);
}

bool sendRedirect(int fd, std::string_view location, bool head_only, bool keep_alive) {
  const std::string body = "<!doctype html><meta charset=utf-8><title>308</title><p>Permanent Redirect</p>\n";
  return sendResponse(fd, 308, "Permanent Redirect", "text/html; charset=utf-8", body, head_only,
                      "Location: " + std::string(location) + "\r\n", keep_alive);
}

bool sendCustomNotFound(int fd, const std::filesystem::path& pages_root, std::string_view project,
                        bool head_only, bool keep_alive, bool* headers_sent_out) {
  bool served = false;
  bool write_ok = true;
  const bool streamed = ckgit::streamCurrentPage(
      pages_root, project, "404.html", 4 * 1024 * 1024,
      [&](const ckgit::PageFileMeta& opened) {
        served = true;
        *headers_sent_out = true;
        write_ok = writeAll(
            fd, responseHeaders(404, "Not Found", "text/html; charset=utf-8", opened.size, {},
                                "no-cache", {}, keep_alive));
        if (head_only || !write_ok) return false;
        return true;
      },
      [&](std::string_view chunk) {
        write_ok = writeAll(fd, chunk);
        return write_ok;
      });
  if (!served) return false;
  return write_ok && (head_only || streamed);
}

// The names this server answers to. It is meant to be reached from the whole
// network under whatever name the machine has there, so every address and every
// name that only a private network can define is accepted. A public domain name
// has to be configured: anybody can point one at a private address, and a page
// opened under it could then read these sites with the visitor's browser.
ckgit::HttpHostPolicy hostPolicy(const ckgit::ServerConfig& config) {
  ckgit::HttpHostPolicy policy(config.pages_http_hosts);
  policy.acceptPrivateNames();
  if (config.pages_public_url.has_value()) {
    std::string_view url = *config.pages_public_url;
    url.remove_prefix(std::min(url.find("://") + 3, url.size()));
    if (const auto authority = ckgit::parseHttpAuthority(url.substr(0, url.find('/')))) policy.accept(authority->host);
  }
  return policy;
}

struct Site {
  std::filesystem::path pages_root;
  ckgit::HttpHostPolicy hosts;
  ckgit::RefusedHosts refused_hosts{};
};

void handle(int fd, Site& site) {
  const auto& pages_root = site.pages_root;
  constexpr unsigned kMaxKeepAliveRequests = 64;
  std::string buffer;
  for (unsigned req_num = 0; req_num < kMaxKeepAliveRequests && g_stop == 0; ++req_num) {
    std::string raw;
    const auto timeout = req_num == 0 ? std::chrono::seconds(5) : std::chrono::seconds(3);
    if (!readHeaders(fd, &buffer, &raw, timeout)) return;
    const std::optional<ckgit::HttpRequest> request =
        ckgit::parseReadOnlyHttpRequest(raw, ckgit::HttpTargetMode::kStaticSite);
    if (!request.has_value()) {
      sendError(fd, 400, "Bad Request", false, {}, false);
      return;
    }
    if (request->method == ckgit::HttpMethod::kPost) {
      // Force Connection: close on 405 without reusing the socket so any
      // unread request body cannot desync subsequent keep-alive reads.
      sendError(fd, 405, "Method Not Allowed", false, "Allow: GET, HEAD\r\n", false);
      return;
    }
    if (site.hosts.classify(*request) == ckgit::HttpHostKind::kRefused) {
      const std::string message = ckgit::refusedHostMessage(*request, "pages_http_hosts");
      if (site.refused_hosts.firstTime(*request)) {
        std::cerr << "ck-pagesd: warning: refused a request: " + message + "\n" << std::flush;
      }
      sendResponse(fd, 421, "Misdirected Request", "text/plain; charset=utf-8", message + "\n",
                   request->method == ckgit::HttpMethod::kHead);
      return;
    }
    const bool keep_alive =
        (req_num + 1 < kMaxKeepAliveRequests) && g_stop == 0 && ckgit::httpKeepAliveRequested(*request);
    const bool head_only = request->method == ckgit::HttpMethod::kHead;

    std::string_view target = request->target;
    const auto query = target.find_first_of("?#");
    if (query != std::string_view::npos) target = target.substr(0, query);

    const std::optional<std::string> decoded = ckgit::decodeRequestPath(target);
    if (!decoded.has_value() || decoded->empty() || decoded->front() != '/') {
      if (!sendError(fd, 404, "Not Found", head_only, {}, keep_alive) || !keep_alive) return;
      continue;
    }
    std::string_view remainder = std::string_view(*decoded).substr(1);  // drop leading '/'
    const auto slash = remainder.find('/');
    const std::string_view project = remainder.substr(0, slash);
    const std::string_view path = slash == std::string_view::npos ? std::string_view{} : remainder.substr(slash + 1);
    if (!ckgit::isValidProjectName(project)) {
      if (!sendError(fd, 404, "Not Found", head_only, {}, keep_alive) || !keep_alive) return;
      continue;
    }
    // WEB-03: redirect directory paths without a trailing slash so relative
    // assets and links inside index.html resolve against the directory.
    if (slash == std::string_view::npos) {
      bool ok = false;
      if (ckgit::inspectCurrentPage(pages_root, project, "", kMaximumServedBytes).has_value()) {
        ok = sendRedirect(fd, "/" + std::string(project) + "/", head_only, keep_alive);
      } else {
        bool custom_headers_sent = false;
        if (sendCustomNotFound(fd, pages_root, project, head_only, keep_alive, &custom_headers_sent)) {
          ok = true;
        } else if (custom_headers_sent) {
          return;
        } else {
          ok = sendError(fd, 404, "Not Found", head_only, {}, keep_alive);
        }
      }
      if (!ok || !keep_alive) return;
      continue;
    }
    const std::string_view cache_control =
        (path.find("_ckdocs-mermaid/") != std::string_view::npos ||
         path.find("assets/diagram-") != std::string_view::npos)
            ? "public, max-age=31536000, immutable"
            : "no-cache";
    // Single open+fstat path: streamCurrentPageRange delivers metadata in `begin`
    // before reading any bytes, allowing 304, 206, 416, and HEAD without wasted I/O.
    bool handled = false;
    bool headers_sent = false;
    bool write_ok = true;
    const bool streamed = ckgit::streamCurrentPageRange(
        pages_root, project, path, kMaximumServedBytes,
        [&](const ckgit::PageFileMeta& opened, std::uintmax_t* offset, std::uintmax_t* length) {
          if (!opened.etag.empty() && ckgit::httpEtagMatches(request->if_none_match, opened.etag)) {
            const std::string not_modified = "HTTP/1.1 304 Not Modified\r\nETag: " + opened.etag +
                                             "\r\nX-Content-Type-Options: nosniff"
                                             "\r\nReferrer-Policy: no-referrer"
                                             "\r\nCache-Control: " + std::string(cache_control) +
                                             (keep_alive ? "\r\nConnection: keep-alive\r\nKeep-Alive: timeout=3, max=64\r\n\r\n"
                                                         : "\r\nConnection: close\r\n\r\n");
            write_ok = writeAll(fd, not_modified);
            handled = true;
            return false;
          }
          if (!request->range.empty()) {
            const auto range = ckgit::parseHttpByteRange(request->range, opened.size);
            if (range.has_value()) {
              if (!range->satisfiable) {
                headers_sent = true;
                handled = true;
                write_ok = sendError(
                    fd, 416, "Range Not Satisfiable", head_only,
                    "Accept-Ranges: bytes\r\nContent-Range: bytes */" + std::to_string(opened.size) + "\r\n",
                    keep_alive);
                return false;
              }
              *offset = range->start;
              *length = range->end - range->start + 1;
              headers_sent = true;
              const std::string extra = "Accept-Ranges: bytes\r\nContent-Range: bytes " +
                                        std::to_string(range->start) + "-" + std::to_string(range->end) + "/" +
                                        std::to_string(opened.size) + "\r\n";
              write_ok = writeAll(
                  fd, responseHeaders(206, "Partial Content", opened.content_type, *length, opened.etag,
                                      cache_control, extra, keep_alive));
              if (head_only || !write_ok) {
                handled = true;
                return false;
              }
              return true;
            }
          }
          headers_sent = true;
          write_ok = writeAll(
              fd, responseHeaders(200, "OK", opened.content_type, opened.size, opened.etag, cache_control,
                                  "Accept-Ranges: bytes\r\n", keep_alive));
          if (head_only || !write_ok) {
            handled = true;
            return false;
          }
          return true;
        },
        [&](std::string_view chunk) {
          write_ok = writeAll(fd, chunk);
          return write_ok;
        });
    if (!write_ok) return;
    if (headers_sent && !handled && !streamed) return;  // mid-stream read error: drop connection
    if (!streamed && !handled && !headers_sent) {
      bool ok = false;
      if (!path.empty() && path.back() != '/' &&
          ckgit::inspectCurrentPage(pages_root, project, std::string(path) + "/", kMaximumServedBytes).has_value()) {
        ok = sendRedirect(fd, std::string(target) + "/", head_only, keep_alive);
      } else {
        bool custom_headers_sent = false;
        if (sendCustomNotFound(fd, pages_root, project, head_only, keep_alive, &custom_headers_sent)) {
          ok = true;
        } else if (custom_headers_sent) {
          return;
        } else {
          ok = sendError(fd, 404, "Not Found", head_only, {}, keep_alive);
        }
      }
      if (!ok || !keep_alive) return;
      continue;
    }
    if (!keep_alive) return;
  }
}

// WP4/D3: whether this server is configured to serve Pages at all. Shared by
// the packaged unit's ExecCondition (see packaging/systemd/ck-pages.service)
// and by an operator running it by hand. Deliberately does not open the
// listening socket or touch pages_root: it only reads the same two keys
// serve() requires, so it is safe to run as a pre-flight check before the
// service account and its filesystem access are fully set up.
int check(const std::filesystem::path& config_path) {
  const ckgit::ServerConfig config = ckgit::loadServerConfig(config_path);
  if (!config.pages_root.has_value() || config.pages_root->empty()) {
    std::cerr << "ck-pagesd: pages_root is not set in " << config_path.string() << "\n";
    return 1;
  }
  if (!config.pages_http_port.has_value()) {
    std::cerr << "ck-pagesd: pages_http_port is not set in " << config_path.string() << "\n";
    return 1;
  }
  return 0;
}

int serve(const std::filesystem::path& config_path) {
  const ckgit::ServerConfig config = ckgit::loadServerConfig(config_path);
  if (!config.pages_root.has_value() || config.pages_root->empty()) {
    std::cerr << "ck-pagesd: serve requires pages_root in the configuration\n";
    return 2;
  }
  if (!config.pages_http_port.has_value()) {
    std::cerr << "ck-pagesd: serve requires pages_http_port in the configuration\n";
    return 2;
  }
  Site site{*config.pages_root, hostPolicy(config)};
  const unsigned short port = *config.pages_http_port;
  // Record the running version so the dashboard and `ckgit version` can report
  // it; best-effort, and only when a state root is configured and writable.
  if (config.state_root.has_value() && !config.state_root->empty()) {
    ckgit::recordRuntimeComponent(*config.state_root, "ck-pagesd", ckgit::buildVersion());
  }

  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) {
    std::cerr << "ck-pagesd: could not create the listening socket\n";
    return 1;
  }
  const int enabled = 1;
  ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);  // LAN-exposable, a distinct origin
  address.sin_port = htons(port);
  if (::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
      ::listen(listener, 128) != 0) {
    std::cerr << "ck-pagesd: could not bind port " << port << "\n";
    ::close(listener);
    return 1;
  }

  struct sigaction action {};
  action.sa_handler = onStop;
  ::sigaction(SIGTERM, &action, nullptr);
  ::sigaction(SIGINT, &action, nullptr);
  std::signal(SIGPIPE, SIG_IGN);

  unsigned short bound_port = port;
  sockaddr_in bound{};
  socklen_t bound_size = sizeof(bound);
  if (::getsockname(listener, reinterpret_cast<sockaddr*>(&bound), &bound_size) == 0 &&
      bound_size == sizeof(bound)) {
    bound_port = ntohs(bound.sin_port);
  }
  std::cout << "ck-pagesd: pages ready on " << bound_port << "\n" << std::flush;
  constexpr std::size_t kPagesWorkerCount = 16;
  constexpr std::size_t kMaximumQueuedClients = 128;
  std::deque<int> queue;
  std::mutex mutex;
  std::condition_variable ready;
  bool stopping = false;
  std::vector<std::thread> workers;
  workers.reserve(kPagesWorkerCount);
  for (std::size_t i = 0; i < kPagesWorkerCount; ++i) {
    workers.emplace_back([&] {
      while (true) {
        int client = -1;
        {
          std::unique_lock lock(mutex);
          ready.wait(lock, [&] { return stopping || !queue.empty(); });
          if (stopping && queue.empty()) return;
          client = queue.front();
          queue.pop_front();
        }
        try {
          handle(client, site);
        } catch (const std::exception&) {
        }
        ::close(client);
      }
    });
  }
  while (g_stop == 0) {
    pollfd pending{listener, POLLIN, 0};
    if (::poll(&pending, 1, 250) <= 0) continue;
    const int client = ::accept(listener, nullptr, nullptr);
    if (client < 0) {
      if (errno == EINTR) continue;
      break;
    }
    ::fcntl(client, F_SETFD, FD_CLOEXEC);
    const timeval timeout{10, 0};
    ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    {
      std::lock_guard lock(mutex);
      if (queue.size() >= kMaximumQueuedClients) {
        ::close(client);
        continue;
      }
      queue.push_back(client);
    }
    ready.notify_one();
  }
  {
    std::lock_guard lock(mutex);
    stopping = true;
    for (const int client : queue) ::close(client);
    queue.clear();
  }
  ready.notify_all();
  for (auto& worker : workers) worker.join();
  ::close(listener);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc >= 2 && (std::string(argv[1]) == "-h" || std::string(argv[1]) == "--help")) {
      return usage(std::cout, 0);
    }
    if (argc >= 2 && (std::string(argv[1]) == "--version" || std::string(argv[1]) == "-V")) {
      std::cout << ckgit::versionLine("ck-pagesd");
      return 0;
    }
    if (argc < 2) return usage(std::cerr, 2);
    const std::string command = argv[1];
    if (command != "serve" && command != "check") return usage(std::cerr, 2);
    std::filesystem::path config_path;
    for (int i = 2; i < argc; ++i) {
      const std::string option = argv[i];
      if (option == "--config") {
        if (++i >= argc) throw std::runtime_error("--config requires a value");
        config_path = argv[i];
      } else {
        throw std::runtime_error("unknown " + command + " option: " + option);
      }
    }
    if (config_path.empty()) {
      std::cerr << "ck-pagesd: " << command << " requires --config FILE\n";
      return usage(std::cerr, 2);
    }
    return command == "check" ? check(config_path) : serve(config_path);
  } catch (const std::exception& error) {
    std::cerr << "ck-pagesd: " << error.what() << "\n";
    return 2;
  }
}
