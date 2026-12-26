/*
 * ksock.c -- the socket core.  See kernel/socket.h.
 *
 * A fixed pool of sockets over lwIP's raw API.  Every public call holds the
 * network lock, and lwIP's callbacks run under it too (from
 * net_lwip_poll_ready), so nothing here sees a socket change underneath it
 * except across ksock_wait.
 */
#include "net_internal.h"

#include <kernel/fd.h>
#include <kernel/heap.h>
#include <kernel/net_lwip.h>
#include <kernel/signal.h>
#include <kernel/socket.h>
#include <kernel/task.h>
#include <kernel/timer.h>
#include <lwip/ip.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <makar_abi.h>
#include <string.h>

#define EBADF          9
#define EAGAIN        11
#define ENOMEM        12
#define EINVAL        22
#define ENFILE        23
#define EPIPE         32
#define EDESTADDRREQ  89
#define EMSGSIZE      90
#define EOPNOTSUPP    95
#define EADDRINUSE    98
#define ENETDOWN     100
#define ENETUNREACH  101
#define ECONNRESET   104
#define ENOBUFS      105
#define EISCONN      106
#define ENOTCONN     107
#define ETIMEDOUT    110
#define ECONNREFUSED 111
#define EALREADY     114
#define EINPROGRESS  115

#define KSOCK_MAX      32
#define ACCEPT_MAX     8                /* connections waiting for accept() */
#define DGRAM_MAX      16               /* datagrams waiting for recv()     */
#define UDP_PAYLOAD    1472u            /* one Ethernet frame               */

/* Data is taken off lwIP as it arrives.  Past this much unread, the peer's
 * window stays shut until the program catches up. */
#define RX_HIGH        (64u * 1024u)

typedef struct dgram {
    struct dgram *next;
    ksock_addr_t  from;
    uint32_t      len;
    uint8_t       data[];
} dgram_t;

typedef enum { KS_NEW, KS_LISTENING, KS_CONNECTING, KS_CONNECTED } ks_state_t;

typedef struct {
    int             used;
    int             type;
    ks_state_t      state;
    struct tcp_pcb *tcp;                /* NULL once lwIP has let go of it */
    struct udp_pcb *udp;
    ksock_addr_t    local, peer;        /* kept for after `tcp` is gone */
    int             err;                /* errno to report, once */
    uint8_t         rd_shut, wr_shut;
    uint8_t         closed_remote;
    uint32_t        timeout[2];         /* ticks: receiving, sending */

    uint8_t        *rx;
    uint32_t        rxlen, rxcap, rxrd;
    uint32_t        held;               /* received, window not reopened yet */

    dgram_t        *dgrams;
    int             ndgrams;

    int             queue[ACCEPT_MAX];
    int             nqueue;
} ksock_t;

static ksock_t s_socks[KSOCK_MAX];

static ksock_t *ksock_get(int id)
{
    return (id >= 0 && id < KSOCK_MAX && s_socks[id].used) ? &s_socks[id] : NULL;
}

static int slot_alloc(int type)
{
    for (int i = 0; i < KSOCK_MAX; i++) {
        if (s_socks[i].used)
            continue;
        memset(&s_socks[i], 0, sizeof(s_socks[i]));
        s_socks[i].used = 1;
        s_socks[i].type = type;
        return i;
    }
    return -ENFILE;
}

static void addr_from_lwip(ksock_addr_t *a, const ip_addr_t *ip, uint16_t port)
{
    uint32_t v = ip4_addr_get_u32(ip_2_ip4(ip));
    memcpy(a->ip, &v, 4);
    a->port = port;
}

static void addr_to_lwip(ip_addr_t *ip, const ksock_addr_t *a)
{
    IP_ADDR4(ip, a->ip[0], a->ip[1], a->ip[2], a->ip[3]);
}

/* Move packets along, then let others run, with the lock released: a socket that
 * waits for its peer must not hold up everyone else's.  The caller's fd keeps
 * the socket itself from going away. */
static void ksock_wait(void)
{
    net_lwip_poll_ready();
    net_unlock();
    task_yield();
    net_lock();
}

