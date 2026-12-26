/*
 * syscall_linux.c - Linux i386 calls that Makar's own programs don't need but a
 * hosted libc (musl) and the programs built on it do.  syscall.c hands over
 * every number it doesn't know.
 *
 * Handlers return the result or a negative errno, and check their own pointers.
 * What Makar has no concept of is either accepted without effect, where programs
 * only make the call to be thorough (file modes, owners), or refused.
 */
#include <kernel/syscall.h>
#include <kernel/syscall_linux.h>
#include <kernel/cred.h>
#include <kernel/devfs.h>
#include <kernel/fd.h>
#include <kernel/heap.h>
#include <kernel/isr.h>
#include <kernel/pagecache.h>
#include <kernel/rtc.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>
#include <kernel/version.h>
#include <kernel/vmm.h>
#include <kernel/vtty.h>
#include <kernel/vfs.h>
#include <makar_abi.h>
#include <string.h>

#define EPERM   1
#define ENOENT  2
#define ESRCH   3
#define EBADF   9
#define EFAULT 14
#define EACCES 13
#define ENOTDIR 20
#define EINVAL 22
#define EFBIG  27
#define EMFILE 24
#define ESPIPE 29
#define ERANGE 34
#define ENOSYS 38

#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100u
#define AT_REMOVEDIR        0x200u
#define AT_EMPTY_PATH       0x1000u

#define KEEP_ID 0xFFFFFFFFu     /* setresuid & co: leave this one alone */

struct stat64 {
    uint32_t dev, dev_hi, pad0, ino32;
    uint32_t mode, nlink, uid, gid;
    uint32_t rdev, rdev_hi, pad1;
    uint32_t size, size_hi, blksize, blocks, blocks_hi;
    uint32_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    uint32_t ino, ino_hi;
};

struct pollfd { int fd; int16_t events, revents; };
struct iovec32 { uint32_t base, len; };

/* ---- helpers ------------------------------------------------------------- */

static int bad_out(uint32_t p, uint32_t n) { return !uaccess_ok(p, n, 1); }
static int bad_in(uint32_t p, uint32_t n)  { return !uaccess_ok(p, n, 0); }

static fd_entry_t *get_fd(int fd)
{
    return fd_get(task_current()->fd_table, fd);
}

/* Paths relative to an open directory aren't supported; programs that ask for
 * one get an error rather than the wrong file. */
static int bad_at(int dirfd, uint32_t path)
{
    if (!uaccess_str_ok(path))
        return -EFAULT;
    return (dirfd == AT_FDCWD || *(const char *)(uintptr_t)path == '/') ? 0 : -EBADF;
}

static uint32_t secs_to_ticks(uint32_t sec, uint32_t nsec)
{
    if (sec >= 0x7FFFFFFFu / TIMER_HZ)
        return 0x7FFFFFFFu;
    return sec * TIMER_HZ + (nsec + 1000000000u / TIMER_HZ - 1u) / (1000000000u / TIMER_HZ);
}

/* Sleep until `deadline` ticks.  Returns -EINTR if a signal handler is due. */
static long sleep_until(uint32_t deadline)
{
    while ((int32_t)(timer_get_ticks() - deadline) < 0) {
        if (sig_interrupted())
            return EINTR_RET;
        task_yield();
    }
    return 0;
}

/* ---- stat ---------------------------------------------------------------- */

