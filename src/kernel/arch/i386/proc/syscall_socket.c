/*
 * syscall_socket.c -- the BSD socket calls, by their own Linux i386 numbers and
 * through socketcall(102).  The sockets themselves are in net/ksock.c.
 */
#include <kernel/syscall.h>
#include <kernel/syscall_linux.h>
#include <kernel/fd.h>
#include <kernel/heap.h>
#include <kernel/socket.h>
#include <kernel/task.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>
#include <makar_abi.h>
#include <string.h>

#define EBADF         9
#define ENOMEM       12
#define EACCES       13
#define EFAULT       14
#define EINVAL       22
#define EMFILE       24
#define ENOSYS       38
#define ENOTSOCK     88
#define EMSGSIZE     90
#define ENOPROTOOPT  92
#define EPROTONOSUPPORT 93
#define EOPNOTSUPP   95
#define EAFNOSUPPORT 97
#define EDOM         33

#define IOV_LIMIT   1024u
#define DGRAM_LIMIT 65536u

struct msghdr32 {
    uint32_t name, namelen, iov, iovlen, control, controllen, flags;
};
struct iovec32 { uint32_t base, len; };

static int bad_in(uint32_t p, uint32_t n)  { return !uaccess_ok(p, n, 0); }
static int bad_out(uint32_t p, uint32_t n) { return !uaccess_ok(p, n, 1); }

/* ---- helpers ---------------------------------------------------------------- */

/* The socket behind `fd`, or a negative errno.  `flags` gets KSOCK_* bits. */
static int sock_of(int fd, uint32_t msg_flags, int *flags)
{
    fd_entry_t *e = fd_get(task_current()->fd_table, fd);
    if (!e)
        return -EBADF;
    if (e->kind != FD_KIND_SOCKET)
        return -ENOTSOCK;
    if (flags)
        *flags = (((e->flags & FD_FLAG_NONBLOCK) || (msg_flags & MSG_DONTWAIT))
                      ? KSOCK_NONBLOCK : 0) |
                 ((msg_flags & MSG_PEEK) ? KSOCK_PEEK : 0);
    return e->sock_id;
}

static int addr_in(uint32_t uaddr, uint32_t len, ksock_addr_t *out)
{
    if (len < sizeof(struct sockaddr_in))
        return -EINVAL;
    if (bad_in(uaddr, sizeof(struct sockaddr_in)))
        return -EFAULT;
    const struct sockaddr_in *sa = (const struct sockaddr_in *)(uintptr_t)uaddr;
    if (sa->sin_family != AF_INET)
        return -EAFNOSUPPORT;
    memcpy(out->ip, &sa->sin_addr, 4);
    out->port = (uint16_t)((sa->sin_port << 8) | (sa->sin_port >> 8));
    return 0;
}

/* Linux truncates to the room given and reports the full length. */
static int addr_out(uint32_t uaddr, uint32_t ulen, const ksock_addr_t *a)
{
    if (!uaddr)
        return 0;
    if (bad_out(ulen, 4))
        return -EFAULT;
    uint32_t *len = (uint32_t *)(uintptr_t)ulen;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = (unsigned short)((a->port << 8) | (a->port >> 8));
    memcpy(&sa.sin_addr, a->ip, 4);
    uint32_t n = *len < sizeof(sa) ? *len : sizeof(sa);
    if (bad_out(uaddr, n))
        return -EFAULT;
    memcpy((void *)(uintptr_t)uaddr, &sa, n);
    *len = sizeof(sa);
    return 0;
}

static int install(int sid, uint32_t type_flags)
{
    fd_table_t *tbl = task_current()->fd_table;
    int fd = fd_alloc(tbl);
    if (fd < 0) {
        ksock_close(sid);
        return -EMFILE;
    }
    fd_entry_t *e = tbl->slots[fd];
    memset(e, 0, sizeof(*e));
    e->kind    = FD_KIND_SOCKET;
    e->sock_id = sid;
    e->flags   = (type_flags & SOCK_NONBLOCK) ? FD_FLAG_NONBLOCK : 0u;
    tbl->cloexec[fd] = (type_flags & SOCK_CLOEXEC) ? 1 : 0;
    return fd;
}

/* ---- calls ------------------------------------------------------------------ */

static long do_socket(uint32_t domain, uint32_t type, uint32_t proto)
{
    uint32_t kind = type & 0xFu;
    if (domain != AF_INET)
        return -EAFNOSUPPORT;
    if (!((kind == SOCK_STREAM && (!proto || proto == IPPROTO_TCP)) ||
          (kind == SOCK_DGRAM  && (!proto || proto == IPPROTO_UDP))))
        return -EPROTONOSUPPORT;
    int sid = ksock_open((int)kind);
    return sid < 0 ? sid : install(sid, type);
}