static int timed_out(uint32_t start, uint32_t limit)
{
    return limit && timer_get_ticks() - start >= limit;
}

/* ---- lwIP callbacks ------------------------------------------------------- */

/* Part with the connection's pcb, so that no callback finds this socket again. */
static struct tcp_pcb *detach(ksock_t *ks)
{
    struct tcp_pcb *pcb = ks->tcp;
    ks->tcp = NULL;
    if (pcb) {
        tcp_arg(pcb, NULL);
        tcp_recv(pcb, NULL);
        tcp_err(pcb, NULL);
    }
    return pcb;
}

static void finish(ksock_t *ks)
{
    struct tcp_pcb *pcb = detach(ks);
    if (pcb && tcp_close(pcb) != ERR_OK)
        tcp_abort(pcb);
}

static int rx_push(ksock_t *ks, const struct pbuf *p)
{
    if (ks->rxrd) {
        ks->rxlen -= ks->rxrd;
        memmove(ks->rx, ks->rx + ks->rxrd, ks->rxlen);
        ks->rxrd = 0;
    }
    uint32_t need = ks->rxlen + p->tot_len;
    if (need > ks->rxcap) {
        uint32_t cap = ks->rxcap ? ks->rxcap : 8192u;
        while (cap < need) cap <<= 1;
        uint8_t *nb = krealloc(ks->rx, cap);
        if (!nb)
            return -1;
        ks->rx = nb;
        ks->rxcap = cap;
    }
    pbuf_copy_partial(p, ks->rx + ks->rxlen, p->tot_len, 0);
    ks->rxlen = need;
    return 0;
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    ksock_t *ks = (ksock_t *)arg;
    (void)err;
    if (!ks) {
        if (p) pbuf_free(p);
        return ERR_OK;
    }
    if (!p) {                           /* the peer has finished sending */
        ks->closed_remote = 1;
        /* With both directions done, lwIP frees the pcb without telling us. */
        if (ks->wr_shut)
            finish(ks);
        return ERR_OK;
    }
    if (!ks->rd_shut && rx_push(ks, p) != 0)
        return ERR_MEM;                 /* lwIP keeps it and offers it again */
    if (ks->rxlen - ks->rxrd > RX_HIGH)
        ks->held += p->tot_len;
    else
        tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void on_err(void *arg, err_t err)
{
    ksock_t *ks = (ksock_t *)arg;
    if (!ks)
        return;
    ks->tcp = NULL;                     /* already freed */
    ks->closed_remote = 1;
    if (err == ERR_CLSD)
        return;
    if (ks->state == KS_CONNECTING) {
        ks->err = err == ERR_RST ? ECONNREFUSED : ETIMEDOUT;
        ks->state = KS_NEW;
    } else {
        ks->err = err == ERR_RST ? ECONNRESET : ETIMEDOUT;
    }
}

static err_t on_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    ksock_t *ks = (ksock_t *)arg;
    (void)err;
    if (ks) {
        ks->state = KS_CONNECTED;
        addr_from_lwip(&ks->local, &pcb->local_ip, pcb->local_port);
    }
    return ERR_OK;
}

/* Returning an error makes lwIP reset the connection. */
static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    ksock_t *l = (ksock_t *)arg;
    if (err != ERR_OK || !pcb || !l || l->nqueue == ACCEPT_MAX)
        return ERR_MEM;
    int id = slot_alloc(SOCK_STREAM);
    if (id < 0)
        return ERR_MEM;
    ksock_t *ks = &s_socks[id];
    ks->tcp   = pcb;
    ks->state = KS_CONNECTED;
    addr_from_lwip(&ks->local, &pcb->local_ip, pcb->local_port);
    addr_from_lwip(&ks->peer, &pcb->remote_ip, pcb->remote_port);
    tcp_arg(pcb, ks);
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_err);
    l->queue[l->nqueue++] = id;
    return ERR_OK;
}

