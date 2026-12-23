// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#ifndef _WIN32

#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace ckgit {

// Pipes and sockets that no program started by this process receives.
//
// Several threads start programs at any time. A descriptor that is created
// first and marked close-on-exec in a second step reaches a program that
// another thread starts in between, and whoever then waits for the end of that
// pipe or connection waits for that program as well, for a push that takes
// hours for instance. Linux creates a descriptor with its mark. macOS has no
// call for that; there the gap is closed from the other side: every program is
// started without the descriptors it was not given (process.cpp, ci_step.cpp).
//
// Each returns -1, or false, with errno set when it fails.

namespace descriptor_internal {
inline int marked(int descriptor) {
  if (descriptor >= 0 && ::fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0) {
    const int reason = errno;
    ::close(descriptor);
    errno = reason;
    return -1;
  }
  return descriptor;
}

inline bool markedPair(int (&ends)[2]) {
  if (::fcntl(ends[0], F_SETFD, FD_CLOEXEC) == 0 && ::fcntl(ends[1], F_SETFD, FD_CLOEXEC) == 0) return true;
  const int reason = errno;
  for (int& end : ends) {
    ::close(end);
    end = -1;
  }
  errno = reason;
  return false;
}
}  // namespace descriptor_internal

inline int openSocket(int domain, int type, int protocol = 0) {
#ifdef __linux__
  return ::socket(domain, type | SOCK_CLOEXEC, protocol);
#else
  return descriptor_internal::marked(::socket(domain, type, protocol));
#endif
}

inline int acceptConnection(int listener) {
#ifdef __linux__
  return ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
#else
  return descriptor_internal::marked(::accept(listener, nullptr, nullptr));
#endif
}

// ends[0] is read from, ends[1] written to.
inline bool openPipe(int (&ends)[2]) {
#ifdef __linux__
  return ::pipe2(ends, O_CLOEXEC) == 0;
#else
  return ::pipe(ends) == 0 && descriptor_internal::markedPair(ends);
#endif
}

inline bool openSocketPair(int (&ends)[2]) {
#ifdef __linux__
  return ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0;
#else
  return ::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0 && descriptor_internal::markedPair(ends);
#endif
}

}  // namespace ckgit

#endif
