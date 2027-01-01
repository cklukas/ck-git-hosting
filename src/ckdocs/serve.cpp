// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "serve.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <iostream>
#include <list>
#include <map>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "ckgit/docs_files.hpp"
#include "ckgit/docs_paths.hpp"
#include "ckgit/docs_site.hpp"
#include "ckgit/hash.hpp"
#include "ckgit/http_request.hpp"
#include "ckgit/pages_store.hpp"
#include "ckgit/path_utf8.hpp"
#include "ckgit/socket.hpp"
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

// A small static file server for the loopback interface. It is deliberately
// independent of ck-pagesd's own accept loop (which carries systemd,
// ServerConfig and runtime-recording concerns that do not apply to an
// ephemeral preview); it shares only the two pieces that make the two behave
// identically to a reader -- the HTTP request parser
// (ckgit::parseReadOnlyHttpRequest) and the traversal-safe file resolution
// (ckgit::readSiteFile / ckgit::decodeRequestPath).

namespace ckdocs {
namespace {

namespace fs = std::filesystem;
namespace net = ckgit::net;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaximumRequestBytes = 16 * 1024;
constexpr std::size_t kMaximumServedFileBytes = static_cast<std::size_t>(1) << 30;  // matches kMaximumPagesFileBytes
constexpr std::size_t kMaximumConnections = 256;
constexpr std::size_t kMaximumLivePages = 64;
constexpr std::size_t kMaximumListedChanges = 512;
constexpr std::size_t kMaximumUnreadEventBytes = 256 * 1024;  // of a page that stopped reading its events
constexpr auto kRequestDeadline = std::chrono::seconds(10);    // for a whole request to arrive
constexpr auto kResponseDeadline = std::chrono::seconds(30);   // without any progress
constexpr auto kHeartbeat = std::chrono::seconds(15);
// The path the live-update channel answers on. A site cannot have a file
// there: ckdocs never writes a dot-name, and a page or asset named so would
// need a `__ckdocs` directory, which is reserved.
constexpr std::string_view kLiveEventsPath = "/__ckdocs/events";

std::string jsonString(std::string_view value) {
  std::string out = "\"";
  for (const unsigned char byte : value) {
    switch (byte) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (byte < 0x20) {
          constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out += kHex[byte >> 4];
          out += kHex[byte & 0x0f];
        } else {
          out += static_cast<char>(byte);
        }
    }
  }
  return out + "\"";
}

// ---- live updates ------------------------------------------------------------
//
// While serve watches, every page it sends carries a small script that opens
// a Server-Sent Events stream on kLiveEventsPath. After each rebuild the
// server lists the output files whose bytes changed; the page fetches itself
// again and swaps its head styles and body in place (keeping the scroll
// position) when it is among them, and re-requests just the images and
// stylesheets that changed otherwise. A failed rebuild shows its error over
// the page until the next good one. Nothing of this is written to the built
// site: the script is added to HTML responses on the way out.

std::string liveScript(const std::string& session, std::uint64_t build) {
  // The JSON values are produced here; the page reads them as literals.
  return "<script data-ckdocs-live>(function(){"
         "if(window.__ckdocsLive)return;window.__ckdocsLive=1;"
         "var session=" + jsonString(session) + ",build=" + std::to_string(build) + ",banner=null;"
         R"JS(
function here(){var p=decodeURIComponent(location.pathname);return p.charAt(p.length-1)==='/'?p+'index.html':p}
function pathOf(url){try{return decodeURIComponent(new URL(url,location.href).pathname)}catch(e){return ''}}
function bust(url,n){var u=new URL(url,location.href);u.searchParams.set('ckdocs-live',n);return u.href}
function clearError(){if(banner&&banner.parentNode)banner.parentNode.removeChild(banner);banner=null}
function showError(text){
  clearError();banner=document.createElement('div');banner.setAttribute('role','alert');
  banner.style.cssText='position:fixed;left:1rem;right:1rem;top:1rem;z-index:2147483647;max-height:60vh;overflow:auto;padding:1rem 1.2rem;border-radius:.6rem;border:2px solid #cf222e;background:#fff5f5;color:#3b0a0f;box-shadow:0 .8rem 2rem #0004;font:13px/1.5 ui-monospace,SFMono-Regular,Consolas,monospace;white-space:pre-wrap';
  var close=document.createElement('button');close.type='button';close.textContent='×';close.setAttribute('aria-label','Dismiss');
  close.style.cssText='float:right;border:0;background:none;font-size:1.4rem;line-height:1;cursor:pointer;color:inherit';
  close.onclick=clearError;banner.appendChild(close);
  var title=document.createElement('strong');title.textContent='ckdocs: the rebuild failed; still serving the last good build\n\n';
  banner.appendChild(title);banner.appendChild(document.createTextNode(text));document.body.appendChild(banner);
}
function swap(){
  if(document.querySelector('script[src]')){location.reload();return}
  fetch(location.href,{cache:'no-store'}).then(function(r){if(!r.ok)throw new Error(r.status);return r.text()}).then(function(html){
    var doc=new DOMParser().parseFromString(html,'text/html'),x=window.scrollX,y=window.scrollY;
    if(doc.querySelector('script[src]')){location.reload();return}
    if(window.__ckdocsAbort){try{window.__ckdocsAbort.abort();}catch(e){}}
    window.__ckdocsAbort=window.AbortController?new AbortController():null;
    document.title=doc.title;
    var lang=doc.documentElement.getAttribute('lang');
    if(lang)document.documentElement.setAttribute('lang',lang);else document.documentElement.removeAttribute('lang');
    var dir=doc.documentElement.getAttribute('dir');
    if(dir)document.documentElement.setAttribute('dir',dir);else document.documentElement.removeAttribute('dir');
    var headSel='style,link[rel=stylesheet],link[rel=icon],link[rel=alternate],link[rel=describedby],meta[name]';
    var fresh=doc.head.querySelectorAll(headSel),stale=document.head.querySelectorAll(headSel);
    for(var i=0;i<fresh.length;i++)document.head.appendChild(document.importNode(fresh[i],true));
    for(var j=0;j<stale.length;j++)stale[j].parentNode.removeChild(stale[j]);
    var body=document.importNode(doc.body,true),scripts=body.querySelectorAll('script');
    for(var k=0;k<scripts.length;k++){
      var old=scripts[k];
      if(old.hasAttribute('data-ckdocs-live')){old.parentNode.removeChild(old);continue}
      var run=document.createElement('script');run.textContent=old.textContent;old.parentNode.replaceChild(run,old);
    }
    document.documentElement.replaceChild(body,document.body);
    window.scrollTo(x,y);
  })['catch'](function(){location.reload()});
}
function refresh(changed,n){
  var scripts=document.querySelectorAll('script[src]');
  for(var s=0;s<scripts.length;s++){
    if(changed.indexOf(pathOf(scripts[s].getAttribute('src')))>=0){location.reload();return}
  }
  var nodes=document.querySelectorAll('img[src],link[rel=stylesheet][href],source[srcset]');
  for(var i=0;i<nodes.length;i++){
    var node=nodes[i],attribute=node.tagName==='LINK'?'href':node.tagName==='SOURCE'?'srcset':'src',value=node.getAttribute(attribute);
    if(changed.indexOf(pathOf(value))>=0)node.setAttribute(attribute,bust(value,n));
  }
}
if(!window.EventSource)return;
var source=new EventSource('/__ckdocs/events');
source.addEventListener('hello',function(e){var d=JSON.parse(e.data);if(d.session!==session||d.build!==build)location.reload()});
source.addEventListener('reload',function(e){
  var d=JSON.parse(e.data);build=d.build;clearError();
  if(d.changed==='all'||d.changed.indexOf(here())>=0)swap();else refresh(d.changed,d.build);
});
source.addEventListener('failure',function(e){showError(JSON.parse(e.data).message)});
})();</script>)JS";
}