static void on_datagram(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                        const ip_addr_t *ip, u16_t port)
{
    ksock_t *ks = (ksock_t *)arg;
    (void)pcb;
    dgram_t *d = ks->ndgrams < DGRAM_MAX ? kmalloc(sizeof(*d) + p->tot_len) : NULL;
    if (d) {
        d->next = NULL;
        d->len  = p->tot_len;
        addr_from_lwip(&d->from, ip, port);
        pbuf_copy_partial(p, d->data, p->tot_len, 0);
        dgram_t **tail = &ks->dgrams;
        while (*tail) tail = &(*tail)->next;
        *tail = d;
        ks->ndgrams++;
    }
    pbuf_free(p);
}

/* ---- opening and closing -------------------------------------------------- */

int ksock_open(int type)
{
    /* Outside the lock, which net_lwip_init takes for itself. */
    if (net_lwip_init() != 0 || !net_lwip_ready())
        return -ENETDOWN;

    net_lock();
    int id = slot_alloc(type);
    if (id >= 0) {
        ksock_t *ks = &s_socks[id];
        if (type == SOCK_STREAM) {
            ks->tcp = tcp_new_ip_type(IPADDR_TYPE_V4);
            if (ks->tcp) {
                /* Lets a server restart while old connections time out.  Two
                 * listeners on one port are still refused. */
                ip_set_option(ks->tcp, SOF_REUSEADDR);
                tcp_arg(ks->tcp, ks);
                tcp_recv(ks->tcp, on_recv);
                tcp_err(ks->tcp, on_err);
            }
        } else {
            ks->udp = udp_new_ip_type(IPADDR_TYPE_V4);
            if (ks->udp)
                udp_recv(ks->udp, on_datagram, ks);
        }
        if (!ks->tcp && !ks->udp) {
            ks->used = 0;
            id = -ENOBUFS;
        }
    }
    net_unlock();
    return id;
}

static void close_locked(int id)
{
    ksock_t *ks = &s_socks[id];
    if (ks->state == KS_LISTENING) {
        tcp_arg(ks->tcp, NULL);
        tcp_accept(ks->tcp, NULL);
        tcp_close(ks->tcp);
        for (int i = 0; i < ks->nqueue; i++)
            close_locked(ks->queue[i]);
    } else {
        finish(ks);
    }
    if (ks->udp)
        udp_remove(ks->udp);
    while (ks->dgrams) {
        dgram_t *d = ks->dgrams;
        ks->dgrams = d->next;
        kfree(d);
    }
    if (ks->rx)
        kfree(ks->rx);
    ks->used = 0;
}

int ksock_close(int id)
{
    net_lock();
    int ok = ksock_get(id) != NULL;
    if (ok)
        close_locked(id);
    net_unlock();
    return ok ? 0 : -EBADF;
}

static int shutdown_locked(ksock_t *ks, int how)
{
    if (how < 0 || how > 2)
        return -EINVAL;
    if (ks->state != KS_CONNECTED)
        return -ENOTCONN;
    if (how != 1)
        ks->rd_shut = 1;
    if (how == 0 || ks->wr_shut)
        return 0;
    ks->wr_shut = 1;
    if (ks->closed_remote)
        finish(ks);
    else if (ks->tcp && tcp_shutdown(ks->tcp, 0, 1) != ERR_OK)
        return -ENOBUFS;
    return 0;
}

int ksock_shutdown(int id, int how)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    int r = ks ? shutdown_locked(ks, how) : -EBADF;
    net_unlock();
    return r;
}

/* ---- addresses and connections -------------------------------------------- */

static int bind_locked(ksock_t *ks, const ksock_addr_t *a)
{
    ip_addr_t ip;
    addr_to_lwip(&ip, a);
    if (ks->state != KS_NEW || ks->local.port)
        return -EINVAL;
    err_t e = ks->udp ? udp_bind(ks->udp, &ip, a->port)
            : ks->tcp ? tcp_bind(ks->tcp, &ip, a->port) : ERR_VAL;
    if (e != ERR_OK)
        return e == ERR_USE ? -EADDRINUSE : e == ERR_BUF ? -EADDRINUSE : -EINVAL;
    ks->local = *a;
    ks->local.port = ks->udp ? ks->udp->local_port : ks->tcp->local_port;
    return 0;
}

