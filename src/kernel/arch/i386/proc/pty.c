/*
 * pty.c - termios, the line discipline and pseudo-terminals.  See kernel/pty.h.
 *
 * Input is stored exactly as it arrives.  Line editing and echo happen when a
 * program reads (or polls), not when a key is pressed.  That way the mode in
 * force is the reader's, and SYS_GETKEY can take keys from a terminal that is in
 * line mode without them being echoed first.  Ctrl-C and the like can't wait for
 * a reader, so they act on arrival.
 */
#include <kernel/pty.h>
#include <kernel/heap.h>
#include <kernel/keyboard.h>
#include <kernel/signal.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/timer.h>
#include <kernel/tty.h>
#include <kernel/uaccess.h>
#include <kernel/vtty.h>
#include <makar_abi.h>
#include <string.h>

#define EIO     5
#define EPERM   1
#define EAGAIN 11
#define EFAULT 14
#define EINVAL 22
#define ENOTTY 25
#define ENOSPC 28
#define ENXIO   6
#define EACCES  13

#define IN_CAP    1024u         /* powers of two */
#define OUT_CAP   4096u
#define LINE_CAP  1024u

typedef struct {
    struct termios tio;
    struct winsize ws;
    int      console;
    int      masters, slaves;
    int      had_slave;         /* the master reads EIO only after one came and went */
    int      pgrp, sid;         /* foreground group, controlling session; 0 = none */
    uint32_t in_head, in_tail;
    uint32_t out_head, out_tail;
    uint32_t line_len, line_pos;
    int      line_ready;        /* a whole line, or Ctrl-D, is waiting in `line` */
    uint32_t uid;               /* the user who may open the slave */
    uint8_t  in[IN_CAP];
    uint8_t  line[LINE_CAP];
    uint8_t *out;               /* OUT_CAP bytes; ptys only */
} tty_t;

static tty_t *s_pty[PTY_MAX];              /* allocated once, then reused */
static tty_t  s_console[VTTY_MAX + 1];     /* the last is for tasks with no VT */

static const struct termios s_default = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = B38400 | CS8 | CREAD | HUPCL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN,
    .c_cc = { [VINTR] = 3, [VQUIT] = 28, [VERASE] = 127, [VKILL] = 21, [VEOF] = 4,
              [VMIN] = 1, [VSTART] = 17, [VSTOP] = 19, [VSUSP] = 26,
              [VREPRINT] = 18, [VWERASE] = 23, [VLNEXT] = 22 },
};

/* ---- finding the terminal ------------------------------------------------- */

static int console_index(const task_t *t)
{
    return t && t->tty >= 0 && t->tty < VTTY_MAX ? t->tty : VTTY_MAX;
}

static tty_t *console_of(const task_t *t)
{
    tty_t *c = &s_console[console_index(t)];
    if (!c->console) {
        c->tio = s_default;
        c->console = 1;
    }
    return c;
}

int tty_console_isig(const task_t *t)
{
    const tty_t *c = &s_console[console_index(t)];
    return !c->console || (c->tio.c_lflag & ISIG);
}

static tty_t *tty_of(const fd_entry_t *e)
{
    switch (e->kind) {
    case FD_KIND_PTY:        return s_pty[e->pty];
    case FD_KIND_KEYBOARD:
    case FD_KIND_VGA:
    case FD_KIND_VGA_SERIAL: return console_of(task_current());
    default:                 return NULL;
    }
}

/* ---- queues ---------------------------------------------------------------- */

static uint32_t in_used(const tty_t *t)   { return t->in_head - t->in_tail; }
static uint32_t out_used(const tty_t *t)  { return t->out_head - t->out_tail; }

static void in_put(tty_t *t, uint8_t c)
{
    if (in_used(t) < IN_CAP)
        t->in[t->in_head++ % IN_CAP] = c;
}

/* What terminals send for each special key. */
static const struct { uint8_t key; char seq[6]; } s_keys[] = {
#define X(key, seq) { key, seq },
    MAKAR_KEY_SEQUENCES(X)
#undef X
};