// Every file of the built site with a hash of its bytes.
std::map<std::string, std::string> snapshotSite(const fs::path& site) {
  std::map<std::string, std::string> files;
  std::error_code error;
  fs::recursive_directory_iterator walk(site, fs::directory_options::skip_permission_denied, error);
  for (; !error && walk != fs::recursive_directory_iterator(); walk.increment(error)) {
    const auto relative = ckgit::docs::treePath(walk->path(), site);
    // What the site does not serve did not change it: the marker, the `.git`
    // of a checkout it was built into.
    if (walk->path().filename().string().starts_with(".")) {
      if (walk->is_directory(error)) walk.disable_recursion_pending();
      continue;
    }
    if (!walk->is_regular_file(error)) continue;
    files.emplace("/" + relative, ckgit::sha256HexOfFile(walk->path()));
  }
  return files;
}

std::string response(int status, std::string_view reason, std::string_view content_type, std::string_view body, bool head_only,
                     std::string_view extra_headers = {}) {
  std::string text = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) + "\r\nContent-Type: " + std::string(content_type) +
                     "\r\nContent-Length: " + std::to_string(body.size()) + std::string(extra_headers) +
                     "\r\nX-Content-Type-Options: nosniff"
                     "\r\nReferrer-Policy: no-referrer"
                     "\r\nCache-Control: no-cache"
                     "\r\nConnection: close\r\n\r\n";
  if (!head_only) text += body;
  return text;
}

