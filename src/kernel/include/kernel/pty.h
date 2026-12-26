#ifndef _KERNEL_PTY_H
#define _KERNEL_PTY_H

#include <stdint.h>
#include <kernel/fd.h>
#include <kernel/task.h>

/*
 * pty.h - terminals as Linux programs see them: termios, window sizes and
 * pseudo-terminals.
 *
 * A pty is a pair of descriptors.  The terminal program (mxterm, an SSH server)
 * holds the master; the shell and its children hold the slave, which behaves
 * like a keyboard and screen.  The text consoles share the same settings and
 * line editing, with the keyboard and the VT in the master's place.
 */

#define PTY_MAX 16

/* Bind `e` to a new pty's master.  0 or a negative errno. */
int  pty_open_master(fd_entry_t *e);
/* Bind `e` to the slave of pty `n`.  `ctty`: may become the caller's
 * controlling terminal, as open() without O_NOCTTY does. */
int  pty_open_slave(fd_entry_t *e, int n, int ctty);
/* Bind `e` to the caller's own terminal (/dev/tty). */
int  tty_open_current(fd_entry_t *e);

/* True while pty `n` has a master. */
int  pty_exists(int n);

/* The number of the pty whose slave is called `path`, or -1. */
int  pty_number(const char *path);

/* The user who, besides root, may open pty `n`'s slave: whoever opened the
 * master, until chown() says otherwise.  Setting it gives -1 if there is no such pty. */
uint32_t pty_owner(int n);
int  pty_set_owner(int n, uint32_t uid);

/* Another descriptor for the same end was made (+1) or closed (-1).  Safe to
 * call from the scheduler. */
void pty_ref(const fd_entry_t *e, int delta);

/* read, write and poll on either end, or on a console descriptor (read only). */
long tty_read(fd_entry_t *e, void *buf, uint32_t len);
long tty_write(fd_entry_t *e, const void *buf, uint32_t len);
int  tty_poll(const fd_entry_t *e);

/* A console in its normal mode.  Reads then go through shell_readline(), whose
 * editing (arrow keys) the plain line discipline doesn't have. */
int  tty_uses_readline(const fd_entry_t *e);

/* ioctl on any descriptor; -ENOTTY when it isn't a terminal. */
long tty_ioctl(fd_entry_t *e, uint32_t req, uint32_t arg);

/* The next key on `e` as SYS_GETKEY reports it: a byte or a KEY_* value, whatever
 * mode the terminal is in.  -1 at the end of input, -EAGAIN if `nonblock`. */
int  tty_getkey(fd_entry_t *e, int nonblock);

/* Window size, if `e` is a pty.  Returns 0 if not. */
int  tty_winsize(const fd_entry_t *e, unsigned int *cols, unsigned int *rows);

/* Whether Ctrl-C on `t`'s console should send SIGINT.  IRQ-safe. */
int  tty_console_isig(const task_t *t);

#endif