/* Queue the next console key, as the bytes a terminal would send. */
static void console_fill(tty_t *t)
{
    while (t->console && in_used(t) == 0) {
        uint8_t k = keyboard_poll();
        if (k == 0)
            return;
        if (k == '\n') {
            in_put(t, '\r');
        } else if (k == '\b') {
            in_put(t, 127);
        } else if (k < 0x80) {
            in_put(t, k);
        } else {
            for (unsigned i = 0; i < sizeof(s_keys) / sizeof(s_keys[0]); i++) {
                if (s_keys[i].key != k)
                    continue;
                in_put(t, 27);
                for (const char *s = s_keys[i].seq; *s; s++)
                    in_put(t, (uint8_t)*s);
            }
        }
    }
}

/* Take one byte, with the input translations applied.  0 if there is none. */
static int in_get(tty_t *t, uint8_t *c)
{
    while (in_used(t)) {
        uint8_t b = t->in[t->in_tail++ % IN_CAP];
        if (t->tio.c_iflag & ISTRIP)
            b &= 0x7F;
        if (b == '\r') {
            if (t->tio.c_iflag & IGNCR)
                continue;
            if (t->tio.c_iflag & ICRNL)
                b = '\n';
        } else if (b == '\n' && (t->tio.c_iflag & INLCR)) {
            b = '\r';
        }
        *c = b;
        return 1;
    }
    return 0;
}

static uint32_t out_room(const tty_t *t)
{
    return t->console ? 2u : OUT_CAP - out_used(t);
}

/* Print one byte on the terminal.  The caller has checked for room for two. */
static void out_put(tty_t *t, uint8_t c)
{
    if (t->console) {
        t_putchar((char)c);
        return;
    }
    if (c == '\n' && (t->tio.c_oflag & OPOST) && (t->tio.c_oflag & ONLCR))
        t->out[t->out_head++ % OUT_CAP] = '\r';
    t->out[t->out_head++ % OUT_CAP] = c;
}

/* ---- line editing and echo -------------------------------------------------- */

static void echo_raw(tty_t *t, uint8_t c)
{
    if (out_room(t) >= 2)       /* otherwise nobody is looking */
        out_put(t, c);
}

static int is_ctl(const tty_t *t, uint8_t c)
{
    return (t->tio.c_lflag & ECHOCTL) && (c < 32 || c == 127) && c != '\n' && c != '\t';
}

static void echo(tty_t *t, uint8_t c)
{
    if (!(t->tio.c_lflag & ECHO)) {
        if (c == '\n' && (t->tio.c_lflag & ECHONL))
            echo_raw(t, c);
        return;
    }
    if (is_ctl(t, c)) {
        echo_raw(t, '^');
        c ^= 0x40;
    }
    echo_raw(t, c);
}

static void rub_out(tty_t *t)
{
    uint8_t c = t->line[--t->line_len];
    if (!(t->tio.c_lflag & ECHO))
        return;
    for (int n = is_ctl(t, c) ? 2 : 1; n > 0; n--) {
        echo_raw(t, '\b');
        echo_raw(t, ' ');
        echo_raw(t, '\b');
    }
}

static int cc_is(const tty_t *t, int which, uint8_t c)
{
    return c && t->tio.c_cc[which] == c;
}

/* The signal `c` stands for, or 0. */
static int signal_for(const tty_t *t, uint8_t c)
{
    if (!(t->tio.c_lflag & ISIG))
        return 0;
    return cc_is(t, VINTR, c) ? SIGINT
         : cc_is(t, VQUIT, c) ? SIGQUIT
         : cc_is(t, VSUSP, c) ? SIGTSTP : 0;
}

static void drop_input(tty_t *t)
{
    t->in_tail = t->in_head;
    t->line_len = t->line_pos = 0;
    t->line_ready = 0;
}