static long do_bind(int fd, uint32_t uaddr, uint32_t len)
{
    ksock_addr_t a;
    int sid = sock_of(fd, 0, NULL);
    int r = sid < 0 ? sid : addr_in(uaddr, len, &a);
    if (r < 0)
        return r;
    if (a.port && a.port < 1024 && task_current()->cred.euid != 0)
        return -EACCES;
    return ksock_bind(sid, &a);
}

static long do_connect(int fd, uint32_t uaddr, uint32_t len)
{
    ksock_addr_t a;
    int flags;
    int sid = sock_of(fd, 0, &flags);
    int r = sid < 0 ? sid : addr_in(uaddr, len, &a);
    return r < 0 ? r : ksock_connect(sid, &a, flags);
}

static long do_accept(int fd, uint32_t uaddr, uint32_t ulen, uint32_t type_flags)
{
    int flags;
    int sid = sock_of(fd, 0, &flags);
    if (sid < 0)
        return sid;
    int nsid = ksock_accept(sid, flags);
    if (nsid < 0)
        return nsid;
    ksock_addr_t peer;
    ksock_name(nsid, 1, &peer);
    int r = addr_out(uaddr, ulen, &peer);
    if (r < 0) {
        ksock_close(nsid);
        return r;
    }
    return install(nsid, type_flags);
}

static long do_name(int fd, int peer, uint32_t uaddr, uint32_t ulen)
{
    ksock_addr_t a;
    int sid = sock_of(fd, 0, NULL);
    int r = sid < 0 ? sid : ksock_name(sid, peer, &a);
    if (r < 0)
        return r;
    return uaddr ? addr_out(uaddr, ulen, &a) : -EFAULT;
}

static long do_sendto(int fd, uint32_t buf, uint32_t len, uint32_t msg_flags,
                      uint32_t uaddr, uint32_t alen)
{
    ksock_addr_t to;
    int flags;
    int sid = sock_of(fd, msg_flags, &flags);
    if (sid < 0)
        return sid;
    if (msg_flags & (MSG_OOB | MSG_FASTOPEN))
        return -EOPNOTSUPP;
    if (bad_in(buf, len))
        return -EFAULT;
    int use = uaddr && ksock_type(sid) == SOCK_DGRAM;
    int r = use ? addr_in(uaddr, alen, &to) : 0;
    return r < 0 ? r : ksock_send(sid, (const void *)(uintptr_t)buf, len,
                                  use ? &to : NULL, flags);
}

static long do_recvfrom(int fd, uint32_t buf, uint32_t len, uint32_t msg_flags,
                        uint32_t uaddr, uint32_t ulen)
{
    ksock_addr_t from;
    int flags;
    int sid = sock_of(fd, msg_flags, &flags);
    if (sid < 0)
        return sid;
    if (msg_flags & MSG_OOB)
        return -EOPNOTSUPP;
    if (bad_out(buf, len))
        return -EFAULT;
    long r;
    uint32_t got = 0;
    do {
        r = ksock_recv(sid, (void *)(uintptr_t)(buf + got), len - got, &from, flags);
        if (r > 0)
            got += (uint32_t)r;
    } while (r > 0 && got < len && (msg_flags & (MSG_WAITALL | MSG_PEEK)) == MSG_WAITALL &&
             ksock_type(sid) == SOCK_STREAM);
    if (got)
        r = (long)got;
    if (r < 0)
        return r;
    int e = addr_out(uaddr, ulen, &from);
    return e < 0 ? e : r;
}

/* Check a message's buffers and add up their length. */
static long msg_len(const struct msghdr32 *m, int receiving)
{
    if (m->iovlen > IOV_LIMIT)
        return -EMSGSIZE;
    if (bad_in(m->iov, m->iovlen * 8u))
        return -EFAULT;
    const struct iovec32 *v = (const struct iovec32 *)(uintptr_t)m->iov;
    uint32_t total = 0;
    for (uint32_t i = 0; i < m->iovlen; i++) {
        if (v[i].len > 0x7FFFFFFFu - total)
            return -EINVAL;
        if (receiving ? bad_out(v[i].base, v[i].len) : bad_in(v[i].base, v[i].len))
            return -EFAULT;
        total += v[i].len;
    }
    return (long)total;
}

/* sendmsg and recvmsg go through one buffer, so that a datagram stays whole.
 * A stream may move less than asked for. */
