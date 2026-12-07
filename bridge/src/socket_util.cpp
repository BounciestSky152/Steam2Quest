// SPDX-License-Identifier: GPL-3.0-or-later
#include "socket_util.hpp"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include <cstddef>

namespace s2q {
namespace detail {

std::string ErrnoString(const char *what) {
    return std::string(what) + ": " + strerror(errno);
}

bool MakeAddress(const std::string &path, sockaddr_un *addr, socklen_t *len,
                 std::string *error) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (path.empty()) {
        if (error) *error = "empty socket path";
        return false;
    }
    const bool abstract = path[0] == '@';
    // Abstract names have no trailing NUL; filesystem paths need one.
    const size_t max = sizeof(addr->sun_path) - (abstract ? 0 : 1);
    if (path.size() > max) {
        if (error) *error = "socket path too long: " + path;
        return false;
    }
    memcpy(addr->sun_path, path.data(), path.size());
    if (abstract) addr->sun_path[0] = '\0';
    *len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() +
                                  (abstract ? 0 : 1));
    return true;
}

bool SendMessage(int fd, const s2q_msg &msg, int pass_fd, bool block) {
    iovec iov{};
    iov.iov_base = const_cast<s2q_msg *>(&msg);
    iov.iov_len = sizeof(msg);

    msghdr hdr{};
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;

    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
    if (pass_fd >= 0) {
        memset(control, 0, sizeof(control));
        hdr.msg_control = control;
        hdr.msg_controllen = sizeof(control);
        cmsghdr *c = CMSG_FIRSTHDR(&hdr);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
    }

    int flags = MSG_NOSIGNAL | (block ? 0 : MSG_DONTWAIT);
    for (;;) {
        ssize_t n = sendmsg(fd, &hdr, flags);
        if (n == static_cast<ssize_t>(sizeof(msg))) return true;
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
}

int ReceiveMessage(int fd, s2q_msg *msg, int *received_fd) {
    if (received_fd) *received_fd = -1;
    iovec iov{};
    iov.iov_base = msg;
    iov.iov_len = sizeof(*msg);

    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4)];
    msghdr hdr{};
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    hdr.msg_control = control;
    hdr.msg_controllen = sizeof(control);

    ssize_t n;
    do {
        n = recvmsg(fd, &hdr, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n == 0) return 0;
    if (n < 0) return -1;

    // Collect any passed descriptors; keep the first, close the rest.
    for (cmsghdr *c = CMSG_FIRSTHDR(&hdr); c; c = CMSG_NXTHDR(&hdr, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; i++) {
            int got;
            memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
            if (received_fd && *received_fd < 0) {
                *received_fd = got;
            } else {
                close(got);
            }
        }
    }
    if ((hdr.msg_flags & MSG_TRUNC) || n != static_cast<ssize_t>(sizeof(*msg))) {
        if (received_fd && *received_fd >= 0) {
            close(*received_fd);
            *received_fd = -1;
        }
        errno = EPROTO;
        return -1;
    }
    return 1;
}

}  // namespace detail
}  // namespace s2q