/* Line mode: edit queued input until a line is complete. */
static void edit_line(tty_t *t)
{
    uint8_t c;
    while (!t->line_ready && in_get(t, &c)) {
        if (signal_for(t, c)) {         /* console only: the keyboard sent it */
            echo(t, c);
            echo(t, '\n');
            t->line_len = 0;
        } else if (cc_is(t, VERASE, c) || c == '\b') {
            if (t->line_len)
                rub_out(t);
        } else if (cc_is(t, VKILL, c)) {
            while (t->line_len)
                rub_out(t);
        } else if (cc_is(t, VWERASE, c) && (t->tio.c_lflag & IEXTEN)) {
            while (t->line_len && t->line[t->line_len - 1] == ' ')
                rub_out(t);
            while (t->line_len && t->line[t->line_len - 1] != ' ')
                rub_out(t);
        } else if (cc_is(t, VEOF, c)) {
            t->line_ready = 1;
        } else if (c == '\n' || cc_is(t, VEOL, c)) {
            t->line[t->line_len++] = c;
            echo(t, c);
            t->line_ready = 1;
        } else if (t->line_len < LINE_CAP - 1u) {
            t->line[t->line_len++] = c;
            echo(t, c);
        }
    }
}

static uint32_t take_line(tty_t *t, uint8_t *buf, uint32_t len)
{
    uint32_t n = t->line_len - t->line_pos;
    if (n > len)
        n = len;
    memcpy(buf, t->line + t->line_pos, n);
    t->line_pos += n;
    if (t->line_pos == t->line_len) {
        t->line_len = t->line_pos = 0;
        t->line_ready = 0;
    }
    return n;
}

/* ---- signals ----------------------------------------------------------------- */

static void signal_group(int pgrp, int signo)
{
    for (int i = 1; pgrp > 0 && i < task_count(); i++) {
        task_t *p = task_get(i);
        if (p && p->pgid == pgrp && p->state != TASK_DEAD && p->state != TASK_ZOMBIE)
            sig_send(p, signo);
    }
}

static void signal_session(int sid, int signo)
{
    for (int i = 1; sid > 0 && i < task_count(); i++) {
        task_t *p = task_get(i);
        if (p && p->sid == sid && p->state != TASK_DEAD && p->state != TASK_ZOMBIE)
            sig_send(p, signo);
    }
}

/* ---- opening and closing ------------------------------------------------------- */

int pty_exists(int n)
{
    return n >= 0 && n < PTY_MAX && s_pty[n] && s_pty[n]->masters > 0;
}

int pty_number(const char *path)
{
    if (strncmp(path, "/dev/pts/", 9) != 0 || !path[9])
        return -1;
    int n = 0;
    for (const char *p = path + 9; *p; p++) {
        if (*p < '0' || *p > '9' || n >= PTY_MAX)
            return -1;
        n = n * 10 + (*p - '0');
    }
    return n;
}

uint32_t pty_owner(int n) { return pty_exists(n) ? s_pty[n]->uid : 0; }

int pty_set_owner(int n, uint32_t uid)
{
    if (!pty_exists(n))
        return -1;
    s_pty[n]->uid = uid;
    return 0;
}

int pty_open_master(fd_entry_t *e)
{
    for (int n = 0; n < PTY_MAX; n++) {
        if (!s_pty[n]) {
            tty_t *fresh = (tty_t *)kmalloc(sizeof(tty_t));
            uint8_t *out = (uint8_t *)kmalloc(OUT_CAP);
            if (!fresh || !out) {
                kfree(fresh);
                kfree(out);
                return -ENOSPC;
            }
            memset(fresh, 0, sizeof(*fresh));
            fresh->out = out;
            preempt_disable();
            if (!s_pty[n]) {
                s_pty[n] = fresh;
                fresh = NULL;
            }
            preempt_enable();
            if (fresh) {
                kfree(fresh);
                kfree(out);
            }
        }
        preempt_disable();
        tty_t *t = s_pty[n];
        if (t->masters == 0 && t->slaves == 0) {
            uint8_t *out = t->out;
            memset(t, 0, sizeof(*t));
            t->out = out;
            t->tio = s_default;
            t->masters = 1;
            t->uid = task_current()->cred.euid;
            preempt_enable();
            e->kind = FD_KIND_PTY;
            e->pty = n;
            e->pty_is_master = 1;
            return 0;
        }
        preempt_enable();
    }
    return -ENOSPC;
}