static long do_msg(int fd, uint32_t umsg, uint32_t msg_flags, int receiving)
{
    if (receiving ? bad_out(umsg, sizeof(struct msghdr32))
                  : bad_in(umsg, sizeof(struct msghdr32)))
        return -EFAULT;
    struct msghdr32 *m = (struct msghdr32 *)(uintptr_t)umsg;
    ksock_addr_t a;
    int flags;
    int sid = sock_of(fd, msg_flags, &flags);
    if (sid < 0)
        return sid;
    if (msg_flags & (MSG_OOB | MSG_FASTOPEN))
        return -EOPNOTSUPP;
    long len = msg_len(m, receiving);
    if (len < 0)
        return len;

    int dgram = ksock_type(sid) == SOCK_DGRAM;
    if ((uint32_t)len > DGRAM_LIMIT) {
        if (dgram && !receiving)
            return -EMSGSIZE;
        len = (long)DGRAM_LIMIT;
    }
    int named = m->name && dgram;
    if (named && !receiving) {
        int r = addr_in(m->name, m->namelen, &a);
        if (r < 0)
            return r;
    }

    uint8_t *buf = kmalloc(len ? (uint32_t)len : 1u);
    if (!buf)
        return -ENOMEM;
    const struct iovec32 *v = (const struct iovec32 *)(uintptr_t)m->iov;
    uint32_t off = 0;
    long r;
    if (!receiving) {
        for (uint32_t i = 0; i < m->iovlen && off < (uint32_t)len; i++) {
            uint32_t n = (uint32_t)len - off < v[i].len ? (uint32_t)len - off : v[i].len;
            memcpy(buf + off, (const void *)(uintptr_t)v[i].base, n);
            off += n;
        }
        r = ksock_send(sid, buf, (uint32_t)len, named ? &a : NULL, flags);
    } else {
        r = ksock_recv(sid, buf, (uint32_t)len, &a, flags);
        for (uint32_t i = 0; r > 0 && i < m->iovlen && off < (uint32_t)r; i++) {
            uint32_t n = (uint32_t)r - off < v[i].len ? (uint32_t)r - off : v[i].len;
            memcpy((void *)(uintptr_t)v[i].base, buf + off, n);
            off += n;
        }
        if (r >= 0) {
            int e = named ? addr_out(m->name, umsg + 4u, &a) : 0;
            if (e < 0)
                r = e;
            m->controllen = 0;
            m->flags = 0;
        }
    }
    kfree(buf);
    return r;
}

/* ---- options ---------------------------------------------------------------- */

static long do_setsockopt(int fd, uint32_t level, uint32_t opt, uint32_t uval, uint32_t len)
{
    int sid = sock_of(fd, 0, NULL);
    if (sid < 0)
        return sid;
    if (len < 4)
        return -EINVAL;
    if (bad_in(uval, len))
        return -EFAULT;
    const int32_t *v = (const int32_t *)(uintptr_t)uval;

    if (level == IPPROTO_TCP)
        return opt == TCP_NODELAY ? ksock_set_nodelay(sid, v[0]) : -ENOPROTOOPT;
    if (level == 0 /* IPPROTO_IP */)
        return opt == 1 /* IP_TOS */ ? 0 : -ENOPROTOOPT;
    if (level != SOL_SOCKET)
        return -ENOPROTOOPT;

    switch (opt) {
    case SO_KEEPALIVE:
        return ksock_set_keepalive(sid, v[0]);
    case SO_RCVTIMEO: case SO_SNDTIMEO:
    case SO_RCVTIMEO_NEW: case SO_SNDTIMEO_NEW: {
        /* struct timeval, with 32- or 64-bit members */
        int wide = opt >= SO_RCVTIMEO_NEW;
        if (len < (wide ? 16u : 8u))
            return -EINVAL;
        int32_t usec = v[wide ? 2 : 1];
        if (usec < 0 || usec >= 1000000)
            return -EDOM;
        uint32_t ticks = v[0] < 0 ? 0u
                       : v[0] > 0x7FFFFFFF / (int32_t)TIMER_HZ - 1 ? 0x7FFFFFFFu
                       : (uint32_t)v[0] * TIMER_HZ +
                         ((uint32_t)usec + 1000000u / TIMER_HZ - 1u) / (1000000u / TIMER_HZ);
        return ksock_set_timeout(sid, opt == SO_SNDTIMEO || opt == SO_SNDTIMEO_NEW, ticks);
    }
    /* Always so, or of no consequence here. */
    case SO_REUSEADDR: case SO_BROADCAST: case SO_SNDBUF: case SO_RCVBUF:
    case SO_PRIORITY:  case SO_LINGER:
        return 0;
    default:
        return -ENOPROTOOPT;
    }
}

