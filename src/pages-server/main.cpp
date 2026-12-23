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
#include <atomic>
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
#include <thread>
#include <unistd.h>
#include <vector>

#include "ckgit/cli_help.hpp"
#include "ckgit/descriptors.hpp"
#include "ckgit/http_connection.hpp"
#include "ckgit/http_guard.hpp"
#include "ckgit/http_request.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/runtime_status.hpp"
#include "ckgit/server_config.hpp"
#include "ckgit/validation.hpp"

namespace {

// Lock-free, so safe to set from the signal handler.
std::atomic<bool> g_stop{false};
void onStop(int) { g_stop = true; }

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
bool readHeaders(ckgit::HttpConnection& connection, std::string* buffer, std::string* request_out,
                 std::chrono::seconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    const std::size_t end = buffer->find("\r\n\r\n");
    if (end != std::string::npos) {
      *request_out = buffer->substr(0, end + 4);
      buffer->erase(0, end + 4);
      return true;
    }
    if (buffer->size() >= kMaximumRequestBytes) return false;
    if (!connection.receive(buffer, kMaximumRequestBytes - buffer->size(), deadline)) return false;
  }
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

bool sendResponse(ckgit::HttpConnection& connection, int status, std::string_view reason, std::string_view content_type,
                  std::string_view body, bool head_only, std::string_view extra_headers = {},
                  bool keep_alive = false) {
  const std::string headers =
      responseHeaders(status, reason, content_type, body.size(), {}, "no-cache", extra_headers, keep_alive);
  connection.allow(ckgit::httpAnswerLimit(body.size()));
  if (!connection.send(headers)) return false;
  return head_only || connection.send(body);
}

bool sendError(ckgit::HttpConnection& connection, int status, std::string_view reason, bool head_only,
               std::string_view extra_headers = {}, bool keep_alive = false) {
  const std::string body = "<!doctype html><meta charset=utf-8><title>" + std::to_string(status) +
                           "</title><p>" + std::string(reason) + "</p>\n";
  return sendResponse(connection, status, reason, "text/html; charset=utf-8", body, head_only, extra_headers, keep_alive);
}

bool sendRedirect(ckgit::HttpConnection& connection, std::string_view location, bool head_only, bool keep_alive) {
  const std::string body = "<!doctype html><meta charset=utf-8><title>308</title><p>Permanent Redirect</p>\n";
  return sendResponse(connection, 308, "Permanent Redirect", "text/html; charset=utf-8", body, head_only,
                      "Location: " + std::string(location) + "\r\n", keep_alive);
}

bool sendCustomNotFound(ckgit::HttpConnection& connection, const std::filesystem::path& pages_root, std::string_view project,
                        bool head_only, bool keep_alive, bool* headers_sent_out) {
  bool served = false;
  bool write_ok = true;
  const bool streamed = ckgit::streamCurrentPage(
      pages_root, project, "404.html", 4 * 1024 * 1024,
      [&](const ckgit::PageFileMeta& opened) {
        served = true;
        *headers_sent_out = true;
        connection.allow(ckgit::httpAnswerLimit(opened.size));
        write_ok = connection.send(
            responseHeaders(404, "Not Found", "text/html; charset=utf-8", opened.size, {},
                                "no-cache", {}, keep_alive));
        if (head_only || !write_ok) return false;
        return true;
      },
      [&](std::string_view chunk) {
        write_ok = connection.send(chunk);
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

// Files that ckdocs names after what they contain: another content always has
// another address, so a browser may keep them. Only these; a file that the
// project named itself can change under its name.
bool hasContentName(std::string_view path) {
  const auto inside = [&](std::string_view directory) {
    const auto at = path.find(directory);
    return at != std::string_view::npos && (at == 0 || path[at - 1] == '/') ? path.substr(at + directory.size())
                                                                            : std::string_view{};
  };
  // The parts of the search index lie in a directory named after their digest;
  // index.js beside it says which one is current.
  return !inside("_ckdocs-mermaid/").empty() || inside("_ckdocs-search/").find('/') != std::string_view::npos;
}

// Large files may take hours to a slow reader. They never hold all workers, so
// every site stays reachable meanwhile.
constexpr std::size_t kPagesWorkerCount = 16;
constexpr int kMaximumDownloads = 8;
std::atomic<int> g_downloads{0};

struct Site {
  std::filesystem::path pages_root;
  ckgit::HttpHostPolicy hosts;
  ckgit::RefusedHosts refused_hosts{};
};

void handle(int fd, Site& site) {
  ckgit::HttpConnection connection(fd, g_stop);
  const auto& pages_root = site.pages_root;
  constexpr unsigned kMaxKeepAliveRequests = 64;
  std::string buffer;
  for (unsigned req_num = 0; req_num < kMaxKeepAliveRequests && !g_stop; ++req_num) {
    std::string raw;
    const auto timeout = req_num == 0 ? std::chrono::seconds(5) : std::chrono::seconds(3);
    if (!readHeaders(connection, &buffer, &raw, timeout)) return;
    const std::optional<ckgit::HttpRequest> request =
        ckgit::parseReadOnlyHttpRequest(raw, ckgit::HttpTargetMode::kStaticSite);
    if (!request.has_value()) {
      sendError(connection, 400, "Bad Request", false, {}, false);
      connection.drain();
      return;
    }
    if (request->method == ckgit::HttpMethod::kPost) {
      // Force Connection: close on 405 without reusing the socket so any
      // unread request body cannot desync subsequent keep-alive reads.
      sendError(connection, 405, "Method Not Allowed", false, "Allow: GET, HEAD\r\n", false);
      connection.drain();
      return;
    }
    if (site.hosts.classify(*request) == ckgit::HttpHostKind::kRefused) {
      const std::string message = ckgit::refusedHostMessage(*request, "pages_http_hosts");
      if (site.refused_hosts.firstTime(*request)) {
        std::cerr << "ck-pagesd: warning: refused a request: " + message + "\n" << std::flush;
      }
      sendResponse(connection, 421, "Misdirected Request", "text/plain; charset=utf-8", message + "\n",
                   request->method == ckgit::HttpMethod::kHead);
      return;
    }
    const bool keep_alive =
        (req_num + 1 < kMaxKeepAliveRequests) && !g_stop && ckgit::httpKeepAliveRequested(*request);
    const bool head_only = request->method == ckgit::HttpMethod::kHead;

    std::string_view target = request->target;
    const auto query = target.find_first_of("?#");
    if (query != std::string_view::npos) target = target.substr(0, query);

    const std::optional<std::string> decoded = ckgit::decodeRequestPath(target);
    if (!decoded.has_value() || decoded->empty() || decoded->front() != '/') {
      if (!sendError(connection, 404, "Not Found", head_only, {}, keep_alive) || !keep_alive) return;
      continue;
    }
    std::string_view remainder = std::string_view(*decoded).substr(1);  // drop leading '/'
    const auto slash = remainder.find('/');
    const std::string_view project = remainder.substr(0, slash);
    const std::string_view path = slash == std::string_view::npos ? std::string_view{} : remainder.substr(slash + 1);
    if (!ckgit::isValidProjectName(project)) {
      if (!sendError(connection, 404, "Not Found", head_only, {}, keep_alive) || !keep_alive) return;
      continue;
    }
    // WEB-03: redirect directory paths without a trailing slash so relative
    // assets and links inside index.html resolve against the directory.
    if (slash == std::string_view::npos) {
      bool ok = false;
      if (ckgit::inspectCurrentPage(pages_root, project, "", kMaximumServedBytes).has_value()) {
        ok = sendRedirect(connection, "/" + std::string(project) + "/", head_only, keep_alive);
      } else {
        bool custom_headers_sent = false;
        if (sendCustomNotFound(connection, pages_root, project, head_only, keep_alive, &custom_headers_sent)) {
          ok = true;
        } else if (custom_headers_sent) {
          return;
        } else {
          ok = sendError(connection, 404, "Not Found", head_only, {}, keep_alive);
        }
      }
      if (!ok || !keep_alive) return;
      continue;
    }
    const std::string_view cache_control =
        hasContentName(path) ? "public, max-age=31536000, immutable" : "no-cache";
    // Single open+fstat path: streamCurrentPageRange delivers metadata in `begin`
    // before reading any bytes, allowing 304, 206, 416, and HEAD without wasted I/O.
    bool handled = false;
    bool headers_sent = false;
    bool write_ok = true;
    std::optional<ckgit::HttpWorkerSlot> download;
    // Before the head of an answer with `bytes` of content: whether it may start.
    const auto admit = [&](std::uintmax_t bytes) {
      connection.allow(ckgit::httpAnswerLimit(bytes));
      if (head_only || bytes <= ckgit::kHttpLargeAnswerBytes) return true;
      download.emplace(g_downloads, kMaximumDownloads);
      if (download->taken()) return true;
      headers_sent = true;
      handled = true;
      write_ok = sendError(connection, 503, "Too many downloads are running. Try again shortly.", head_only,
                           "Retry-After: 10\r\n", keep_alive);
      return false;
    };
    const bool streamed = ckgit::streamCurrentPageRange(
        pages_root, project, path, kMaximumServedBytes,
        [&](const ckgit::PageFileMeta& opened, std::uintmax_t* offset, std::uintmax_t* length) {
          connection.allow(ckgit::httpAnswerLimit(0));
          if (!opened.etag.empty() && ckgit::httpEtagMatches(request->if_none_match, opened.etag)) {
            const std::string not_modified = "HTTP/1.1 304 Not Modified\r\nETag: " + opened.etag +
                                             "\r\nX-Content-Type-Options: nosniff"
                                             "\r\nReferrer-Policy: no-referrer"
                                             "\r\nCache-Control: " + std::string(cache_control) +
                                             (keep_alive ? "\r\nConnection: keep-alive\r\nKeep-Alive: timeout=3, max=64\r\n\r\n"
                                                         : "\r\nConnection: close\r\n\r\n");
            write_ok = connection.send(not_modified);
            handled = true;
            return false;
          }
          if (!head_only && ckgit::httpRangeApplies(*request, opened.etag)) {
            const auto range = ckgit::parseHttpByteRange(request->range, opened.size);
            if (range.has_value()) {
              if (!range->satisfiable) {
                headers_sent = true;
                handled = true;
                write_ok = sendError(
                    connection, 416, "Range Not Satisfiable", head_only,
                    "Accept-Ranges: bytes\r\nContent-Range: bytes */" + std::to_string(opened.size) + "\r\n",
                    keep_alive);
                return false;
              }
              *offset = range->start;
              *length = range->end - range->start + 1;
              if (!admit(*length)) return false;
              headers_sent = true;
              const std::string extra = "Accept-Ranges: bytes\r\nContent-Range: bytes " +
                                        std::to_string(range->start) + "-" + std::to_string(range->end) + "/" +
                                        std::to_string(opened.size) + "\r\n";
              write_ok = connection.send(
                  responseHeaders(206, "Partial Content", opened.content_type, *length, opened.etag,
                                      cache_control, extra, keep_alive));
              if (!write_ok) {
                handled = true;
                return false;
              }
              return true;
            }
          }
          if (!admit(opened.size)) return false;
          headers_sent = true;
          write_ok = connection.send(
              responseHeaders(200, "OK", opened.content_type, opened.size, opened.etag, cache_control,
                                  "Accept-Ranges: bytes\r\n", keep_alive));
          if (head_only || !write_ok) {
            handled = true;
            return false;
          }
          return true;
        },
        [&](std::string_view chunk) {
          write_ok = connection.send(chunk);
          return write_ok;
        });
    if (!write_ok) return;
    if (headers_sent && !handled && !streamed) return;  // mid-stream read error: drop connection
    if (!streamed && !handled && !headers_sent) {
      bool ok = false;
      if (!path.empty() && path.back() != '/' &&
          ckgit::inspectCurrentPage(pages_root, project, std::string(path) + "/", kMaximumServedBytes).has_value()) {
        ok = sendRedirect(connection, std::string(target) + "/", head_only, keep_alive);
      } else {
        bool custom_headers_sent = false;
        if (sendCustomNotFound(connection, pages_root, project, head_only, keep_alive, &custom_headers_sent)) {
          ok = true;
        } else if (custom_headers_sent) {
          return;
        } else {
          ok = sendError(connection, 404, "Not Found", head_only, {}, keep_alive);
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

  const int listener = ckgit::openSocket(AF_INET, SOCK_STREAM);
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
  bool failed = false;
  while (!g_stop) {
    pollfd pending{listener, POLLIN, 0};
    if (::poll(&pending, 1, 250) <= 0) continue;
    int client = -1;
    try {
      client = ckgit::acceptHttpClient(listener);
    } catch (const std::exception& error) {
      std::cerr << "ck-pagesd: " + std::string(error.what()) + "\n" << std::flush;
      failed = true;  // the service manager starts the service again
      break;
    }
    if (client < 0) continue;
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
  return failed ? 1 : 0;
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
