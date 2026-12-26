/*
 * fd.c -- Per-task file descriptor table.
 *
 * Each task owns a fd_table_t with TASK_MAX_FDS slots.  fds 0/1/2 are
 * pre-bound to keyboard/vga/vga+serial so freshly-created tasks behave
 * like POSIX processes.  Higher fds are allocated by SYS_OPEN.
 *
 * Slots point at refcounted entries shared by dup() and fork().  A buffered
 * FILE entry holds the whole file in a growable heap buffer; if it is dirty,
 * any close writes it back to e->path, and the last close frees it.
 */

#include <kernel/fd.h>
#include <kernel/heap.h>
#include <kernel/pty.h>
#include <kernel/sound.h>
#include <kernel/serial.h>
#include <kernel/socket.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/vfs.h>
#include <string.h>

/* Write a dirty FILE entry back to its path.  Returns 0, or -1 if the backend
 * refused.  Other entries return 0. */
static int fd_flush_one(fd_entry_t *e)
{
    if (e->kind != FD_KIND_FILE || !e->data || e->path[0] == '\0')
        return 0;
    while (e->flushing)
        task_yield();
    if (!e->dirty)
        return 0;
    /* The write can sleep on the disk; `flushing` keeps another task that
     * shares the file from reallocating the buffer meanwhile.  Clearing dirty
     * first also means a failed flush is reported once, not on every close. */
    e->flushing = 1;
    e->dirty = 0;
    int rc = vfs_write_file(e->path, e->data, e->size);
    e->flushing = 0;
    return (rc == 0) ? 0 : -1;
}

fd_table_t *fd_table_create_default(void)
{
    static const fd_kind_t kinds[3] = {
        FD_KIND_KEYBOARD, FD_KIND_VGA, FD_KIND_VGA_SERIAL
    };
    fd_table_t *tbl = (fd_table_t *)kmalloc(sizeof(*tbl));
    if (!tbl)
        return NULL;
    memset(tbl, 0, sizeof(*tbl));
    for (int i = 0; i < 3; i++) {
        int fd = fd_alloc(tbl);
        if (fd < 0) {
            fd_table_destroy(tbl);
            return NULL;
        }
        tbl->slots[fd]->kind = kinds[i];
    }
    return tbl;
}

/* Add (+1) or drop (-1) a pipe end; the ring goes when both sides reach 0. */
static void pipe_ref(fd_entry_t *e, int delta)
{
    pipe_ring_t *r = e->pipe;
    if (!r)
        return;
    preempt_disable();
    int *count = e->pipe_is_writer ? &r->refcount_w : &r->refcount_r;
    if (delta > 0 || *count > 0)
        *count += delta;
    int dead = r->refcount_r == 0 && r->refcount_w == 0;
    preempt_enable();
    if (dead) {
        kfree(r);
        e->pipe = NULL;
    }
}

/* Drop one reference to an entry; the last one releases what it owns. */
static int entry_put(fd_entry_t *e)
{
    int rc = fd_flush_one(e);

    preempt_disable();
    int last = (e->refs == 0);
    if (!last)
        e->refs--;
    preempt_enable();
    if (!last)
        return rc;

    if (e->kind == FD_KIND_FILE) {
        if (e->data)
            kfree(e->data);
    } else if (e->kind == FD_KIND_PIPE) {
        pipe_ref(e, -1);
    } else if (e->kind == FD_KIND_PTY) {
        pty_ref(e, -1);
    } else if (e->kind == FD_KIND_SOCKET) {
        ksock_close(e->sock_id);   /* close/abort the TCP connection */
    } else if (e->kind == FD_KIND_SOUND) {
        sound_close(e);
    }
    kfree(e);
    return rc;
}

static void entry_get(fd_entry_t *e)
{
    preempt_disable();
    e->refs++;
    preempt_enable();
}

void fd_table_destroy(fd_table_t *tbl)
{
    if (!tbl)
        return;
    for (int i = 0; i < TASK_MAX_FDS; i++) {
        fd_entry_t *e = tbl->slots[i];
        tbl->slots[i] = NULL;
        if (e)
            (void)entry_put(e);
    }
    kfree(tbl);
}

fd_table_t *fd_table_clone(const fd_table_t *src)
{
    if (!src)
        return NULL;
    fd_table_t *t = (fd_table_t *)kmalloc(sizeof(*t));
    if (!t)
        return NULL;
    memset(t, 0, sizeof(*t));

    for (int i = 0; i < TASK_MAX_FDS; i++) {
        fd_entry_t *e = src->slots[i];
        if (!e || e->kind == FD_KIND_NONE)
            continue;
        t->cloexec[i] = src->cloexec[i];
        if (e->kind == FD_KIND_FILE || e->kind == FD_KIND_BLOCKDEV ||
            e->kind == FD_KIND_DIR ||
            e->kind == FD_KIND_SOCKET || e->kind == FD_KIND_SOUND) {
            entry_get(e);
            t->slots[i] = e;
            continue;
        }
        fd_entry_t *c = (fd_entry_t *)kmalloc(sizeof(*c));
        if (!c) {
            fd_table_destroy(t);
            return NULL;
        }
        memcpy(c, e, sizeof(*c));
        c->refs = 0;
        if (c->kind == FD_KIND_PIPE)
            pipe_ref(c, +1);
        else if (c->kind == FD_KIND_PTY)
            pty_ref(c, +1);
        t->slots[i] = c;
    }
    return t;
}