static void take_ctty(tty_t *t)
{
    task_t *me = task_current();
    t->sid  = me->sid;
    t->pgrp = me->pgid;
}

static tty_t *session_pty(int sid, int *index)
{
    for (int n = 0; sid > 0 && n < PTY_MAX; n++) {
        if (pty_exists(n) && s_pty[n]->sid == sid) {
            if (index)
                *index = n;
            return s_pty[n];
        }
    }
    return NULL;
}

int pty_open_slave(fd_entry_t *e, int n, int ctty)
{
    task_t *me = task_current();
    preempt_disable();
    if (!pty_exists(n)) {
        preempt_enable();
        return -EIO;
    }
    tty_t *t = s_pty[n];
    if (me->cred.euid != 0 && me->cred.euid != t->uid) {
        preempt_enable();
        return -EACCES;
    }
    t->slaves++;
    t->had_slave = 1;
    if (ctty && me->sid == me->pid && t->sid == 0 && !session_pty(me->sid, NULL))
        take_ctty(t);
    preempt_enable();
    e->kind = FD_KIND_PTY;
    e->pty = n;
    e->pty_is_master = 0;
    return 0;
}

int tty_open_current(fd_entry_t *e)
{
    int n;
    task_t *me = task_current();
    if (session_pty(me->sid, &n))
        return pty_open_slave(e, n, 0);
    if (me->tty < 0 || me->cred.euid != 0)      /* the consoles are root's */
        return -ENXIO;
    e->kind = FD_KIND_KEYBOARD;
    return 0;
}

void pty_ref(const fd_entry_t *e, int delta)
{
    tty_t *t = s_pty[e->pty];
    preempt_disable();
    int *count = e->pty_is_master ? &t->masters : &t->slaves;
    if (delta > 0 || *count > 0)
        *count += delta;
    if (e->pty_is_master && t->masters == 0) {      /* the terminal has gone */
        signal_session(t->sid, SIGHUP);
        t->sid = t->pgrp = 0;
    }
    preempt_enable();
}

/* ---- read ------------------------------------------------------------------------ */

static long master_read(tty_t *t, int nonblock, uint8_t *buf, uint32_t len)
{
    for (;;) {
        preempt_disable();
        uint32_t n = out_used(t);
        if (n > len)
            n = len;
        for (uint32_t i = 0; i < n; i++)
            buf[i] = t->out[t->out_tail++ % OUT_CAP];
        int gone = t->had_slave && t->slaves == 0;
        preempt_enable();
        if (n)
            return (long)n;
        if (gone)
            return -EIO;                /* as Linux: every slave is closed */
        if (nonblock)
            return -EAGAIN;
        if (sig_interrupted())
            return ERESTARTSYS_RET;
        task_yield();
    }
}

static long slave_read(tty_t *t, int nonblock, uint8_t *buf, uint32_t len)
{
    uint32_t start = timer_get_ticks();
    for (;;) {
        uint32_t n = 0;
        console_fill(t);
        preempt_disable();
        int canon = (t->tio.c_lflag & ICANON) != 0;
        if (canon)
            edit_line(t);
        /* Leaving line mode hands over a half-typed line. */
        int ready = t->line_ready || (!canon && t->line_len > t->line_pos);
        if (ready)
            n = take_line(t, buf, len);
        else if (!canon)
            while (n < len && in_get(t, &buf[n]))
                n++;
        int gone = !t->console && t->masters == 0;
        preempt_enable();
        if (ready || n)
            return (long)n;
        if (gone)
            return 0;
        if (nonblock)
            return -EAGAIN;
        if (!canon && t->tio.c_cc[VMIN] == 0 &&
            timer_get_ticks() - start >= (uint32_t)t->tio.c_cc[VTIME] * TIMER_HZ / 10u)
            return 0;
        if (sig_interrupted())
            return ERESTARTSYS_RET;
        /* More console keys may be queued behind the one just edited. */
        if (t->console && keyboard_has_input())
            continue;
        if (t->console)
            keyboard_idle();
        task_yield();
    }
}