static long put_stat64(uint32_t out, uint32_t kind_mode, uint32_t size, const char *path)
{
    struct stat64 st;
    if (bad_out(out, sizeof(st)))
        return -EFAULT;
    memset(&st, 0, sizeof(st));
    uint32_t h = 2166136261u;           /* same inode as SYS_STAT makes up */
    for (const char *p = path; p && *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
    st.ino = st.ino32 = h;
    st.dev     = 1;
    st.mode    = kind_mode;
    st.nlink   = 1;
    st.uid = st.gid = path ? cred_owner(path) : task_current()->cred.euid;
    st.size    = size;
    st.blksize = 4096;
    st.blocks  = (size + 511u) / 512u;
    memcpy((void *)(uintptr_t)out, &st, sizeof(st));
    return 0;
}

static long do_stat64(uint32_t upath, uint32_t out)
{
    const char *path = (const char *)(uintptr_t)upath;
    vfs_stat_info_t si;
    memset(&si, 0, sizeof(si));
    char abs[VFS_PATH_MAX];
    if (strlen(path) >= VFS_PATH_MAX)
        return -36;                             /* -ENAMETOOLONG */
    if (!*path)
        return -ENOENT;
    vfs_abspath(path, abs);
    if (vfs_stat(abs, &si) != 0)
        return -ENOENT;
    uint32_t mode = si.kind == VFS_STAT_DIR      ? S_IFDIR | 0755u
                  : si.kind == VFS_STAT_BLOCKDEV ? S_IFBLK | 0600u
                  : si.kind == VFS_STAT_CHARDEV  ? S_IFCHR | 0666u
                                                 : S_IFREG | 0755u;
    return put_stat64(out, mode, si.size, abs);
}

/* The path `e` was opened by, as /proc/self/fd/N shows it.  0 if it has none. */
static int fd_path(const fd_entry_t *e, char out[VFS_PATH_MAX])
{
    int tty = task_current()->tty;
    int n;
    switch (e->kind) {
    case FD_KIND_FILE:
    case FD_KIND_DIR:
        strncpy(out, e->path, VFS_PATH_MAX - 1);
        out[VFS_PATH_MAX - 1] = '\0';
        return out[0] != '\0';
    case FD_KIND_PTY:
        if (e->pty_is_master) {
            strcpy(out, "/dev/ptmx");
            return 1;
        }
        strcpy(out, "/dev/pts/");
        n = e->pty;
        break;
    case FD_KIND_KEYBOARD: case FD_KIND_VGA: case FD_KIND_VGA_SERIAL:
        strcpy(out, "/dev/tty");
        if (tty < 0)
            return 1;
        n = tty == VTTY_ROOT_SLOT ? 0 : tty + 1;
        break;
    default:
        return 0;
    }
    char *p = out + strlen(out);
    if (n >= 10)
        *p++ = (char)('0' + n / 10);
    *p++ = (char)('0' + n % 10);
    *p = '\0';
    return 1;
}

static long do_fstat64(int fd, uint32_t out)
{
    char path[VFS_PATH_MAX];
    fd_entry_t *e = get_fd(fd);
    if (!e)
        return -EBADF;
    switch (e->kind) {
    case FD_KIND_FILE:   return put_stat64(out, S_IFREG | 0755u, e->size, e->path);
    case FD_KIND_DIR:    return put_stat64(out, S_IFDIR | 0755u, 0, e->path);
    case FD_KIND_PIPE:   return put_stat64(out, S_IFIFO | 0600u, 0, NULL);
    case FD_KIND_SOCKET: return put_stat64(out, S_IFSOCK | 0777u, 0, NULL);
    case FD_KIND_BLOCKDEV:
        return put_stat64(out, devfs_node_is_char(e->dev_node) ? S_IFCHR | 0666u
                                                               : S_IFBLK | 0600u,
                          e->size, NULL);
    default:                                    /* terminals */
        return put_stat64(out, S_IFCHR | 0620u, 0, fd_path(e, path) ? path : NULL);
    }
}

/* ---- getdents64 ----------------------------------------------------------- */

struct dents_ctx { uint8_t *buf; uint32_t cap, len, index, skip; int full; };

static void dents_cb(const char *name, int is_dir, void *vctx)
{
    struct dents_ctx *c = (struct dents_ctx *)vctx;
    if (c->full || c->index++ < c->skip)
        return;
    uint32_t n   = (uint32_t)strlen(name) + 1u;
    uint32_t rec = (19u + n + 7u) & ~7u;
    if (rec > c->cap - c->len) {
        c->full = 1;
        c->index--;
        return;
    }
    uint8_t *d = c->buf + c->len;
    memset(d, 0, rec);
    uint32_t h = 2166136261u;
    for (const char *p = name; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
    memcpy(d, &h, 4);                          /* d_ino (64-bit) */
    memcpy(d + 8, &c->index, 4);               /* d_off (64-bit) */
    d[16] = (uint8_t)rec;                      /* d_reclen */
    d[17] = (uint8_t)(rec >> 8);
    d[18] = is_dir ? DT_DIR : DT_REG;
    memcpy(d + 19, name, n);
    c->len += rec;
}

static long do_getdents64(int fd, uint32_t out, uint32_t cap)
{
    fd_entry_t *e = get_fd(fd);
    if (!e)
        return -EBADF;
    if (e->kind != FD_KIND_DIR)
        return -ENOTDIR;
    if (bad_out(out, cap))
        return -EFAULT;
    if (cap > 16384u)
        cap = 16384u;
    /* The callback runs under the filesystem lock, so gather the entries in
     * kernel memory: touching a user page may fault. */
    struct dents_ctx c = { (uint8_t *)kmalloc(cap ? cap : 1u), cap, 0, 0, e->pos, 0 };
    if (!c.buf)
        return -12;                             /* -ENOMEM */
    dents_cb(".", 1, &c);
    dents_cb("..", 1, &c);
    long r = vfs_complete(e->path, "", dents_cb, &c) == 0 ? (long)c.len : -ENOENT;
    if (r == 0 && c.full)
        r = -EINVAL;                            /* buffer too small for one entry */
    if (r > 0) {
        memcpy((void *)(uintptr_t)out, c.buf, c.len);
        e->pos = c.index;
    }
    kfree(c.buf);
    return r;
}

/* ---- poll and select ------------------------------------------------------ */

/* Wait until `scan` reports something, `ticks` pass (-1 = forever) or a signal
 * handler is due. */
static long wait_ready(int (*scan)(void *), void *arg, int32_t ticks)
{
    uint32_t deadline = timer_get_ticks() + (uint32_t)ticks;
    for (;;) {
        int n = scan(arg);
        if (n)
            return n;
        if (ticks >= 0 && (int32_t)(timer_get_ticks() - deadline) >= 0)
            return 0;
        if (sig_interrupted())
            return EINTR_RET;
        task_yield();
    }
}

struct poll_ctx { struct pollfd *p; uint32_t n; };

static int poll_scan(void *arg)
{
    struct poll_ctx *c = (struct poll_ctx *)arg;
    int ready = 0;
    for (uint32_t i = 0; i < c->n; i++) {
        struct pollfd *p = &c->p[i];
        p->revents = 0;
        if (p->fd < 0)
            continue;
        fd_entry_t *e = get_fd(p->fd);
        p->revents = e ? (int16_t)(fd_poll(e) & (p->events | FD_POLLERR | FD_POLLHUP))
                       : FD_POLLNVAL;
        ready += p->revents != 0;
    }
    return ready;
}

static long do_poll(uint32_t ufds, uint32_t n, int32_t ticks)
{
    if (n > TASK_MAX_FDS)
        return -EINVAL;
    if (bad_out(ufds, n * sizeof(struct pollfd)))
        return -EFAULT;
    struct poll_ctx c = { (struct pollfd *)(uintptr_t)ufds, n };
    return wait_ready(poll_scan, &c, ticks);
}

#define SEL_WORDS (TASK_MAX_FDS / 32)
struct sel_ctx { int n; uint32_t in[3][SEL_WORDS], out[3][SEL_WORDS]; };

static int select_scan(void *arg)
{
    static const int wants[3] = {
        FD_POLLIN | FD_POLLHUP | FD_POLLERR, FD_POLLOUT | FD_POLLERR, 0
    };
    struct sel_ctx *c = (struct sel_ctx *)arg;
    int ready = 0;
    memset(c->out, 0, sizeof(c->out));
    for (int fd = 0; fd < c->n; fd++) {
        uint32_t w = (uint32_t)fd / 32u, bit = 1u << (fd & 31);
        if (!((c->in[0][w] | c->in[1][w] | c->in[2][w]) & bit))
            continue;
        fd_entry_t *e = get_fd(fd);
        if (!e)
            return -EBADF;
        int ev = fd_poll(e);
        for (int s = 0; s < 3; s++)
            if ((c->in[s][w] & bit) && (ev & wants[s])) {
                c->out[s][w] |= bit;
                ready++;
            }
    }
    return ready;
}

static long do_select(int n, const uint32_t sets[3], int32_t ticks)
{
    struct sel_ctx c;
    if (n < 0)
        return -EINVAL;
    if (n > TASK_MAX_FDS)
        n = TASK_MAX_FDS;
    uint32_t bytes = (((uint32_t)n + 31u) / 32u) * 4u;
    memset(&c, 0, sizeof(c));
    c.n = n;
    for (int s = 0; s < 3; s++) {
        if (!sets[s])
            continue;
        if (bad_out(sets[s], bytes))
            return -EFAULT;
        memcpy(c.in[s], (const void *)(uintptr_t)sets[s], bytes);
    }
    long r = wait_ready(select_scan, &c, ticks);
    for (int s = 0; r >= 0 && s < 3; s++)
        if (sets[s])
            memcpy((void *)(uintptr_t)sets[s], c.out[s], bytes);
    return r;
}

/* Swap in the mask of ppoll/pselect/sigsuspend.  If a handler runs, its frame
 * carries the old mask; otherwise unsuspend() puts it back. */
static void suspend_mask(uint32_t mask)
{
    task_t *t = task_current();
    t->sig_saved_mask = t->sig_mask;
    t->sig_suspended  = 1;
    t->sig_mask = mask & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
}

static long unsuspend(long r)
{
    task_t *t = task_current();
    if (t->sig_suspended && !(r == EINTR_RET && sig_interrupted())) {
        t->sig_mask = t->sig_saved_mask;
        t->sig_suspended = 0;
    }
    return r;
}

/* ---- signals -------------------------------------------------------------- */

static long do_sigaction(int signo, uint32_t uact, uint32_t uold)
{
    ksigaction_t act, old;
    if ((uact && bad_in(uact, sizeof(act))) || (uold && bad_out(uold, sizeof(old))))
        return -EFAULT;
    if (uact)
        memcpy(&act, (const void *)(uintptr_t)uact, sizeof(act));
    if (sig_action(task_current(), signo, uact ? &act : NULL, &old) != 0)
        return -EINVAL;
    if (uold)
        memcpy((void *)(uintptr_t)uold, &old, sizeof(old));
    return 0;
}

static long do_sigprocmask(int how, uint32_t uset, uint32_t uold)
{
    task_t *t = task_current();
    uint32_t old = t->sig_mask, set = 0;
    if ((uset && bad_in(uset, 8)) || (uold && bad_out(uold, 8)))
        return -EFAULT;
    if (uset) {
        set = *(const uint32_t *)(uintptr_t)uset;
        if (how == 0)      set |= old;
        else if (how == 1) set = old & ~set;
        else if (how != 2) return -EINVAL;
        t->sig_mask = set & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
    }
    if (uold) {
        ((uint32_t *)(uintptr_t)uold)[0] = old;
        ((uint32_t *)(uintptr_t)uold)[1] = 0;
    }
    return 0;
}

static long do_setitimer(int which, uint32_t unew, uint32_t uold)
{
    if (which != 0)
        return -EINVAL;
    if (bad_in(unew, 16) || (uold && bad_out(uold, 16)))
        return -EFAULT;
    const uint32_t *v = (const uint32_t *)(uintptr_t)unew;   /* interval, value */
    if (v[1] >= 1000000u || v[3] >= 1000000u)
        return -EINVAL;
    uint32_t left = sig_set_alarm(task_current(), secs_to_ticks(v[2], v[3] * 1000u),
                                  secs_to_ticks(v[0], v[1] * 1000u));
    if (uold) {
        uint32_t *o = (uint32_t *)(uintptr_t)uold;
        o[0] = o[1] = 0;
        o[2] = left / TIMER_HZ;
        o[3] = (left % TIMER_HZ) * (1000000u / TIMER_HZ);
    }
    return 0;
}

/* ---- processes ------------------------------------------------------------ */

#define CLONE_VM    0x00000100u
#define CLONE_VFORK 0x00004000u

/* posix_spawn asks for CLONE_VM | CLONE_VFORK with a stack of its own.  A plain
 * fork will do: the child only execs, and reports errors through a pipe. */
static long do_clone(registers_t *regs, uint32_t flags, uint32_t stack)
{
    if (flags & ~(0xFFu | CLONE_VM | CLONE_VFORK))
        return -EINVAL;
    if ((flags & CLONE_VM) && !(flags & CLONE_VFORK))
        return -EINVAL;                       /* that would be a thread */
    registers_t child = *regs;
    if (stack)
        child.useresp = stack;
    task_t *t = task_fork(&child);
    return t ? t->pid : -11;
}

static task_t *pid_or_self(int pid)
{
    return pid ? task_by_pid(pid) : task_current();
}

static long do_setpgid(int pid, int pgid)
{
    task_t *me = task_current(), *t = pid_or_self(pid);
    if (!t || (t != me && t->parent_pid != me->pid))
        return -ESRCH;
    if (pgid < 0)
        return -EINVAL;
    if (t->sid == t->pid || t->sid != me->sid)
        return -EPERM;
    t->pgid = pgid ? pgid : t->pid;
    return 0;
}

static long do_setsid(void)
{
    task_t *t = task_current();
    if (t->pgid == t->pid)
        return -EPERM;
    t->pgid = t->sid = t->pid;
    return t->sid;
}

/* An unprivileged task may only pick from the ids it already holds. */
static int id_ok(uint32_t want, uint32_t r, uint32_t e, uint32_t s)
{
    return task_current()->cred.euid == 0 || want == KEEP_ID ||
           want == r || want == e || want == s;
}

static long set_uids(uint32_t r, uint32_t e, uint32_t s)
{
    task_cred_t *c = &task_current()->cred;
    if (!id_ok(r, c->uid, c->euid, c->suid) || !id_ok(e, c->uid, c->euid, c->suid) ||
        !id_ok(s, c->uid, c->euid, c->suid))
        return -EPERM;
    if (r != KEEP_ID) c->uid  = r;
    if (e != KEEP_ID) cred_set_euid(e);
    if (s != KEEP_ID) c->suid = s;
    return 0;
}

static long set_gids(uint32_t r, uint32_t e, uint32_t s)
{
    task_cred_t *c = &task_current()->cred;
    if (!id_ok(r, c->gid, c->egid, c->sgid) || !id_ok(e, c->gid, c->egid, c->sgid) ||
        !id_ok(s, c->gid, c->egid, c->sgid))
        return -EPERM;
    if (r != KEEP_ID) c->gid  = r;
    if (e != KEEP_ID) c->egid = e;
    if (s != KEEP_ID) c->sgid = s;
    return 0;
}

static long put3(uint32_t a, uint32_t b, uint32_t c, uint32_t x, uint32_t y, uint32_t z)
{
    if (bad_out(a, 4) || bad_out(b, 4) || bad_out(c, 4))
        return -EFAULT;
    *(uint32_t *)(uintptr_t)a = x;
    *(uint32_t *)(uintptr_t)b = y;
    *(uint32_t *)(uintptr_t)c = z;
    return 0;
}

static void get_limit(uint32_t which, uint32_t lim[2])
{
    lim[0] = lim[1] = 0xFFFFFFFFu;
    if (which == 3)      lim[0] = lim[1] = USER_STACK_PAGES * 4096u;   /* STACK  */
    else if (which == 4) lim[0] = lim[1] = 0;                          /* CORE   */
    else if (which == 7) lim[0] = lim[1] = TASK_MAX_FDS;               /* NOFILE */
}

static long do_uname(uint32_t out)
{
    static const char *const f[6] = {
        "Linux", "makar", "5.10.0-makar", "Makar " MAKAR_VERSION, "i686", ""
    };
    if (bad_out(out, 6u * 65u))
        return -EFAULT;
    /* configure scripts and libcs switch on these; the ABI is Linux's.  Makar
     * identifies itself in `version`. */
    char *p = (char *)(uintptr_t)out;
    memset(p, 0, 6u * 65u);
    for (int i = 0; i < 6; i++)
        memcpy(p + i * 65, f[i], strlen(f[i]));
    uint32_t got = 0;
    char host[64];
    if (vfs_read_file("/etc/hostname", host, sizeof(host) - 1, &got) == 0 && got) {
        uint32_t n = 0;
        while (n < got && (uint8_t)host[n] > ' ') n++;
        if (n) {
            memset(p + 65, 0, 65);
            memcpy(p + 65, host, n);
        }
    }
    return 0;
}

/* ---- files ---------------------------------------------------------------- */

static long do_readv(registers_t *regs, int fd, uint32_t uiov, uint32_t n)
{
    if (n > 1024u)
        return -EINVAL;
    if (bad_in(uiov, n * 8u))
        return -EFAULT;
    const struct iovec32 *iov = (const struct iovec32 *)(uintptr_t)uiov;
    long total = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!iov[i].len)
            continue;
        long r = syscall_again(regs, SYS_READ, (uint32_t)fd, iov[i].base, iov[i].len);
        if (r < 0)
            return total ? total : r;
        total += r;
        if ((uint32_t)r < iov[i].len)
            break;
        /* Only a file is sure not to block on the next segment. */
        fd_entry_t *e = get_fd(fd);
        if (e && e->kind != FD_KIND_FILE)
            break;
    }
    return total;
}