int ksock_bind(int id, const ksock_addr_t *a)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    int r = ks ? bind_locked(ks, a) : -EBADF;
    net_unlock();
    return r;
}

static int listen_locked(ksock_t *ks)
{
    if (ks->state == KS_LISTENING)
        return 0;
    if (!ks->tcp)
        return ks->udp ? -EOPNOTSUPP : -EINVAL;
    if (ks->state != KS_NEW)
        return -EINVAL;
    if (!ks->local.port) {
        ksock_addr_t any = { { 0, 0, 0, 0 }, 0 };
        int r = bind_locked(ks, &any);
        if (r)
            return r;
    }
    /* A listener has no use for these, and lwIP carries `arg` over. */
    tcp_recv(ks->tcp, NULL);
    tcp_err(ks->tcp, NULL);
    err_t e = ERR_OK;
    struct tcp_pcb *l = tcp_listen_with_backlog_and_err(ks->tcp, ACCEPT_MAX, &e);
    if (!l) {
        tcp_recv(ks->tcp, on_recv);
        tcp_err(ks->tcp, on_err);
        return e == ERR_USE ? -EADDRINUSE : -ENOBUFS;
    }
    ks->tcp   = l;
    ks->state = KS_LISTENING;
    tcp_accept(l, on_accept);
    return 0;
}

int ksock_listen(int id)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    int r = ks ? listen_locked(ks) : -EBADF;
    net_unlock();
    return r;
}

int ksock_accept(int id, int flags)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    uint32_t t0 = timer_get_ticks();
    int r = 0;
    if (!ks)
        r = -EBADF;
    else if (ks->state != KS_LISTENING)
        r = ks->type == SOCK_STREAM ? -EINVAL : -EOPNOTSUPP;
    while (!r && !ks->nqueue) {
        if ((flags & KSOCK_NONBLOCK) || timed_out(t0, ks->timeout[0]))
            r = -EAGAIN;
        else if (sig_interrupted())
            r = ERESTARTSYS_RET;
        else
            ksock_wait();
    }
    if (!r) {
        r = ks->queue[0];
        ks->nqueue--;
        memmove(&ks->queue[0], &ks->queue[1], (uint32_t)ks->nqueue * sizeof(ks->queue[0]));
    }
    net_unlock();
    return r;
}

static int connect_locked(ksock_t *ks, const ksock_addr_t *a, int flags)
{
    ip_addr_t ip;
    addr_to_lwip(&ip, a);

    if (ks->udp) {
        if (udp_connect(ks->udp, &ip, a->port) != ERR_OK)
            return -ENETUNREACH;
        ks->state = KS_CONNECTED;
        ks->peer  = *a;
        return 0;
    }
    if (ks->state == KS_LISTENING) return -EINVAL;
    if (ks->state == KS_CONNECTED) return -EISCONN;
    if (ks->state == KS_CONNECTING) {
        if (flags & KSOCK_NONBLOCK)
            return -EALREADY;
    } else {
        if (!ks->tcp)                   /* an earlier attempt failed */
            return ks->err ? -ksock_take_error((int)(ks - s_socks)) : -ECONNREFUSED;
        err_t e = tcp_connect(ks->tcp, &ip, a->port, on_connected);
        if (e != ERR_OK)
            return e == ERR_RTE ? -ENETUNREACH : e == ERR_USE ? -EADDRINUSE : -ENOBUFS;
        ks->state = KS_CONNECTING;
        ks->peer  = *a;
    }

    uint32_t t0 = timer_get_ticks();
    while (ks->state == KS_CONNECTING) {
        if ((flags & KSOCK_NONBLOCK) || timed_out(t0, ks->timeout[1]))
            return -EINPROGRESS;
        if (sig_interrupted())
            return EINTR_RET;
        ksock_wait();
    }
    if (ks->state == KS_CONNECTED)
        return 0;
    int r = ks->err;
    ks->err = 0;
    return -r;
}

int ksock_connect(int id, const ksock_addr_t *a, int flags)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    int r = ks ? connect_locked(ks, a, flags) : -EBADF;
    net_unlock();
    return r;
}

/* ---- data ----------------------------------------------------------------- */