static long do_getsockopt(int fd, uint32_t level, uint32_t opt, uint32_t uval, uint32_t ulen)
{
    int sid = sock_of(fd, 0, NULL);
    if (sid < 0)
        return sid;
    if (level != SOL_SOCKET)
        return -ENOPROTOOPT;
    if (bad_out(ulen, 4))
        return -EFAULT;
    uint32_t *len = (uint32_t *)(uintptr_t)ulen;
    if (*len < 4)
        return -EINVAL;
    if (bad_out(uval, 4))
        return -EFAULT;
    int32_t v;
    switch (opt) {
    case SO_ERROR:      v = ksock_take_error(sid); break;
    case SO_TYPE:       v = ksock_type(sid); break;
    case SO_ACCEPTCONN: v = ksock_is_listening(sid); break;
    case SO_DOMAIN:     v = AF_INET; break;
    case SO_REUSEADDR:  v = 1; break;
    default:            return -ENOPROTOOPT;
    }
    *(int32_t *)(uintptr_t)uval = v;
    *len = 4;
    return 0;
}

/* ---- dispatch --------------------------------------------------------------- */

static long run(uint32_t nr, const uint32_t a[6])
{
    int fd = (int)a[0];
    switch (nr) {
    case SYS_SOCKET:      return do_socket(a[0], a[1], a[2]);
    case SYS_SOCKETPAIR:  return -EOPNOTSUPP;
    case SYS_BIND:        return do_bind(fd, a[1], a[2]);
    case SYS_CONNECT:     return do_connect(fd, a[1], a[2]);
    case SYS_LISTEN: {
        int sid = sock_of(fd, 0, NULL);
        return sid < 0 ? sid : ksock_listen(sid);
    }
    case SYS_ACCEPT4:     return do_accept(fd, a[1], a[2], a[3]);
    case SYS_GETSOCKNAME: return do_name(fd, 0, a[1], a[2]);
    case SYS_GETPEERNAME: return do_name(fd, 1, a[1], a[2]);
    case SYS_SENDTO:      return do_sendto(fd, a[1], a[2], a[3], a[4], a[5]);
    case SYS_RECVFROM:    return do_recvfrom(fd, a[1], a[2], a[3], a[4], a[5]);
    case SYS_SENDMSG:     return do_msg(fd, a[1], a[2], 0);
    case SYS_RECVMSG:     return do_msg(fd, a[1], a[2], 1);
    case SYS_SOCK_SHUTDOWN: {
        int sid = sock_of(fd, 0, NULL);
        return sid < 0 ? sid : ksock_shutdown(sid, (int)a[1]);
    }
    case SYS_SETSOCKOPT:  return do_setsockopt(fd, a[1], a[2], a[3], a[4]);
    case SYS_GETSOCKOPT:  return do_getsockopt(fd, a[1], a[2], a[3], a[4]);
    default:              return -ENOSYS;
    }
}

long syscall_socket(const registers_t *regs)
{
    uint32_t a[6] = { regs->ebx, regs->ecx, regs->edx, regs->esi, regs->edi, regs->ebp };
    uint32_t nr = regs->eax;

    if (nr == SYS_SOCKETCALL) {
        /* EBX picks the call; its arguments are in an array at ECX. */
        static const struct { uint16_t nr; uint8_t args; } calls[] = {
            { 0, 0 },
            { SYS_SOCKET, 3 },      { SYS_BIND, 3 },        { SYS_CONNECT, 3 },
            { SYS_LISTEN, 2 },      { SYS_ACCEPT4, 3 },     { SYS_GETSOCKNAME, 3 },
            { SYS_GETPEERNAME, 3 }, { SYS_SOCKETPAIR, 4 },  { SYS_SENDTO, 4 },
            { SYS_RECVFROM, 4 },    { SYS_SENDTO, 6 },      { SYS_RECVFROM, 6 },
            { SYS_SOCK_SHUTDOWN, 2 },    { SYS_SETSOCKOPT, 5 },  { SYS_GETSOCKOPT, 5 },
            { SYS_SENDMSG, 3 },     { SYS_RECVMSG, 3 },     { SYS_ACCEPT4, 4 },
        };
        uint32_t call = regs->ebx;
        if (call == 0 || call >= sizeof(calls) / sizeof(calls[0]))
            return -EINVAL;
        uint32_t n = calls[call].args * 4u;
        if (bad_in(regs->ecx, n))
            return -EFAULT;
        memset(a, 0, sizeof(a));
        memcpy(a, (const void *)(uintptr_t)regs->ecx, n);
        nr = calls[call].nr;
    }
    return run(nr, a);
}