static int seekable(fd_entry_t *e)
{
    return e->kind == FD_KIND_FILE || e->kind == FD_KIND_BLOCKDEV || e->kind == FD_KIND_DIR;
}

static long do_llseek(registers_t *regs, int fd, uint32_t hi, uint32_t lo,
                      uint32_t out, uint32_t whence)
{
    fd_entry_t *e = get_fd(fd);
    if (!e)
        return -EBADF;
    if (!seekable(e))
        return -ESPIPE;
    if (bad_out(out, 8))
        return -EFAULT;
    if (hi != ((lo & 0x80000000u) ? 0xFFFFFFFFu : 0u))
        return -EINVAL;                         /* nothing here is that large */
    long r;
    if (e->kind == FD_KIND_DIR) {
        if (whence != 0) return -EINVAL;
        e->pos = lo;
        r = (long)lo;
    } else {
        r = syscall_again(regs, SYS_LSEEK, (uint32_t)fd, lo, whence);
        if (r < 0)
            return -EINVAL;
    }
    ((uint32_t *)(uintptr_t)out)[0] = (uint32_t)r;
    ((uint32_t *)(uintptr_t)out)[1] = 0;
    return 0;
}

/* pread and pwrite: the entry may be shared, but nothing else runs between the
 * seek and the seek back that could be told apart from an unlucky race. */