static int can_send(const ksock_t *ks)
{
    return ks->tcp && tcp_sndbuf(ks->tcp) > 0 &&
           tcp_sndqueuelen(ks->tcp) < TCP_SND_QUEUELEN;
}

/* The pending error, or what a connection that can't carry data returns. */
static int broken(ksock_t *ks, int otherwise)
{
    int e = ks->err ? ks->err : otherwise;
    ks->err = 0;
    return -e;
}

static long send_datagram(ksock_t *ks, const void *buf, uint32_t len, const ksock_addr_t *to)
{
    if (!to && ks->state != KS_CONNECTED)
        return -EDESTADDRREQ;
    if (len > UDP_PAYLOAD)
        return -EMSGSIZE;
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!p)
        return -ENOBUFS;
    pbuf_take(p, buf, (u16_t)len);
    ip_addr_t ip;
    err_t e;
    if (to) {
        addr_to_lwip(&ip, to);
        e = udp_sendto(ks->udp, p, &ip, to->port);
    } else {
        e = udp_send(ks->udp, p);
    }
    pbuf_free(p);
    ks->local.port = ks->udp->local_port;
    return e == ERR_OK ? (long)len : e == ERR_RTE ? -ENETUNREACH : -ENOBUFS;
}

static long send_stream(ksock_t *ks, const uint8_t *buf, uint32_t len, int flags)
{
    uint32_t sent = 0, t0 = timer_get_ticks();
    long r = 0;

    while (sent < len) {
        if (ks->err || ks->wr_shut || (ks->state == KS_CONNECTED && !ks->tcp)) {
            r = broken(ks, EPIPE);
            break;
        }
        if (ks->state != KS_CONNECTED && ks->state != KS_CONNECTING) {
            r = -ENOTCONN;
            break;
        }
        if (ks->state == KS_CONNECTED && can_send(ks)) {
            uint32_t n = tcp_sndbuf(ks->tcp);
            if (n > len - sent) n = len - sent;
            if (tcp_write(ks->tcp, buf + sent, (u16_t)n, TCP_WRITE_FLAG_COPY) == ERR_OK) {
                tcp_output(ks->tcp);
                sent += n;
                t0 = timer_get_ticks();
                continue;
            }
            /* Short of memory until something is acknowledged. */
        }
        if ((flags & KSOCK_NONBLOCK) || timed_out(t0, ks->timeout[1])) {
            r = -EAGAIN;
            break;
        }
        if (sig_interrupted()) {
            r = ERESTARTSYS_RET;
            break;
        }
        ksock_wait();
    }
    return sent ? (long)sent : r;
}

long ksock_send(int id, const void *buf, uint32_t len, const ksock_addr_t *to, int flags)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    long r = !ks     ? -EBADF
           : ks->udp ? send_datagram(ks, buf, len, to)
                     : send_stream(ks, (const uint8_t *)buf, len, flags);
    net_unlock();
    return r;
}

long ksock_recv(int id, void *buf, uint32_t len, ksock_addr_t *from, int flags)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    uint32_t t0 = timer_get_ticks();
    long r = 0;

    if (!ks) {
        net_unlock();
        return -EBADF;
    }
    if (from)
        *from = ks->peer;
    if (ks->type == SOCK_STREAM && ks->state != KS_CONNECTED &&
        ks->state != KS_CONNECTING && !ks->err)
        r = -ENOTCONN;
    while (!r && ks->rxrd == ks->rxlen && !ks->dgrams) {
        if (ks->err) {
            r = broken(ks, 0);
        } else if (ks->closed_remote || ks->rd_shut ||
                   (ks->type == SOCK_STREAM && len == 0)) {
            net_unlock();
            return 0;
        } else if ((flags & KSOCK_NONBLOCK) || timed_out(t0, ks->timeout[0])) {
            r = -EAGAIN;
        } else if (sig_interrupted()) {
            r = ERESTARTSYS_RET;
        } else {
            ksock_wait();
        }
    }
    if (r) {
        net_unlock();
        return r;
    }

    if (ks->dgrams) {
        dgram_t *d = ks->dgrams;
        r = (long)(len < d->len ? len : d->len);
        memcpy(buf, d->data, (uint32_t)r);
        if (from)
            *from = d->from;
        if (!(flags & KSOCK_PEEK)) {
            ks->dgrams = d->next;
            ks->ndgrams--;
            kfree(d);
        }
    } else {
        uint32_t avail = ks->rxlen - ks->rxrd;
        r = (long)(len < avail ? len : avail);
        memcpy(buf, ks->rx + ks->rxrd, (uint32_t)r);
        if (!(flags & KSOCK_PEEK)) {
            ks->rxrd += (uint32_t)r;
            if (ks->rxrd == ks->rxlen)
                ks->rxrd = ks->rxlen = 0;
            if (ks->held && ks->tcp && ks->rxlen - ks->rxrd <= RX_HIGH) {
                tcp_recved(ks->tcp, (u16_t)ks->held);
                ks->held = 0;
            }
        }
    }
    net_unlock();
    return r;
}