std::string errorResponse(int status, std::string_view reason, bool head_only, std::string_view text = {},
                          std::string_view extra_headers = {}) {
  const std::string body = "<!doctype html><meta charset=utf-8><title>" + std::to_string(status) + "</title><p>" +
                           std::string(text.empty() ? reason : text) + "</p>\n";
  return response(status, reason, "text/html; charset=utf-8", body, head_only, extra_headers);
}

// ---- watching --------------------------------------------------------------

struct Stamp {
  bool exists = false;
  std::uintmax_t size = 0;
  fs::file_time_type time{};
  bool operator==(const Stamp&) const = default;
};
using Snapshot = std::map<std::string, Stamp>;

void stamp(Snapshot& snapshot, const fs::path& path) {
  const auto name = ckgit::pathToUtf8(path);
  if (snapshot.count(name) != 0) return;
  std::error_code error;
  Stamp value;
  const auto status = fs::status(path, error);
  if (!error && fs::exists(status)) {
    value.exists = true;
    // A directory counts by the names in it alone: its time changes whenever
    // something hidden or an output is written there.
    if (fs::is_regular_file(status)) {
      value.time = fs::last_write_time(path, error);
      value.size = fs::file_size(path, error);
    }
  }
  snapshot.emplace(name, value);
}

Snapshot look(const WatchSet& watch) {
  Snapshot snapshot;
  for (const auto& file : watch.files) stamp(snapshot, file);
  for (const auto& tree : watch.trees) {
    stamp(snapshot, tree);
    std::error_code error;
    fs::recursive_directory_iterator walk(tree, fs::directory_options::skip_permission_denied, error);
    for (; !error && walk != fs::recursive_directory_iterator(); walk.increment(error)) {
      const fs::path& path = walk->path();
      std::error_code ignored;
      const auto name = path.filename().string();
      const bool hidden = name.empty() || name.front() == '.';
      if (walk->is_directory(ignored)) {
        if (hidden || fs::exists(fs::symlink_status(path / ckgit::kDocsSiteMarker, ignored))) {
          walk.disable_recursion_pending();
          continue;
        }
      } else if (hidden) {
        continue;
      }
      stamp(snapshot, path);
    }
  }
  return snapshot;
}

// ---- the server ------------------------------------------------------------

struct Connection {
  net::Socket socket = net::invalid;
  bool live = false;     // a page's event stream: stays open, and only sends
  bool closing = false;  // close once `out` is sent
  std::string in;
  std::string out;
  std::size_t sent = 0;
  Clock::time_point deadline;
};