static long do_prw(registers_t *regs, uint32_t nr, int fd, uint32_t buf,
                   uint32_t len, uint32_t off)
{
    fd_entry_t *e = get_fd(fd);
    if (!e)
        return -EBADF;
    if (e->kind != FD_KIND_FILE && e->kind != FD_KIND_BLOCKDEV)
        return -ESPIPE;
    uint32_t pos = e->pos;
    e->pos = off;
    long r = syscall_again(regs, nr, (uint32_t)fd, buf, len);
    e->pos = pos;
    return r;
}

static long do_ftruncate(int fd, uint32_t size)
{
    fd_entry_t *e = get_fd(fd);
    if (!e)
        return -EBADF;
    if (e->kind != FD_KIND_FILE || !e->writable)
        return -EINVAL;
    return fd_truncate(e, size) == 0 ? 0 : -EFBIG;
}

#define W_OK 2

/* access(2).  Files have no modes; see cred.c for who may do what. */
static long do_access(uint32_t upath, uint32_t mode)
{
    const char *path = (const char *)(uintptr_t)upath;
    char abs[VFS_PATH_MAX];
    vfs_stat_info_t si;
    if (!uaccess_str_ok(upath))
        return -EFAULT;
    vfs_abspath(path, abs);
    if (!cred_may_access(abs, 0))
        return -EACCES;
    if (vfs_stat(abs, &si) != 0)
        return -ENOENT;
    return (mode & W_OK) && !cred_may_access(abs, 1) ? -EACCES : 0;
}