int ksock_poll(int id)
{
    int ev = 0;
    net_lock();
    ksock_t *ks = ksock_get(id);
    if (!ks) {
        ev = FD_POLLNVAL;
    } else {
        net_lwip_poll_ready();
        if (ks->rxrd < ks->rxlen || ks->dgrams || ks->nqueue ||
            ks->closed_remote || ks->rd_shut)
            ev |= FD_POLLIN;
        if (ks->udp || (ks->state == KS_CONNECTED && can_send(ks)))
            ev |= FD_POLLOUT;
        /* Writable too: that is how connect(2) reports a failure. */
        if (ks->err)
            ev |= FD_POLLIN | FD_POLLOUT | FD_POLLERR;
        if (ks->type == SOCK_STREAM && !ks->tcp)
            ev |= FD_POLLHUP | FD_POLLOUT;
    }
    net_unlock();
    return ev;
}

/* ---- options -------------------------------------------------------------- */

int ksock_type(int id)
{
    ksock_t *ks = ksock_get(id);
    return ks ? ks->type : -EBADF;
}

int ksock_is_listening(int id)
{
    ksock_t *ks = ksock_get(id);
    return ks && ks->state == KS_LISTENING;
}

int ksock_name(int id, int peer, ksock_addr_t *out)
{
    static const uint8_t any[4];
    net_lock();
    ksock_t *ks = ksock_get(id);
    int r = 0;
    if (!ks) {
        r = -EBADF;
    } else if (peer) {
        if (ks->state != KS_CONNECTED)
            r = -ENOTCONN;
        *out = ks->peer;
    } else {
        *out = ks->local;
        /* A connected UDP socket tells programs which address reaches the peer. */
        if (ks->udp && ks->state == KS_CONNECTED && memcmp(out->ip, any, 4) == 0) {
            struct netif *nif = ip_route(&ks->udp->local_ip, &ks->udp->remote_ip);
            if (nif)
                addr_from_lwip(out, netif_ip_addr4(nif), ks->udp->local_port);
        }
    }
    net_unlock();
    return r;
}

int ksock_take_error(int id)
{
    ksock_t *ks = ksock_get(id);
    int e = ks ? ks->err : EBADF;
    if (ks)
        ks->err = 0;
    return e;
}

int ksock_set_nodelay(int id, int on)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    if (ks && ks->tcp && ks->state != KS_LISTENING) {
        if (on) tcp_nagle_disable(ks->tcp);
        else    tcp_nagle_enable(ks->tcp);
    }
    net_unlock();
    return 0;
}

int ksock_set_keepalive(int id, int on)
{
    net_lock();
    ksock_t *ks = ksock_get(id);
    if (ks && ks->tcp) {
        if (on) ip_set_option(ks->tcp, SOF_KEEPALIVE);
        else    ip_reset_option(ks->tcp, SOF_KEEPALIVE);
    }
    net_unlock();
    return 0;
}

int ksock_set_timeout(int id, int sending, uint32_t ticks)
{
    ksock_t *ks = ksock_get(id);
    if (!ks)
        return -EBADF;
    ks->timeout[sending ? 1 : 0] = ticks;
    return 0;
}
