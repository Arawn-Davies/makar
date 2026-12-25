#ifndef _NET_INTERNAL_H
#define _NET_INTERNAL_H

/* Shared by net_lwip.c and ksock.c: every call into lwIP happens under this
 * lock.  See net_lwip.c. */
void net_lock(void);
void net_unlock(void);

/* Take received packets and run lwIP's timers.  Needs the lock. */
void net_lwip_poll_ready(void);

#endif