/* Owners aren't stored either, except for ptys: an SSH server gives the terminal it
 * opened to the user who logged in. */
static long do_chown(uint32_t upath, uint32_t uid)
{
    long r = do_access(upath, 0);
    if (r)
        return r;
    if (task_current()->cred.euid != 0)
        return -EPERM;
    char abs[VFS_PATH_MAX];
    vfs_abspath((const char *)(uintptr_t)upath, abs);
    int n = pty_number(abs);
    if (n >= 0 && uid != KEEP_ID)
        pty_set_owner(n, uid);
    return 0;
}

static long do_readlink(uint32_t upath, uint32_t out, uint32_t size)
{
    static const char self_fd[] = "/proc/self/fd/";     /* ttyname() reads these */
    const char *path = (const char *)(uintptr_t)upath;
    char target[VFS_PATH_MAX];
    if (uaccess_str_ok(upath) && strncmp(path, self_fd, sizeof(self_fd) - 1u) == 0) {
        int fd = 0;
        const char *p = path + sizeof(self_fd) - 1u;
        for (; *p >= '0' && *p <= '9' && fd < 1000; p++)
            fd = fd * 10 + (*p - '0');
        fd_entry_t *e = get_fd(fd);
        if (*p || !e || !fd_path(e, target))
            return -ENOENT;
        uint32_t n = (uint32_t)strlen(target);
        if (n > size)
            n = size;
        if (bad_out(out, n))
            return -EFAULT;
        memcpy((void *)(uintptr_t)out, target, n);
        return (long)n;
    }
    long r = do_access(upath, 0);
    return r ? r : -EINVAL;                     /* exists, and is not a link */
}

