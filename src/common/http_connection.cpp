// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#include "ckgit/http_connection.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <stdexcept>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace ckgit {
namespace {
// Shutdown is noticed within this time.
constexpr std::chrono::milliseconds kPollStep{250};
constexpr std::size_t kStreamBlockBytes = 64 * 1024;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;  // the servers ignore SIGPIPE
#endif
}  // namespace

int acceptHttpClient(int listener) {
  const int client = ::accept(listener, nullptr, nullptr);
  if (client >= 0) {
    static_cast<void>(::fcntl(client, F_SETFD, FD_CLOEXEC));
    return client;
  }
  const int error = errno;
  if (error == EBADF || error == EINVAL || error == ENOTSOCK || error == EFAULT) {
    throw std::runtime_error("the listening socket failed: " + std::string(std::strerror(error)));
  }
  // The waiting client keeps the socket readable, so without a pause a full
  // descriptor table would keep a processor busy.
  if (error != EINTR && error != ECONNABORTED && error != EAGAIN && error != EWOULDBLOCK) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return -1;
}

std::chrono::seconds httpAnswerLimit(std::uint64_t bytes) {
  if (bytes > kHttpLargeAnswerBytes) return kHttpDownloadLimit;
  constexpr std::uint64_t kSlowestBytesPerSecond = 4096;
  return kHttpIdleLimit + std::chrono::seconds(bytes / kSlowestBytesPerSecond);
}

HttpConnection::HttpConnection(int descriptor, const std::atomic<bool>& stopping, std::chrono::milliseconds idle_limit)
    : descriptor_(descriptor), stopping_(stopping), idle_limit_(idle_limit), deadline_(Clock::now() + kHttpIdleLimit) {
  // The descriptor itself has to be nonblocking: the per-call flag is ignored
  // by send() on macOS, and one blocked send() would outlast every limit here.
  const int flags = ::fcntl(descriptor_, F_GETFL);
  if (flags < 0 || ::fcntl(descriptor_, F_SETFL, flags | O_NONBLOCK) != 0) failed_ = true;
  // A socket counts as writable once about a third of its send buffer is free.
  // Left alone the buffer grows to megabytes, and a slow client that reads all
  // the time would still look idle for minutes.
  const int send_buffer = 128 * 1024;
  static_cast<void>(::setsockopt(descriptor_, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer)));
}

bool HttpConnection::wait(short events, Clock::time_point deadline) {
  while (!stopping_.load(std::memory_order_relaxed)) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    if (left.count() <= 0) return false;
    pollfd ready{descriptor_, events, 0};
    const int count = ::poll(&ready, 1, static_cast<int>(std::min(left, kPollStep).count()));
    if (count > 0) return (ready.revents & events) != 0;
    if (count < 0 && errno != EINTR) return false;
  }
  return false;
}

bool HttpConnection::receive(std::string* buffer, std::size_t limit, Clock::time_point deadline) {
  std::array<char, 4096> chunk{};
  while (!failed_ && wait(POLLIN, deadline)) {
    const auto count = ::recv(descriptor_, chunk.data(), std::min(limit, chunk.size()), 0);
    if (count > 0) {
      buffer->append(chunk.data(), static_cast<std::size_t>(count));
      return true;
    }
    if (count == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) return false;
  }
  return false;
}

bool HttpConnection::send(std::string_view bytes) {
  auto idle_deadline = Clock::now() + idle_limit_;
  while (!failed_ && !bytes.empty()) {
    const auto count = ::send(descriptor_, bytes.data(), bytes.size(), kSendFlags);
    if (count > 0) {
      bytes.remove_prefix(static_cast<std::size_t>(count));
      idle_deadline = Clock::now() + idle_limit_;
      if (Clock::now() >= deadline_) failed_ = !bytes.empty();
    } else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!wait(POLLOUT, std::min(idle_deadline, deadline_))) failed_ = true;
    } else if (count == 0 || errno != EINTR) {
      failed_ = true;
    }
  }
  return !failed_;
}

bool HttpConnection::abandoned() {
  if (failed_ || stopping_.load(std::memory_order_relaxed)) return true;
  // Closing only the sending side is legal, so the end of the input alone does
  // not mean that nobody is left to read the answer. Asking for POLLOUT tells
  // the two apart: macOS reports a hang-up for either when asked for input, and
  // for neither when asked for nothing.
  pollfd ready{descriptor_, POLLOUT, 0};
  if (::poll(&ready, 1, 0) > 0 && (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) failed_ = true;
  return failed_;
}

void HttpConnection::reset() {
  const linger now{1, 0};
  static_cast<void>(::setsockopt(descriptor_, SOL_SOCKET, SO_LINGER, &now, sizeof(now)));
  failed_ = true;
}

void HttpConnection::drain() {
  if (failed_) return;
  ::shutdown(descriptor_, SHUT_WR);
  std::string discarded;
  const auto deadline = Clock::now() + std::chrono::milliseconds(500);
  for (std::size_t total = 0; total < 256 * 1024 && receive(&discarded, 4096, deadline); discarded.clear()) {
    total += discarded.size();
  }
}

HttpStreamedBody::HttpStreamedBody(HttpConnection& connection, std::string head, bool http10)
    : connection_(connection), head_(std::move(head)), http10_(http10) {}

void HttpStreamedBody::start(bool complete) {
  started_ = true;
  if (complete) head_ += "Content-Length: " + std::to_string(pending_.size()) + "\r\n";
  else if (!http10_) head_ += "Transfer-Encoding: chunked\r\n";
  connection_.send(head_ + "\r\n");
}

void HttpStreamedBody::flush() {
  if (pending_.empty()) return;
  if (http10_) {
    connection_.send(pending_);
  } else {
    std::array<char, 16> size{};
    const auto end = std::to_chars(size.data(), size.data() + size.size(), pending_.size(), 16).ptr;
    pending_.insert(0, std::string(size.data(), end) + "\r\n");
    pending_ += "\r\n";
    connection_.send(pending_);
  }
  pending_.clear();
}

void HttpStreamedBody::write(std::string_view bytes) {
  pending_ += bytes;
  if (pending_.size() < kStreamBlockBytes) return;
  if (!started_) start(false);
  flush();
}

void HttpStreamedBody::finish() {
  if (!started_) {
    start(true);
    connection_.send(pending_);
    pending_.clear();
    return;
  }
  flush();
  if (!http10_) connection_.send("0\r\n\r\n");
}

void HttpStreamedBody::fail() {
  if (started_) connection_.reset();
}

}  // namespace ckgit
