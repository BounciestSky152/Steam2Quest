// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <sys/socket.h>
#include <sys/un.h>

#include <string>

#include "s2q/bridge.h"

namespace s2q {
namespace detail {

// Fills a sockaddr_un. A leading '@' selects the abstract namespace.
bool MakeAddress(const std::string &path, sockaddr_un *addr, socklen_t *len,
                 std::string *error);

// Sends one message, optionally with a file descriptor attached.
bool SendMessage(int fd, const s2q_msg &msg, int pass_fd = -1, bool block = true);

// Receives one message. Returns 1 on success, 0 if the peer closed the
// connection, -1 on error or EAGAIN (check errno). *received_fd is set to an
// attached descriptor (close-on-exec) or -1.
int ReceiveMessage(int fd, s2q_msg *msg, int *received_fd);

std::string ErrnoString(const char *what);

}  // namespace detail
}  // namespace s2q