static long do_getcwd(uint32_t out, uint32_t size)
{
    const char *cwd = vfs_getcwd();
    uint32_t n = (uint32_t)strlen(cwd) + 1u;
    if (n > size)
        return -ERANGE;
    if (bad_out(out, n))
        return -EFAULT;
    memcpy((void *)(uintptr_t)out, cwd, n);
    return (long)n;
}

static long do_dup3(int oldfd, int newfd, uint32_t flags)
{
    fd_table_t *tbl = task_current()->fd_table;
    if (oldfd == newfd)
        return -EINVAL;
    int fd = fd_dup2(tbl, oldfd, newfd);
    if (fd < 0)
        return -EBADF;
    tbl->cloexec[fd] = (flags & O_CLOEXEC) ? 1 : 0;
    return fd;
}

static long do_pipe2(registers_t *regs, uint32_t out, uint32_t flags)
{
    long r = syscall_again(regs, SYS_PIPE, out, 0, 0);
    if (r < 0)
        return r == -EFAULT ? r : -EMFILE;
    const int *p = (const int *)(uintptr_t)out;
    for (int i = 0; i < 2; i++) {
        if (flags & O_CLOEXEC)        task_current()->fd_table->cloexec[p[i]] = 1;
        if (flags & FD_FLAG_NONBLOCK) get_fd(p[i])->flags |= FD_FLAG_NONBLOCK;
    }
    return 0;
}

/* ---- time ----------------------------------------------------------------- */

static long do_nanosleep(uint32_t req, uint32_t rem, uint32_t start)
{
    if (bad_in(req, 8))
        return -EFAULT;
    const uint32_t *ts = (const uint32_t *)(uintptr_t)req;
    if ((int32_t)ts[0] < 0 || ts[1] >= 1000000000u)
        return -EINVAL;
    uint32_t end = start + secs_to_ticks(ts[0], ts[1]);
    long r = sleep_until(end);
    if (r && rem) {
        int32_t left = (int32_t)(end - timer_get_ticks());
        if (left < 0) left = 0;
        if (bad_out(rem, 8))
            return -EFAULT;
        ((uint32_t *)(uintptr_t)rem)[0] = (uint32_t)left / TIMER_HZ;
        ((uint32_t *)(uintptr_t)rem)[1] = ((uint32_t)left % TIMER_HZ) * (1000000000u / TIMER_HZ);
    }
    return r;
}

static long do_clock_gettime64(registers_t *regs, uint32_t clk, uint32_t out)
{
    if (bad_out(out, 16))
        return -EFAULT;
    long r = syscall_again(regs, SYS_CLOCK_GETTIME, clk, out, 0);
    if (r < 0)
        return -EINVAL;
    uint32_t *ts = (uint32_t *)(uintptr_t)out;  /* {sec, nsec} -> 64-bit each */
    ts[2] = ts[1];
    ts[1] = ts[3] = 0;
    return 0;
}

/* Ticks to wait for a {sec, sub} timeout; -1 (forever) for NULL. */
static long timeout_ticks(uint32_t uts, uint32_t nsec_per_unit, int32_t *ticks)
{
    *ticks = -1;
    if (!uts)
        return 0;
    if (bad_in(uts, 8))
        return -EFAULT;
    const uint32_t *ts = (const uint32_t *)(uintptr_t)uts;
    if ((int32_t)ts[0] < 0 || ts[1] >= 1000000000u / nsec_per_unit)
        return -EINVAL;
    *ticks = (int32_t)secs_to_ticks(ts[0], ts[1] * nsec_per_unit);
    return 0;
}

/* ---- dispatch ------------------------------------------------------------- */

