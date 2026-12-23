// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
// How long an answer may take, bodies of unknown length, and partial answers.
#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "ckgit/http_connection.hpp"
#include "ckgit/http_request.hpp"
#include "web_fixture.hpp"

namespace {
using namespace std::chrono_literals;
using ckgit::HttpConnection;
using web_fixture::require;
using Clock = std::chrono::steady_clock;

const std::atomic<bool> kRunning{false};

// The two ends of a real TCP connection; resets do not exist on a socketpair.
struct Pair {
  int server = -1;
  int client = -1;
  Pair() {
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    client = ::socket(AF_INET, SOCK_STREAM, 0);
    const int receive_buffer = 16 * 1024;
    ::setsockopt(client, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    require(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && ::listen(listener, 1) == 0 &&
                ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0 &&
                ::connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "loopback connection");
    server = ::accept(listener, nullptr, nullptr);
    require(server >= 0, "loopback connection is accepted");
    ::close(listener);
    const timeval patience{10, 0};
    ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
  }
  ~Pair() { closeServer(); closeClient(); }
  void closeServer() { if (server >= 0) ::close(server); server = -1; }
  void closeClient() { if (client >= 0) ::close(client); client = -1; }
  // Reads to the end; `clean` tells an orderly end from a reset.
  std::string readAll(bool* clean = nullptr, std::size_t piece = 65536, std::chrono::milliseconds pause = 0ms) {
    std::string all;
    std::string buffer(piece, '\0');
    while (true) {
      const auto count = ::recv(client, buffer.data(), buffer.size(), 0);
      if (count <= 0) {
        if (clean) *clean = count == 0;
        return all;
      }
      all.append(buffer.data(), static_cast<std::size_t>(count));
      std::this_thread::sleep_for(pause);
    }
  }
};

void testTime() {
  require(ckgit::httpAnswerLimit(0) == 30s && ckgit::httpAnswerLimit(4 * 1024 * 1024) > 17min &&
              ckgit::httpAnswerLimit(4 * 1024 * 1024 + 1) == 4h, "the time for an answer grows with its size");
  const std::string body(2 * 1024 * 1024, 'x');
  {
    // A slow reader who makes progress gets everything, however long it takes.
    Pair pair;
    std::string received;
    std::thread reader([&] { received = pair.readAll(nullptr, 16 * 1024, 40ms); });
    HttpConnection connection(pair.server, kRunning, 2s);
    const auto start = Clock::now();
    const bool sent = connection.send(body);
    const auto took = Clock::now() - start;
    pair.closeServer();
    reader.join();
    require(sent && received.size() == body.size(), "a slow reader gets the whole answer");
    require(took > 2s, "the answer took longer than the idle limit");
  }
  {
    // One who has stopped reading is dropped after the idle limit.
    Pair pair;
    HttpConnection connection(pair.server, kRunning, 300ms);
    const auto start = Clock::now();
    require(!connection.send(std::string(16 * 1024 * 1024, 'x')) && connection.failed() && !connection.send("x"),
            "a stalled reader is dropped");
    require(Clock::now() - start < 20s, "a stalled reader is dropped in time");
  }
  {
    // Progress alone does not extend the limit of the whole answer.
    Pair pair;
    std::thread reader([&] { pair.readAll(nullptr, 1024, 50ms); });
    HttpConnection connection(pair.server, kRunning, 60s);
    connection.allow(1s);
    const auto start = Clock::now();
    require(!connection.send(std::string(8 * 1024 * 1024, 'x')), "the whole answer has a limit");
    require(Clock::now() - start < 20s, "the limit of the whole answer is kept");
    connection.reset();
    pair.closeServer();
    reader.join();
  }
  {
    Pair pair;
    HttpConnection connection(pair.server, kRunning);
    std::string input;
    const auto start = Clock::now();
    require(!connection.receive(&input, 100, Clock::now() + 100ms) && Clock::now() - start < 20s, "waiting for input ends");
    require(::send(pair.client, "hello", 5, 0) == 5 && connection.receive(&input, 3, Clock::now() + 5s) && input == "hel" &&
                connection.receive(&input, 100, Clock::now() + 5s) && input == "hello", "input is appended up to the limit");
    require(!connection.abandoned(), "a waiting client is there");
    ::shutdown(pair.client, SHUT_WR);
    require(!connection.receive(&input, 100, Clock::now() + 5s) && !connection.abandoned() && connection.send("answer"),
            "a client that only finished its request still gets the answer");
    const linger now{1, 0};
    ::setsockopt(pair.client, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
    pair.closeClient();
    for (int i = 0; i < 100 && !connection.abandoned(); ++i) std::this_thread::sleep_for(20ms);
    require(connection.abandoned(), "a client that has gone is noticed without sending");
  }
}

// The body behind the header block, with the chunks joined. Empty and not
// complete when the last chunk is missing.
std::string dechunk(const std::string& answer, bool* complete) {
  std::string body;
  std::size_t position = answer.find("\r\n\r\n") + 4;
  *complete = false;
  while (position < answer.size()) {
    const auto line = answer.find("\r\n", position);
    if (line == std::string::npos) return body;
    const auto size = std::stoul(answer.substr(position, line - position), nullptr, 16);
    if (size == 0) {
      *complete = answer.substr(line) == "\r\n\r\n";
      return body;
    }
    body += answer.substr(line + 2, size);
    position = line + 2 + size + 2;
  }
  return body;
}

void testStreamedBody() {
  const auto answer = [](bool http10, std::size_t bytes, bool succeed, bool* clean, bool* untouched) {
    Pair pair;
    std::string received;
    std::thread reader([&] { received = pair.readAll(clean); });
    {
      HttpConnection connection(pair.server, kRunning);
      ckgit::HttpStreamedBody body(connection, "HTTP/1.1 200 OK\r\n", http10);
      for (std::size_t sent = 0; sent < bytes; sent += 1000) body.write(std::string(std::min<std::size_t>(1000, bytes - sent), 'y'));
      *untouched = body.untouched();
      if (succeed) body.finish(); else body.fail();
    }
    pair.closeServer();
    reader.join();
    return received;
  };
  bool clean = false, untouched = false, complete = false;
  auto got = answer(false, 1500, true, &clean, &untouched);
  require(got == "HTTP/1.1 200 OK\r\nContent-Length: 1500\r\n\r\n" + std::string(1500, 'y') && untouched && clean,
          "a short answer gets its length");
  require(answer(false, 1500, false, &clean, &untouched).empty() && untouched, "a failure at the start leaves room for an error page");
  for (const std::size_t bytes : {65536, 1000000}) {
    got = answer(false, bytes, true, &clean, &untouched);
    require(got.find("\r\nTransfer-Encoding: chunked\r\n\r\n") != std::string::npos && dechunk(got, &complete).size() == bytes &&
                complete && clean && !untouched, "a long answer is sent in chunks and ended");
    got = answer(true, bytes, true, &clean, &untouched);
    require(got.find("chunked") == std::string::npos && got.size() == got.find("\r\n\r\n") + 4 + bytes && clean,
            "an HTTP/1.0 answer ends with the connection");
  }
  got = answer(false, 1000000, false, &clean, &untouched);
  dechunk(got, &complete);
  require(!complete, "a failed answer never gets its last chunk");
  answer(true, 1000000, false, &clean, &untouched);
  require(!clean, "a failed HTTP/1.0 answer ends with a reset");
}

void testIfRange() {
  const auto applies = [](const std::string& headers, const std::string& etag) {
    const auto request = ckgit::parseReadOnlyHttpRequest("GET / HTTP/1.1\r\nHost: localhost\r\n" + headers + "\r\n");
    require(request.has_value(), "range request parses: " + headers);
    return ckgit::httpRangeApplies(*request, etag);
  };
  const std::string range = "Range: bytes=5-\r\n";
  require(applies(range, "\"a\"") && applies(range, "") && !applies("If-Range: \"a\"\r\n", "\"a\"") && !applies("", "\"a\""),
          "without If-Range the range counts");
  require(applies(range + "If-Range: \"a\"\r\n", "\"a\""), "the client's part belongs to this file");
  for (const auto& [value, etag] : std::vector<std::pair<std::string, std::string>>{
           {"\"b\"", "\"a\""}, {"W/\"a\"", "\"a\""}, {"W/\"a\"", "W/\"a\""}, {"\"a\"", "W/\"a\""}, {"\"a\"", ""}, {"a", "a"},
           {"\"a\", \"b\"", "\"a\""}, {"Wed, 23 Dec 2026 10:00:00 GMT", "\"a\""}, {"*", "\"a\""}}) {
    require(!applies(range + "If-Range: " + value + "\r\n", etag), "the whole file is sent again for " + value + " and " + etag);
  }
}

}  // namespace

void testHttpConnection() {
  testTime();
  testStreamedBody();
  testIfRange();
}