static int slot_free(const fd_table_t *tbl, int fd)
{
    return !tbl->slots[fd] || tbl->slots[fd]->kind == FD_KIND_NONE;
}

int fd_alloc(fd_table_t *tbl)
{
    if (!tbl)
        return -1;
    for (int i = 0; i < TASK_MAX_FDS; i++) {
        if (!slot_free(tbl, i))
            continue;
        if (!tbl->slots[i])
            tbl->slots[i] = (fd_entry_t *)kmalloc(sizeof(fd_entry_t));
        if (!tbl->slots[i])
            return -1;
        memset(tbl->slots[i], 0, sizeof(fd_entry_t));
        tbl->cloexec[i] = 0;
        return i;
    }
    return -1;
}

fd_entry_t *fd_get(fd_table_t *tbl, int fd)
{
    if (!tbl || fd < 0 || fd >= TASK_MAX_FDS || slot_free(tbl, fd))
        return NULL;
    return tbl->slots[fd];
}

int fd_close(fd_table_t *tbl, int fd)
{
    fd_entry_t *e = fd_get(tbl, fd);
    if (!e)
        return -1;
    tbl->slots[fd] = NULL;
    tbl->cloexec[fd] = 0;
    return entry_put(e);   /* a failed write-back reaches the caller */
}

/* Point a free slot at an entry already in the table. */
static int share_slot(fd_table_t *tbl, fd_entry_t *e, int fd)
{
    if (tbl->slots[fd])
        kfree(tbl->slots[fd]);        /* unused entry left by fd_alloc */
    entry_get(e);
    tbl->slots[fd] = e;
    tbl->cloexec[fd] = 0;
    return fd;
}

int fd_dup(fd_table_t *tbl, int oldfd, int minfd)
{
    fd_entry_t *e = fd_get(tbl, oldfd);
    if (!e || minfd < 0)
        return -1;
    for (int i = minfd; i < TASK_MAX_FDS; i++)
        if (slot_free(tbl, i))
            return share_slot(tbl, e, i);
    return -1;
}

int fd_dup2(fd_table_t *tbl, int oldfd, int newfd)
{
    fd_entry_t *e = fd_get(tbl, oldfd);
    if (!e || newfd < 0 || newfd >= TASK_MAX_FDS)
        return -1;
    if (oldfd == newfd)
        return newfd;
    (void)fd_close(tbl, newfd);       /* POSIX: errors here are not reported */
    return share_slot(tbl, e, newfd);
}

void fd_close_on_exec(fd_table_t *tbl)
{
    for (int i = 0; tbl && i < TASK_MAX_FDS; i++)
        if (tbl->cloexec[i])
            (void)fd_close(tbl, i);
}

int fd_poll(const fd_entry_t *e)
{
    switch (e->kind) {
    case FD_KIND_KEYBOARD:
    case FD_KIND_PTY:
        return tty_poll(e);
    case FD_KIND_PIPE: {
        const pipe_ring_t *r = e->pipe;
        if (!r)
            return FD_POLLERR;
        uint32_t used = r->head - r->tail;
        if (e->pipe_is_writer)
            return (r->refcount_r == 0 ? FD_POLLERR : 0) |
                   (used < PIPE_RING_CAP ? FD_POLLOUT : 0);
        return (used ? FD_POLLIN : 0) | (r->refcount_w == 0 ? FD_POLLHUP : 0);
    }
    case FD_KIND_SOCKET:
        return ksock_poll(e->sock_id);
    case FD_KIND_SOUND:
        return sound_poll(e);
    case FD_KIND_VGA:
    case FD_KIND_VGA_SERIAL:
    case FD_KIND_SERIAL:
        return FD_POLLOUT;
    default:                        /* files and devices never block */
        return FD_POLLIN | FD_POLLOUT;
    }
}

int fd_truncate(fd_entry_t *e, uint32_t size)
{
    if (size > SYSCALL_FILE_MAX)
        return -1;
    while (e->flushing)
        task_yield();
    preempt_disable();
    if (size > e->capacity) {
        uint8_t *p = (uint8_t *)krealloc(e->data, size);
        if (!p) {
            preempt_enable();
            return -1;
        }
        e->data = p;
        e->capacity = size;
    }
    if (size > e->size)
        memset(e->data + e->size, 0, size - e->size);
    e->size  = size;
    e->dirty = 1;
    preempt_enable();
    return 0;
}

int fd_sync(fd_entry_t *e)
{
    return e ? fd_flush_one(e) : -1;
}

void fd_table_hangup(fd_table_t *tbl)
{
    for (int i = 0; tbl && i < TASK_MAX_FDS; i++) {
        fd_entry_t *e = tbl->slots[i];
        if (!e || e->refs != 0)
            continue;
        if (e->kind == FD_KIND_PIPE)
            pipe_ref(e, -1);
        else if (e->kind == FD_KIND_PTY)
            pty_ref(e, -1);
        else
            continue;
        e->kind = FD_KIND_NONE;
    }
}
