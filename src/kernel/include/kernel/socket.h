#ifndef _KERNEL_SOCKET_H
#define _KERNEL_SOCKET_H

#include <stdint.h>

/*
 * socket.h -- TCP and UDP sockets over IPv4, on top of lwIP's raw API
 * (net/ksock.c).  proc/syscall_socket.c is the BSD call layer; read(), write(),
 * close() and poll() on an FD_KIND_SOCKET descriptor come here directly.
 *
 * Calls return a negative errno on failure.  Those that may wait do so with the
 * network lock released and give up with -EINTR or -ERESTARTSYS when a signal
 * handler is due.  Ports are in host byte order.
 */

typedef struct {
    uint8_t  ip[4];
    uint16_t port;
} ksock_addr_t;

#define KSOCK_NONBLOCK 0x1      /* -EAGAIN rather than waiting */
#define KSOCK_PEEK     0x2      /* leave the data to be read again */

/* A new socket of type SOCK_STREAM or SOCK_DGRAM.  Returns its id. */
int  ksock_open(int type);
int  ksock_type(int id);

int  ksock_bind(int id, const ksock_addr_t *a);
int  ksock_listen(int id);
/* Returns the new connection's id. */
int  ksock_accept(int id, int flags);
int  ksock_connect(int id, const ksock_addr_t *a, int flags);

/* `to` is for datagrams and may be NULL on a connected socket. */
long ksock_send(int id, const void *buf, uint32_t len, const ksock_addr_t *to, int flags);
/* 0 at the end of a stream.  `from` may be NULL. */
long ksock_recv(int id, void *buf, uint32_t len, ksock_addr_t *from, int flags);

/* Readiness, as poll(2) event bits (FD_POLL* in kernel/fd.h). */
int  ksock_poll(int id);

/* `how` as shutdown(2): 0 = reading, 1 = writing, 2 = both. */
int  ksock_shutdown(int id, int how);
int  ksock_close(int id);

/* The socket's own address, or its peer's. */
int  ksock_name(int id, int peer, ksock_addr_t *out);
/* SO_ERROR: the pending errno, which this clears. */
int  ksock_take_error(int id);
int  ksock_is_listening(int id);
int  ksock_set_nodelay(int id, int on);
int  ksock_set_keepalive(int id, int on);
/* Limit on waiting to receive, or to send and connect.  0 = none. */
int  ksock_set_timeout(int id, int sending, uint32_t ticks);

#endif /* _KERNEL_SOCKET_H */
