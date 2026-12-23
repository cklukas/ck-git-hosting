// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
#include "ckgit/control_rpc.hpp"
#include "ckgit/descriptors.hpp"
#include "ckgit/validation.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
namespace ckgit {
namespace {
using Deadline = std::chrono::steady_clock::time_point;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

void waitForSocket(int descriptor, short events, Deadline deadline) {
  while (true) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) {
      throw std::runtime_error("control request timed out");
    }
    pollfd state{descriptor, events, 0};
    const int ready = poll(&state, 1, static_cast<int>(std::min<std::int64_t>(
        remaining, std::numeric_limits<int>::max())));
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    if (ready < 0) {
      throw std::runtime_error("could not wait for control socket");
    }
    if (ready != 0) {
      return;
    }
  }
}

void sendAll(int descriptor, std::string_view message, Deadline deadline) {
  std::size_t offset = 0;
  while (offset < message.size()) {
    waitForSocket(descriptor, POLLOUT, deadline);
    const ssize_t sent = send(descriptor, message.data() + offset, message.size() - offset,
                              kSendFlags);
    if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue;
    }
    if (sent <= 0) {
      throw std::runtime_error("could not write control request: " +
                               std::string(std::strerror(errno)));
    }
    offset += static_cast<std::size_t>(sent);
  }
}

}
std::string readControlRequest(int descriptor, std::chrono::milliseconds limit) {
  const Deadline deadline = std::chrono::steady_clock::now() + limit;
  std::array<char, kMaximumControlRequestBytes> buffer{};
  std::string request;
  for (;;) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    pollfd state{descriptor, POLLIN, 0};
    // What has arrived is read even when the time is up.
    const int ready = poll(&state, 1, static_cast<int>(std::max<std::int64_t>(remaining.count(), 0)));
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) throw std::runtime_error("could not wait for a control request: " + std::string(std::strerror(errno)));
    if (ready == 0) {
      throw ControlRequestLate("a control request did not arrive in time (" + std::to_string(request.size()) +
                               " bytes of it did)");
    }
    const ssize_t received = recv(descriptor, buffer.data(), buffer.size(), 0);
    if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (received < 0) throw std::runtime_error("could not read control request: " + std::string(std::strerror(errno)));
    if (received == 0) return request;
    if (request.size() + static_cast<std::size_t>(received) > kMaximumControlRequestBytes) {
      throw std::runtime_error("control request exceeds limit");
    }
    request.append(buffer.data(), static_cast<std::size_t>(received));
  }
}

bool forwardControlRpc(const std::filesystem::path& socket_path,
                       std::string_view client_id,
                       std::string_view operation,
                       const std::vector<std::string>& arguments,
                       std::string* response,
                       std::chrono::milliseconds timeout) {
  if (timeout <= std::chrono::milliseconds::zero()) {
    throw std::invalid_argument("control timeout must be positive");
  }
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  if (!isValidClientId(client_id) || !isValidControlOperation(operation, arguments)) {
    throw std::invalid_argument("invalid control operation or argument");
  }
  const std::string path = socket_path.string();
  sockaddr_un address{};
  if (path.empty() || path.size() >= sizeof(address.sun_path)) {
    throw std::invalid_argument("invalid control socket path");
  }

  const int descriptor = openSocket(AF_UNIX, SOCK_STREAM);
  if (descriptor < 0) {
    throw std::runtime_error("could not create control socket: " +
                             std::string(std::strerror(errno)));
  }
  bool closed = false;
  try {
    if (fcntl(descriptor, F_SETFL, O_NONBLOCK) != 0) {
      throw std::runtime_error("could not configure control socket");
    }
#ifdef SO_NOSIGPIPE
    const int no_sigpipe = 1;
    if (setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) != 0) {
      throw std::runtime_error("could not disable SIGPIPE on control socket");
    }
#endif
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.data(), path.size());
    while (true) {
      if (connect(descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        break;
      }
      const int error_number = errno;
      if (error_number == EINTR) {
        if (std::chrono::steady_clock::now() >= deadline) {
          throw std::runtime_error("control request timed out");
        }
        continue;
      }
      if (error_number == EAGAIN) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining <= std::chrono::milliseconds::zero()) {
          throw std::runtime_error("control request timed out");
        }
        std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(10)));
        continue;
      }
      if (error_number == EINPROGRESS) {
        waitForSocket(descriptor, POLLOUT, deadline);
        int socket_error = 0;
        socklen_t error_size = sizeof(socket_error);
        if (getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) != 0 ||
            socket_error != 0) {
          throw std::runtime_error("could not connect to control socket");
        }
        break;
      }
      throw std::runtime_error("could not connect to control socket: " +
                               std::string(std::strerror(error_number)));
    }
    std::string request = "CKGIT-CONTROL/1 " + std::string(client_id) + " " +
                          std::string(operation);
    for (const auto& argument : arguments) {
      request += ' ';
      request += argument;
    }
    request += '\n';
    if (request.size() > kMaximumControlRequestBytes) {
      throw std::invalid_argument("control request exceeds its size limit");
    }
    sendAll(descriptor, request, deadline);
    if (shutdown(descriptor, SHUT_WR) != 0) {
      throw std::runtime_error("could not finish control request: " +
                               std::string(std::strerror(errno)));
    }
    std::array<char, 4096> buffer{};
    std::string reply;
    while (true) {
      waitForSocket(descriptor, POLLIN, deadline);
      const ssize_t received = recv(descriptor, buffer.data(), buffer.size(), 0);
      if (received == 0) {
        break;
      }
      if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
        continue;
      }
      if (received < 0) {
        throw std::runtime_error("could not read control response: " +
                                 std::string(std::strerror(errno)));
      }
      if (reply.size() + static_cast<std::size_t>(received) > kMaximumControlResponseBytes) {
        throw std::runtime_error("control response exceeds its size limit");
      }
      reply.append(buffer.data(), static_cast<std::size_t>(received));
    }
    close(descriptor);
    closed = true;
    if (reply.empty() || reply.back() != '\n' || reply.find('\r') != std::string::npos ||
        reply.find('\0') != std::string::npos) {
      throw std::runtime_error("control response has invalid framing");
    }
    for (const unsigned char character : reply) {
      if (character != '\n' && (character < 0x20 || character > 0x7e)) {
        throw std::runtime_error("control response contains unsafe text");
      }
    }
    if (response != nullptr) {
      *response = std::move(reply);
    }
    const std::string& verified_response = response == nullptr ? reply : *response;
    return verified_response == "ok\n" || verified_response.rfind("ok ", 0) == 0;
  } catch (...) {
    if (!closed) {
      close(descriptor);
    }
    throw;
  }
}

}