long tty_read(fd_entry_t *e, void *buf, uint32_t len)
{
    tty_t *t = tty_of(e);
    int nonblock = (e->flags & FD_FLAG_NONBLOCK) != 0;
    return e->kind == FD_KIND_PTY && e->pty_is_master
         ? master_read(t, nonblock, (uint8_t *)buf, len)
         : slave_read(t, nonblock, (uint8_t *)buf, len);
}

/* ---- write ------------------------------------------------------------------------ */

/* Queue one typed byte.  0 if there is no room. */
static int type_byte(tty_t *t, uint8_t c)
{
    int signo = signal_for(t, c);
    if (signo) {
        if (!(t->tio.c_lflag & NOFLSH))
            drop_input(t);
        echo(t, c);
        signal_group(t->pgrp, signo);
        return 1;
    }
    if (in_used(t) == IN_CAP)
        return 0;
    in_put(t, c);
    return 1;
}

long tty_write(fd_entry_t *e, const void *vbuf, uint32_t len)
{
    const uint8_t *buf = (const uint8_t *)vbuf;
    tty_t *t = s_pty[e->pty];
    uint32_t done = 0;
    while (done < len) {
        uint32_t before = done;
        preempt_disable();
        int gone = !e->pty_is_master && t->masters == 0;
        for (int i = 0; !gone && i < 256 && done < len; i++) {
            if (e->pty_is_master) {
                if (!type_byte(t, buf[done]))
                    break;
            } else {
                if (out_room(t) < 2)
                    break;
                out_put(t, buf[done]);
            }
            done++;
        }
        preempt_enable();
        if (gone)
            return done ? (long)done : -EIO;
        if (done != before)
            continue;
        if (e->flags & FD_FLAG_NONBLOCK)
            return done ? (long)done : -EAGAIN;
        if (sig_interrupted())
            return done ? (long)done : ERESTARTSYS_RET;
        task_yield();
    }
    return (long)done;
}

int tty_uses_readline(const fd_entry_t *e)
{
    const tty_t *t = tty_of(e);
    return t->console && (t->tio.c_lflag & (ICANON | ECHO)) == (ICANON | ECHO) &&
           in_used(t) == 0 && t->line_len == 0 && !t->line_ready;
}

int tty_poll(const fd_entry_t *e)
{
    tty_t *t = tty_of(e);
    int r;
    if (tty_uses_readline(e))
        return (keyboard_has_input() ? FD_POLLIN : 0) | FD_POLLOUT;
    if (e->kind == FD_KIND_PTY && e->pty_is_master) {
        r = (out_used(t) ? FD_POLLIN : 0) | (in_used(t) < IN_CAP ? FD_POLLOUT : 0);
        return t->had_slave && t->slaves == 0 ? r | FD_POLLHUP : r;
    }
    console_fill(t);
    preempt_disable();
    if (t->tio.c_lflag & ICANON) {
        edit_line(t);
        r = t->line_ready ? FD_POLLIN : 0;
    } else {
        r = in_used(t) || t->line_len > t->line_pos ? FD_POLLIN : 0;
    }
    if (out_room(t) >= 2)
        r |= FD_POLLOUT;
    if (!t->console && t->masters == 0)
        r |= FD_POLLIN | FD_POLLHUP;
    preempt_enable();
    return r;
}

/* ---- SYS_GETKEY -------------------------------------------------------------------- */

