// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// One accepted connection of an HTTP server (POSIX), and how long an answer
// may take. ck-git-hostingd and ck-pagesd share it so that both keep a slow
// reader who makes progress and drop one who has stopped.

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ckgit {

// A client that takes no byte for this long is gone.
inline constexpr std::chrono::seconds kHttpIdleLimit{30};
// Answers above this size are downloads: they may take hours, and a server
// limits how many run at once.
inline constexpr std::uint64_t kHttpLargeAnswerBytes = 4 * 1024 * 1024;
inline constexpr std::chrono::hours kHttpDownloadLimit{4};
// How long sending an answer may take in all. A page gets the time a very slow
// line needs, so that nobody can hold a worker for long by reading one byte
// now and then.
std::chrono::seconds httpAnswerLimit(std::uint64_t bytes);

// Takes the next client of a listening socket that poll() reported. -1 when
// there is none after all: it has gone again, or the system is short of
// descriptors or memory. That passes, so the call only waits a moment and the
// server goes on. Throws when the socket itself can no longer be used.
int acceptHttpClient(int listener);

// One of the workers that long answers of one kind may hold, so that slow
// readers of large files cannot keep a server from answering everybody else.
class HttpWorkerSlot {
 public:
  HttpWorkerSlot(std::atomic<int>& active, int maximum) : active_(active), taken_(active.fetch_add(1) < maximum) {
    if (!taken_) active_.fetch_sub(1);
  }
  ~HttpWorkerSlot() {
    if (taken_) active_.fetch_sub(1);
  }
  HttpWorkerSlot(const HttpWorkerSlot&) = delete;
  HttpWorkerSlot& operator=(const HttpWorkerSlot&) = delete;
  bool taken() const { return taken_; }

 private:
  std::atomic<int>& active_;
  const bool taken_;
};

class HttpConnection {
 public:
  using Clock = std::chrono::steady_clock;
  // Uses the descriptor, which stays the caller's to close, and makes it
  // nonblocking. `stopping` ends every wait early. All waits keep to `limits`,
  // which only a test changes.
  HttpConnection(int descriptor, const std::atomic<bool>& stopping, std::chrono::milliseconds idle_limit = kHttpIdleLimit);

  // Waits for input until `deadline` and appends up to `limit` bytes. False at
  // the end of the input, after an error, or when the time is over.
  bool receive(std::string* buffer, std::size_t limit, Clock::time_point deadline);

  // Starts an answer: everything sent from now on has `limit` to arrive.
  void allow(std::chrono::seconds limit) { deadline_ = Clock::now() + limit; }
  // Sends all bytes. False once the client has gone or was too slow; every
  // later call then fails at once.
  bool send(std::string_view bytes);
  bool failed() const { return failed_; }
  // Whether the client has closed the connection, as far as can be told
  // without sending. For the time while an answer is still being prepared.
  bool abandoned();
  // Ends an incomplete answer so that it cannot be taken for a complete one:
  // the connection is reset when the descriptor is closed.
  void reset();
  // Before closing with input still unread, as after a refused request:
  // discards it for a moment, or the system would drop the answer.
  void drain();

 private:
  bool wait(short events, Clock::time_point deadline);

  int descriptor_;
  const std::atomic<bool>& stopping_;
  std::chrono::milliseconds idle_limit_;
  Clock::time_point deadline_;
  bool failed_ = false;
};

// The body of an answer whose length is known only at its end. It is sent in
// chunks; for an HTTP/1.0 client the end of the connection is the end of the
// body. Up to 64 KiB are held back before anything is sent: a source that
// fails at once can still be answered with an error page, and a short answer
// gets its length.
class HttpStreamedBody {
 public:
  // `head` is the status line and all headers except the length and the final
  // empty line.
  HttpStreamedBody(HttpConnection& connection, std::string head, bool http10);
  void write(std::string_view bytes);
  // Completes the answer, or makes an incomplete one recognizable.
  void finish();
  void fail();
  // Nothing was sent yet; another answer can take the place of this one.
  bool untouched() const { return !started_; }

 private:
  void start(bool complete);
  void flush();

  HttpConnection& connection_;
  std::string head_;
  bool http10_;
  bool started_ = false;
  std::string pending_;
};

}  // namespace ckgit