class Server {
 public:
  Server(const fs::path& site, unsigned short port, bool watching) : site_(site), watching_(watching) {
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener_ == net::invalid) throw std::runtime_error("could not create the listening socket");
    net::reuse(listener_);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // loopback only: a local preview, never LAN-exposed
    address.sin_port = htons(port);
    if (::bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener_, 64) != 0 ||
        !net::nonblocking(listener_, true)) {
      const int code = net::error();
      net::close(listener_);
      throw std::runtime_error("could not listen on 127.0.0.1:" + std::to_string(port) + ": " + std::system_category().message(code) +
                               " (choose another one with --port)");
    }
    port_ = port;
    sockaddr_in bound{};
    net::Length size = sizeof(bound);
    if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&bound), &size) == 0 && size == sizeof(bound)) port_ = ntohs(bound.sin_port);
    session_ = std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "-" + std::to_string(static_cast<long long>(
#ifdef _WIN32
                   ::_getpid()
#else
                   ::getpid()
#endif
                   ));
    if (watching_) files_ = snapshotSite(site_);
  }
  ~Server() {
    for (auto& connection : connections_) net::close(connection.socket);
    net::close(listener_);
  }
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  unsigned short port() const { return port_; }

  // Waits up to `patience` for the sockets and does what they are ready for.
  // False when the listener is broken.
  bool turn(std::chrono::milliseconds patience) {
    std::vector<net::Poll> waiting{{listener_, POLLIN, 0}};
    for (const auto& connection : connections_) {
      const bool sending = connection.sent < connection.out.size();
      waiting.push_back({connection.socket, static_cast<short>(sending ? POLLOUT : POLLIN), 0});
    }
    const int ready = net::poll(waiting.data(), waiting.size(), static_cast<int>(patience.count()));
    if (ready < 0 && !net::interrupted()) return false;
    const auto now = Clock::now();
    std::size_t index = 1;
    for (auto connection = connections_.begin(); connection != connections_.end(); ++index) {
      const auto events = ready > 0 ? waiting[index].revents : 0;
      bool keep = true;
      try {
        if ((events & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) keep = receive(*connection, now);
        if (keep && connection->sent < connection->out.size()) keep = send(*connection, now);
      } catch (const std::exception&) {
        keep = false;  // a file that became unreadable, say: this one request's problem
      }
      if (keep && !connection->live && now > connection->deadline) keep = false;
      if (keep) {
        ++connection;
      } else {
        net::close(connection->socket);
        connection = connections_.erase(connection);
      }
    }
    if (ready > 0 && (waiting[0].revents & POLLIN) != 0) acceptAll(now);
    return true;
  }

  void heartbeat() { broadcast(": ping\n\n"); }

  void rebuilt() {
    failure_.clear();
    auto files = snapshotSite(site_);
    std::vector<std::string> changed;
    for (const auto& [path, hash] : files) {
      const auto before = files_.find(path);
      if (before == files_.end() || before->second != hash) changed.push_back(path);
    }
    for (const auto& [path, hash] : files_) {
      if (files.count(path) == 0) changed.push_back(path);
    }
    files_ = std::move(files);
    ++build_;
    std::string list = "\"all\"";
    if (changed.size() <= kMaximumListedChanges) {
      list = "[";
      for (std::size_t index = 0; index < changed.size(); ++index) list += (index ? "," : "") + jsonString(changed[index]);
      list += "]";
    }
    broadcast("event: reload\ndata: {\"build\":" + std::to_string(build_) + ",\"changed\":" + list + "}\n\n");
  }

  void failed(const std::string& message) {
    failure_ = message;
    broadcast(failureEvent());
  }

 private:
  std::string failureEvent() const { return "event: failure\ndata: {\"message\":" + jsonString(failure_) + "}\n\n"; }

  void broadcast(const std::string& event) {
    for (auto& connection : connections_) {
      // A page that stopped reading is dropped at the next turn.
      if (!connection.live) continue;
      if (connection.out.size() - connection.sent > kMaximumUnreadEventBytes) connection.closing = true;
      else connection.out += event;
    }
  }

  void acceptAll(Clock::time_point now) {
    for (;;) {
      const net::Socket socket = ::accept(listener_, nullptr, nullptr);
      if (socket == net::invalid) return;  // none left, or one that is gone again
      net::noSigpipe(socket);
      if (!net::nonblocking(socket, true)) {
        net::close(socket);
        continue;
      }
      if (connections_.size() >= kMaximumConnections) {
        // The one that has kept its place longest without finishing makes room.
        auto oldest = connections_.end();
        for (auto connection = connections_.begin(); connection != connections_.end(); ++connection) {
          if (!connection->live && (oldest == connections_.end() || connection->deadline < oldest->deadline)) oldest = connection;
        }
        if (oldest == connections_.end()) {
          net::close(socket);
          continue;
        }
        net::close(oldest->socket);
        connections_.erase(oldest);
      }
      Connection connection;
      connection.socket = socket;
      connection.deadline = now + kRequestDeadline;
      connections_.push_back(std::move(connection));
    }
  }

  // False when the connection is over.
  bool receive(Connection& connection, Clock::time_point now) {
    char buffer[4096];
    for (;;) {
      const auto received = net::read(connection.socket, buffer, sizeof(buffer));
      if (received < 0 && net::interrupted()) continue;
      if (received < 0) return net::wouldBlock();
      if (received == 0) return false;
      if (connection.live || connection.closing) continue;  // nothing more is expected
      connection.in.append(buffer, static_cast<std::size_t>(received));
      if (connection.in.find("\r\n\r\n") != std::string::npos) {
        answer(connection);
        connection.deadline = now + kResponseDeadline;
        return true;
      }
      if (connection.in.size() > kMaximumRequestBytes) return false;
    }
  }

  bool send(Connection& connection, Clock::time_point now) {
    while (connection.sent < connection.out.size()) {
      const auto written = net::write(connection.socket, connection.out.data() + connection.sent, connection.out.size() - connection.sent);
      if (written < 0 && net::interrupted()) continue;
      if (written < 0 && net::wouldBlock()) return !(connection.live && connection.closing);
      if (written <= 0) return false;
      connection.sent += static_cast<std::size_t>(written);
      connection.deadline = now + kResponseDeadline;
    }
    connection.out.clear();
    connection.sent = 0;
    return !connection.closing;
  }

  void answer(Connection& connection) {
    connection.closing = true;
    const auto request = ckgit::parseReadOnlyHttpRequest(connection.in, ckgit::HttpTargetMode::kStaticSite);
    if (!request) {
      connection.out = errorResponse(400, "Bad Request", false);
      return;
    }
    const bool head_only = request->method == ckgit::HttpMethod::kHead;
    if (!isPreviewHost(request->host)) {
      connection.out = errorResponse(421, "Misdirected Request", head_only,
                                     "This preview answers to localhost and 127.0.0.1 only, not to the host name of this request.");
      return;
    }
    if (request->method == ckgit::HttpMethod::kPost) {
      connection.out = errorResponse(405, "Method Not Allowed", false, {}, "\r\nAllow: GET, HEAD");
      return;
    }
    std::string_view target = request->target;
    target = target.substr(0, target.find_first_of("?#"));
    if (target == kLiveEventsPath && watching_ && !head_only) {
      if (std::count_if(connections_.begin(), connections_.end(), [](const Connection& other) { return other.live; }) >=
          static_cast<std::ptrdiff_t>(kMaximumLivePages)) {
        connection.out = errorResponse(503, "Service Unavailable", false);
        return;
      }
      connection.live = true;
      connection.closing = false;
      connection.out = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
                       "X-Content-Type-Options: nosniff\r\nConnection: keep-alive\r\n\r\nretry: 1000\n\n"
                       "event: hello\ndata: {\"session\":" + jsonString(session_) + ",\"build\":" + std::to_string(build_) + "}\n\n" +
                       (failure_.empty() ? std::string() : failureEvent());
      return;
    }
    const auto decoded = ckgit::decodeRequestPath(target);
    std::optional<ckgit::PageFile> page;
    // The output may be a checkout: its Git directory is no part of the site.
    if (target != kLiveEventsPath && decoded && !decoded->empty() && decoded->front() == '/' && *decoded != "/" + std::string(ckgit::kDocsSiteMarker) &&
        !ckgit::docsPathIsGitInternal(std::string_view(*decoded).substr(1))) {
      page = ckgit::readSiteFile(site_, std::string_view(*decoded).substr(1), kMaximumServedFileBytes);
    }
    int status = 200;
    std::string_view reason = "OK";
    if (!page) {
      // The site's own page for this, the way ck-pagesd answers.
      status = 404;
      reason = "Not Found";
      page = ckgit::readSiteFile(site_, "404.html", kMaximumServedFileBytes);
      if (!page) {
        connection.out = errorResponse(status, reason, head_only);
        return;
      }
    }
    if (watching_ && page->content_type.starts_with("text/html")) {
      const std::string script = liveScript(session_, build_);
      const auto body_end = page->content.rfind("</body>");
      page->content.insert(body_end == std::string::npos ? page->content.size() : body_end, script);
    }
    connection.out = response(status, reason, page->content_type, page->content, head_only);
  }

  fs::path site_;
  bool watching_;
  net::Socket listener_ = net::invalid;
  unsigned short port_ = 0;
  std::list<Connection> connections_;
  std::string session_;  // tells a page that the server restarted (it reloads then)
  std::uint64_t build_ = 1;
  std::map<std::string, std::string> files_;  // output path ("/x/y.html") -> SHA-256 of its bytes
  std::string failure_;                       // the last rebuild's error, empty after a good one
};

}  // namespace