/* Turn the escape sequence at the front of the queue into a KEY_* value.  0 if it
 * isn't complete yet; otherwise *used is its length and the result the key, or
 * -1 for one Makar has no name for. */
static int decode_key(const tty_t *t, uint32_t *used)
{
    char s[8];
    uint32_t n = in_used(t) - 1u;       /* after the ESC */
    if (n > sizeof(s) - 1u)
        n = sizeof(s) - 1u;
    for (uint32_t i = 0; i < n; i++)
        s[i] = (char)t->in[(t->in_tail + 1u + i) % IN_CAP];
    if (n < 2)
        return 0;
    uint32_t end = 1;                   /* index of the final byte */
    if (s[0] == '[')
        while (end < n && (s[end] < 0x40 || s[end] > 0x7E))
            end++;
    if (end == n && n < sizeof(s) - 1u)
        return 0;
    if (end == n)
        end--;                          /* too long: swallow what we have */
    s[end + 1u] = '\0';
    *used = end + 2u;
    if (s[0] == 'O' && strchr("ABCDHF", s[1]))
        s[0] = '[';                     /* the same keys in "application" mode */
    if (strcmp(s, "[1~") == 0) return KEY_HOME;
    if (strcmp(s, "[4~") == 0) return KEY_END;
    for (unsigned i = 0; i < sizeof(s_keys) / sizeof(s_keys[0]); i++)
        if (strcmp(s, s_keys[i].seq) == 0)
            return s_keys[i].key;
    return -1;
}

int tty_getkey(fd_entry_t *e, int nonblock)
{
    if (e->kind != FD_KIND_PTY) {
        if (!nonblock)
            return keyboard_getchar();
        uint8_t k = keyboard_poll();
        return k ? k : -EAGAIN;
    }
    tty_t *t = s_pty[e->pty];
    uint32_t esc_at = 0;
    for (;;) {
        int key = 0;
        preempt_disable();
        if (in_used(t)) {
            uint8_t c = t->in[t->in_tail % IN_CAP];
            if (c != 27) {
                t->in_tail++;
                key = c == '\r' ? '\n' : c == 127 ? '\b' : c;
            } else {
                /* Escape alone, or the start of a sequence?  A sequence arrives
                 * together, so give the rest 50 ms. */
                uint32_t used = 1;
                uint8_t next = in_used(t) > 1 ? t->in[(t->in_tail + 1u) % IN_CAP] : 0;
                if (esc_at == 0)
                    esc_at = timer_get_ticks() | 1u;
                if (next == '[' || next == 'O')
                    key = decode_key(t, &used);
                else if (next)
                    key = 27;
                if (key == 0 && timer_get_ticks() - esc_at > TIMER_HZ / 20u) {
                    key = 27;
                    used = 1;
                }
                if (key)
                    t->in_tail += used;
            }
        }
        int gone = t->masters == 0;
        preempt_enable();
        if (key > 0)
            return key;
        if (key < 0) {
            esc_at = 0;
            continue;
        }
        if (gone)
            return -1;
        if (nonblock && esc_at == 0)
            return -EAGAIN;
        if (sig_interrupted())
            return ERESTARTSYS_RET;
        task_yield();
    }
}

/* ---- ioctl -------------------------------------------------------------------------- */

int tty_winsize(const fd_entry_t *e, unsigned int *cols, unsigned int *rows)
{
    if (e->kind != FD_KIND_PTY)
        return 0;
    const struct winsize *w = &s_pty[e->pty]->ws;
    *cols = w->ws_col ? w->ws_col : 80;
    *rows = w->ws_row ? w->ws_row : 25;
    return 1;
}

static long set_termios(tty_t *t, uint32_t arg, int flush)
{
    if (!uaccess_ok(arg, sizeof(struct termios), 0))
        return -EFAULT;
    if (flush)
        drop_input(t);
    memcpy(&t->tio, (const void *)(uintptr_t)arg, sizeof(struct termios));
    return 0;
}