long syscall_linux(registers_t *regs)
{
    task_t  *t = task_current();
    uint32_t a = regs->ebx, b = regs->ecx, c = regs->edx, d = regs->esi, e = regs->edi;
    int32_t  ticks;
    long     r;

    if (!t || !t->fd_table)
        return -ENOSYS;

    switch (regs->eax) {
    /* processes */
    case SYS_VFORK:       return do_clone(regs, 0, 0);
    case SYS_CLONE:       return do_clone(regs, a, b);
    case SYS_GETTID:      return t->pid;
    case SYS_TKILL:       return syscall_again(regs, SYS_KILL, a, b, 0);
    case SYS_TGKILL:      return syscall_again(regs, SYS_KILL, b, c, 0);
    case SYS_SETPGID:     return do_setpgid((int)a, (int)b);
    case SYS_GETPGRP:     return t->pgid;
    case SYS_GETPGID:     t = pid_or_self((int)a); return t ? t->pgid : -ESRCH;
    case SYS_GETSID:      t = pid_or_self((int)a); return t ? t->sid : -ESRCH;
    case SYS_SETSID:      return do_setsid();
    case SYS_UNAME:       return do_uname(a);
    case SYS_UMASK:       r = (long)t->umask; t->umask = a & 0777u; return r;
    case SYS_UGETRLIMIT:
        if (bad_out(b, 8)) return -EFAULT;
        get_limit(a, (uint32_t *)(uintptr_t)b);
        return 0;
    case SYS_PRLIMIT64: {
        uint32_t lim[2];
        if (a && a != (uint32_t)t->pid) return -ESRCH;
        if (!d) return 0;                       /* setting one: accepted, unused */
        if (bad_out(d, 16)) return -EFAULT;
        get_limit(b, lim);
        uint32_t *o = (uint32_t *)(uintptr_t)d;
        o[0] = lim[0]; o[1] = lim[0] == 0xFFFFFFFFu ? 0xFFFFFFFFu : 0;
        o[2] = lim[1]; o[3] = lim[1] == 0xFFFFFFFFu ? 0xFFFFFFFFu : 0;
        return 0;
    }

    /* ids */
    case SYS_GETUID:  case SYS_GETUID32:   return (long)t->cred.uid;
    case SYS_GETEUID: case SYS_GETEUID32:  return (long)t->cred.euid;
    case SYS_GETGID:  case SYS_GETGID32:   return (long)t->cred.gid;
    case SYS_GETEGID: case SYS_GETEGID32:  return (long)t->cred.egid;
    case SYS_SETUID:  case SYS_SETUID32:
        return t->cred.euid == 0 ? set_uids(a, a, a) : set_uids(KEEP_ID, a, KEEP_ID);
    case SYS_SETGID:  case SYS_SETGID32:
        return t->cred.euid == 0 ? set_gids(a, a, a) : set_gids(KEEP_ID, a, KEEP_ID);
    case SYS_SETREUID32:  return set_uids(a, b, b);
    case SYS_SETREGID32:  return set_gids(a, b, b);
    case SYS_SETRESUID32: return set_uids(a, b, c);
    case SYS_SETRESGID32: return set_gids(a, b, c);
    case SYS_GETRESUID32: return put3(a, b, c, t->cred.uid, t->cred.euid, t->cred.suid);
    case SYS_GETRESGID32: return put3(a, b, c, t->cred.gid, t->cred.egid, t->cred.sgid);
    case SYS_GETGROUPS32: return 0;             /* no supplementary groups */
    case SYS_SETGROUPS32: return t->cred.euid == 0 ? 0 : -EPERM;

    /* signals */
    case SYS_RT_SIGACTION:   return do_sigaction((int)a, b, c);
    case SYS_RT_SIGPROCMASK: return do_sigprocmask((int)a, b, c);
    case SYS_RT_SIGPENDING:
        if (bad_out(a, 8)) return -EFAULT;
        ((uint32_t *)(uintptr_t)a)[0] = t->sig_pending & t->sig_mask;
        ((uint32_t *)(uintptr_t)a)[1] = 0;
        return 0;
    case SYS_RT_SIGSUSPEND:
        if (bad_in(a, 8)) return -EFAULT;
        suspend_mask(*(const uint32_t *)(uintptr_t)a);
        while (!sig_interrupted()) task_yield();
        return EINTR_RET;
    case SYS_PAUSE:
        while (!sig_interrupted()) task_yield();
        return EINTR_RET;
    case SYS_ALARM:
        return (long)((sig_set_alarm(t, secs_to_ticks(a, 0), 0) + TIMER_HZ - 1u) / TIMER_HZ);
    case SYS_SETITIMER:   return do_setitimer((int)a, b, c);

    /* waiting */
    case SYS_POLL:
        if ((int32_t)c < 0) ticks = -1;
        else ticks = (int32_t)secs_to_ticks(c / 1000u, (c % 1000u) * 1000000u);
        return do_poll(a, b, ticks);
    case SYS_PPOLL:
        if ((r = timeout_ticks(c, 1u, &ticks)) != 0) return r;
        if (d) {
            if (bad_in(d, 8)) return -EFAULT;
            suspend_mask(*(const uint32_t *)(uintptr_t)d);
        }
        return unsuspend(do_poll(a, b, ticks));
    case SYS_NEWSELECT: {
        const uint32_t sets[3] = { b, c, d };
        if ((r = timeout_ticks(e, 1000u, &ticks)) != 0) return r;
        return do_select((int)a, sets, ticks);
    }
    case SYS_PSELECT6: {
        const uint32_t sets[3] = { b, c, d };
        if ((r = timeout_ticks(e, 1u, &ticks)) != 0) return r;
        if (regs->ebp) {                        /* { const sigset_t *, size } */
            if (bad_in(regs->ebp, 8)) return -EFAULT;
            uint32_t set = *(const uint32_t *)(uintptr_t)regs->ebp;
            if (set) {
                if (bad_in(set, 8)) return -EFAULT;
                suspend_mask(*(const uint32_t *)(uintptr_t)set);
            }
        }
        return unsuspend(do_select((int)a, sets, ticks));
    }

    /* time */
    case SYS_TIME: {
        uint32_t now = 0;
        rtc_unix_time(&now);
        if (a) {
            if (bad_out(a, 4)) return -EFAULT;
            *(uint32_t *)(uintptr_t)a = now;
        }
        return (long)now;
    }
    case SYS_NANOSLEEP:       return do_nanosleep(a, b, timer_get_ticks());
    case SYS_CLOCK_NANOSLEEP:
        if (!(b & 1u)) return do_nanosleep(c, d, timer_get_ticks());
        /* TIMER_ABSTIME: ticks count from boot, as CLOCK_MONOTONIC does. */
        return a == CLOCK_MONOTONIC ? do_nanosleep(c, 0, 0) : -EINVAL;
    case SYS_CLOCK_GETTIME64: return do_clock_gettime64(regs, a, b);
    case SYS_CLOCK_GETRES:
        if (a > CLOCK_MONOTONIC) return -EINVAL;
        if (b) {
            if (bad_out(b, 8)) return -EFAULT;
            ((uint32_t *)(uintptr_t)b)[0] = 0;
            ((uint32_t *)(uintptr_t)b)[1] = 1000000000u / TIMER_HZ;
        }
        return 0;

    /* files by path */
    case SYS_STAT64: case SYS_LSTAT64:
        return uaccess_str_ok(a) ? do_stat64(a, b) : -EFAULT;
    case SYS_FSTATAT64:
        if (!uaccess_str_ok(b)) return -EFAULT;
        if ((d & AT_EMPTY_PATH) && !*(const char *)(uintptr_t)b)
            return do_fstat64((int)a, c);
        return (r = bad_at((int)a, b)) ? r : do_stat64(b, c);
    case SYS_ACCESS:      return do_access(a, b);
    case SYS_FACCESSAT:   return (r = bad_at((int)a, b)) ? r : do_access(b, c);
    case SYS_CHMOD:       return do_access(a, W_OK);
    case SYS_FCHMODAT:    return (r = bad_at((int)a, b)) ? r : do_access(b, W_OK);
    case SYS_CHOWN32: case SYS_LCHOWN32:
        return do_chown(a, b);
    case SYS_READLINK:    return do_readlink(a, b, c);
    case SYS_READLINKAT:  return (r = bad_at((int)a, b)) ? r : do_readlink(b, c, d);
    case SYS_OPENAT:
        return (r = bad_at((int)a, b)) ? r : syscall_again(regs, SYS_OPEN, b, c, d);
    case SYS_MKDIRAT:
        return (r = bad_at((int)a, b)) ? r : syscall_again(regs, SYS_MKDIR, b, c, 0);
    case SYS_UNLINKAT:
        return (r = bad_at((int)a, b)) ? r
             : syscall_again(regs, (c & AT_REMOVEDIR) ? SYS_RMDIR : SYS_UNLINK, b, 0, 0);
    case SYS_RENAMEAT2:
        if (e) return -EINVAL;
        /* fall through */
    case SYS_RENAMEAT:
        if ((r = bad_at((int)a, b)) != 0 || (r = bad_at((int)c, d)) != 0) return r;
        return syscall_again(regs, SYS_RENAME, b, d, 0);
    case SYS_LINUX_GETCWD: return do_getcwd(a, b);

    /* files by descriptor */
    case SYS_FSTAT64:     return do_fstat64((int)a, b);
    case SYS_GETDENTS64:  return do_getdents64((int)a, b, c);
    case SYS_FCNTL64:     return syscall_again(regs, SYS_FCNTL, a, b, c);
    case SYS_LLSEEK:      return do_llseek(regs, (int)a, b, c, d, e);
    case SYS_READV:       return do_readv(regs, (int)a, b, c);
    case SYS_PREAD64:     return do_prw(regs, SYS_READ, (int)a, b, c, d);
    case SYS_PWRITE64:    return do_prw(regs, SYS_WRITE, (int)a, b, c, d);
    case SYS_FTRUNCATE: case SYS_FTRUNCATE64:
        return do_ftruncate((int)a, b);
    case SYS_FSYNC: case SYS_FDATASYNC:
        return fd_sync(get_fd((int)a)) == 0 ? 0 : -EBADF;
    case SYS_SYNC:        return 0;             /* writes reach the disk on close */
    case SYS_FCHMOD: case SYS_FCHOWN32:
        return get_fd((int)a) ? 0 : -EBADF;
    case SYS_FCHDIR: {
        fd_entry_t *dir = get_fd((int)a);
        if (!dir) return -EBADF;
        if (dir->kind != FD_KIND_DIR) return -ENOTDIR;
        return vfs_cd(dir->path) == 0 ? 0 : -ENOENT;
    }
    case SYS_DUP3:        return do_dup3((int)a, (int)b, c);
    case SYS_PIPE2:       return do_pipe2(regs, a, b);

    case SYS_MADVISE:     return 0;             /* only ever a hint */

    case SYS_SOCKETCALL:  case SYS_SOCKET:      case SYS_SOCKETPAIR:
    case SYS_BIND:        case SYS_CONNECT:     case SYS_LISTEN:
    case SYS_ACCEPT4:     case SYS_GETSOCKOPT:  case SYS_SETSOCKOPT:
    case SYS_GETSOCKNAME: case SYS_GETPEERNAME: case SYS_SENDTO:
    case SYS_SENDMSG:     case SYS_RECVFROM:    case SYS_RECVMSG:
    case SYS_SOCK_SHUTDOWN:
        return syscall_socket(regs);
    default:              return -ENOSYS;
    }
}