bool isPreviewHost(std::string_view host) {
  if (host.empty()) return true;
  std::string_view name = host, port;
  if (host.front() == '[') {
    const auto close = host.find(']');
    if (close == std::string_view::npos) return false;
    name = host.substr(0, close + 1);
    port = host.substr(close + 1);
  } else if (const auto colon = host.find(':'); colon != std::string_view::npos) {
    name = host.substr(0, colon);
    port = host.substr(colon);
  }
  if (!port.empty() && (port.front() != ':' || port.size() == 1 || port.size() > 6 ||
                        !std::all_of(port.begin() + 1, port.end(), [](char byte) { return byte >= '0' && byte <= '9'; }))) {
    return false;
  }
  std::string lowered(name);
  for (char& byte : lowered) {
    if (byte >= 'A' && byte <= 'Z') byte = static_cast<char>(byte - 'A' + 'a');
  }
  if (lowered.ends_with('.')) lowered.pop_back();
  return lowered == "127.0.0.1" || lowered == "[::1]" || lowered == "localhost" || lowered.ends_with(".localhost");
}

void serve(const fs::path& site, unsigned short port, const std::function<std::string()>& rebuild, const WatchSet& watch,
           const std::function<bool()>& stop) {
  [[maybe_unused]] net::Runtime network;
#ifndef _WIN32
  // A page that goes away mid-write must not end the server.
  std::signal(SIGPIPE, SIG_IGN);
#endif
  Server server(site, port, static_cast<bool>(rebuild));
  auto interval = std::chrono::milliseconds(100);
  const auto timedLook = [&]() {
    const auto started = Clock::now();
    auto snapshot = look(watch);
    const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    interval = std::clamp(spent * 10, std::chrono::milliseconds(100), std::chrono::milliseconds(2000));
    return snapshot;
  };
  // Looked at before the port is announced: a change made from then on counts.
  Snapshot built;
  if (rebuild) built = timedLook();
  std::cout << "ckdocs: serve ready on " << server.port() << "\n" << std::flush;
  bool settling = false;  // `pending` differs from `built` and waits for a second look to agree
  Snapshot pending;
  auto next_look = Clock::now() + interval;
  auto next_heartbeat = Clock::now() + kHeartbeat;
  while (!stop()) {
    if (!server.turn(std::chrono::milliseconds(rebuild ? 50 : 200))) break;
    if (!rebuild) continue;
    const auto now = Clock::now();
    if (now >= next_heartbeat) {
      next_heartbeat = now + kHeartbeat;
      server.heartbeat();
    }
    if (now < next_look) continue;
    auto seen = timedLook();
    next_look = Clock::now() + interval;
    if (seen == built) {
      settling = false;
    } else if (!settling || pending != seen) {
      settling = true;  // wait for one more look: an editor may still be writing
      pending = std::move(seen);
    } else {
      settling = false;
      const auto started = fs::file_time_type::clock::now();
      const std::string failure = rebuild();
      if (failure.empty()) server.rebuilt();
      else server.failed(failure);
      // The build may have named other files to watch. A new one counts as
      // seen unless it changed since the build began; an old one stays what
      // it was before, so a change made meanwhile is found by the next look.
      auto after = look(watch);
      for (auto& [path, value] : after) {
        const auto before = pending.find(path);
        if (before != pending.end()) value = before->second;
        else if (value.exists && value.time >= started) value = Stamp{};
      }
      for (const auto& [path, value] : pending) {
        if (value.exists && after.count(path) == 0) {
          std::error_code error;
          if (!fs::exists(ckgit::pathFromUtf8(path), error)) after.emplace(path, value);
        }
      }
      built = std::move(after);
      next_look = Clock::now() + interval;
    }
  }
}

}  // namespace ckdocs