static long put_int(uint32_t arg, int v)
{
    if (!uaccess_ok(arg, 4, 1))
        return -EFAULT;
    *(int *)(uintptr_t)arg = v;
    return 0;
}

long tty_ioctl(fd_entry_t *e, uint32_t req, uint32_t arg)
{
    task_t *me = task_current();
    if (req == FIONBIO) {               /* works on any descriptor */
        if (!uaccess_ok(arg, 4, 0))
            return -EFAULT;
        e->flags = *(int *)(uintptr_t)arg ? FD_FLAG_NONBLOCK : 0;
        return 0;
    }
    tty_t *t = tty_of(e);
    if (!t)
        return -ENOTTY;
    int is_pty = e->kind == FD_KIND_PTY, is_master = is_pty && e->pty_is_master;

    switch (req) {
    case TCGETS:
        if (!uaccess_ok(arg, sizeof(struct termios), 1))
            return -EFAULT;
        memcpy((void *)(uintptr_t)arg, &t->tio, sizeof(struct termios));
        return 0;
    case TCSETS: case TCSETSW:          /* output never lingers here */
        return set_termios(t, arg, 0);
    case TCSETSF:
        return set_termios(t, arg, 1);
    case TCSBRK: case TCXONC:
        return 0;
    case TCFLSH:
        if (arg != TCOFLUSH)
            drop_input(t);
        if (arg != TCIFLUSH)
            t->out_tail = t->out_head;
        return 0;

    case TIOCGWINSZ: {
        struct winsize w = t->ws;
        if (!uaccess_ok(arg, sizeof(w), 1))
            return -EFAULT;
        if (!is_pty) {
            unsigned int c, r;
            kfd_term_size(&c, &r);
            w.ws_col = (uint16_t)c;
            w.ws_row = (uint16_t)r;
        }
        memcpy((void *)(uintptr_t)arg, &w, sizeof(w));
        return 0;
    }
    case TIOCSWINSZ: {
        struct winsize w;
        if (!uaccess_ok(arg, sizeof(w), 0))
            return -EFAULT;
        memcpy(&w, (const void *)(uintptr_t)arg, sizeof(w));
        if (!is_pty)
            return 0;                   /* the screen is the size it is */
        if (memcmp(&w, &t->ws, sizeof(w)) != 0) {
            t->ws = w;
            signal_group(t->pgrp, SIGWINCH);
        }
        return 0;
    }

    case TIOCSCTTY:
        if (!is_pty)
            return 0;
        if (is_master || me->sid != me->pid || (t->sid && t->sid != me->sid))
            return -EPERM;
        take_ctty(t);
        return 0;
    case TIOCNOTTY:
        if (is_pty && t->sid == me->sid)
            t->sid = t->pgrp = 0;
        return 0;
    case TIOCGPGRP:                     /* on the console, always "you" */
        return put_int(arg, is_pty ? t->pgrp : me->pgid);
    case TIOCSPGRP:
        if (!uaccess_ok(arg, 4, 0))
            return -EFAULT;
        if (is_pty && t->sid != me->sid)
            return -ENOTTY;
        t->pgrp = *(int *)(uintptr_t)arg;
        return 0;
    case TIOCGSID:
        return put_int(arg, is_pty ? t->sid : me->sid);

    case FIONREAD:
        if (is_master)
            return put_int(arg, (int)out_used(t));
        (void)tty_poll(e);              /* finish any line that is waiting */
        return put_int(arg, (t->tio.c_lflag & ICANON) && !t->line_ready
                            ? 0 : (int)(t->line_len - t->line_pos +
                                        (t->tio.c_lflag & ICANON ? 0 : in_used(t))));
    case TIOCOUTQ:
        return put_int(arg, is_pty ? (int)out_used(t) : 0);

    case TIOCGPTN:
        return is_master ? put_int(arg, e->pty) : -ENOTTY;
    case TIOCSPTLCK:                    /* slaves are never locked */
        return is_master ? 0 : -ENOTTY;
    default:
        return -EINVAL;
    }
}
