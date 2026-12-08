/*
 * Lightweight socket compatibility layer so TCP code stays platform-neutral.
 * POSIX sockets on Linux (and MSYS2's MSYS environment); Winsock on native
 * Windows (MinGW). Everything platform-specific — init, shutdown, close,
 * invalid-fd test, read/write — lives here, NOT scattered through debug.c.
 */
#ifndef DAVM_SOCKET_COMPAT_H
#define DAVM_SOCKET_COMPAT_H

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET

static inline int sock_init(void)
{
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0 ? 0 : -1;
}
static inline int sock_is_invalid(sock_t fd) { return fd == INVALID_SOCKET; }
static inline int sock_close(sock_t fd)      { return closesocket(fd); }
#define sock_read(fd, buf, n)   recv((fd), (char *)(buf), (int)(n), 0)
#define sock_write(fd, buf, n)  send((fd), (const char *)(buf), (int)(n), 0)

#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

typedef int sock_t;
#define SOCK_INVALID (-1)

static inline int sock_init(void)              { return 0; }
static inline int sock_is_invalid(sock_t fd)   { return fd < 0; }
static inline int sock_close(sock_t fd)        { return close(fd); }
#define sock_read(fd, buf, n)   read((fd), (buf), (n))
#define sock_write(fd, buf, n)  write((fd), (buf), (n))

#include <sys/select.h>

#endif

/* Wait up to timeout_ms for a byte to be readable. Used while a command is
 * blocked on the VM (a `c` that is still running) but the client may send a
 * pause/halt on the same connection. 1 = readable, 0 = timeout. */
static inline int sock_wait_readable(sock_t fd, int timeout_ms)
{
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(fd, &rf);
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
#ifdef _WIN32
    return select(0, &rf, NULL, NULL, &tv) > 0;
#else
    return select(fd + 1, &rf, NULL, NULL, &tv) > 0;
#endif
}

/* setsockopt's optval is `const void *` on POSIX and `const char *` on Winsock;
 * the cast below satisfies both. */
static inline int sock_set_reuseaddr(sock_t fd)
{
    int one = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
}

/* Non-blocking mode: the UDP send socket must never stall the host thread on a
 * full socket buffer, and the listener thread only reads sockets select() says
 * are ready. */
static inline int sock_set_nonblocking(sock_t fd)
{
#ifdef _WIN32
    u_long one = 1;
    return ioctlsocket(fd, FIONBIO, &one) == 0 ? 0 : -1;
#else
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0 ? 0 : -1;
#endif
}

#endif /* DAVM_SOCKET_COMPAT_H */
