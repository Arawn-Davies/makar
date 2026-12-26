#ifndef _KERNEL_FD_H
#define _KERNEL_FD_H

#include <stdint.h>
#include <stddef.h>
#include <kernel/vfs.h>     /* VFS_PATH_MAX */

/*
 * Per-task file descriptor table.
 *
 * Each task owns a fixed-size slot array. fds 0/1/2 are pre-bound to
 * stdin (keyboard), stdout (VGA), stderr (VGA + serial) at task creation
 * time to mirror POSIX. Higher fds are allocated by SYS_OPEN.
 *
 * FD_KIND_FILE slots are either lazy (read-only, on a disk backend: data ==
 * NULL, reads demand-streamed through the page cache via path+size+pos -- no
 * whole-file buffer) or buffered.  Buffered covers writable opens and read-only
 * opens on synthetic backends (procfs/tmpfs/...): the file lives in a kmalloc'd,
 * growable heap buffer.  Write-mode opens start at SYSCALL_FILE_INITIAL and grow
 * via krealloc on demand; the buffer is flushed back via vfs_write_file on close
 * when the
 * `dirty` bit is set.  The path the fd was opened against is kept inline
 * on the slot so close-flush can name the destination without a second
 * lookup.
 *
 * A slot points at an fd_entry_t, which plays the part of Linux's open file
 * description: dup() and fork() share it, so the offset, the buffer and the
 * socket behind it exist once and are released by the last close.
 */

#define TASK_MAX_FDS  64

typedef enum {
    FD_KIND_NONE       = 0,   /* slot is free                              */
    FD_KIND_KEYBOARD   = 1,   /* stdin: keyboard_getchar() on read         */
    FD_KIND_VGA        = 2,   /* stdout: VGA terminal                      */
    FD_KIND_VGA_SERIAL = 3,   /* stderr: VGA terminal + COM1               */
    FD_KIND_SERIAL     = 4,   /* COM1 only (write-only)                    */
    FD_KIND_FILE       = 5,   /* opened VFS file (eagerly buffered)        */
    FD_KIND_BLOCKDEV   = 6,   /* /dev block device (no buffer; sector I/O) */
    FD_KIND_PIPE       = 7,   /* SYS_PIPE end -- shared ring (refcounted)  */
    FD_KIND_SOCKET     = 8,   /* TCP or UDP socket (kernel/socket.h)        */
    FD_KIND_DIR        = 9,   /* directory: path + pos (next entry)        */
    FD_KIND_PTY        = 10,  /* one end of a pseudo-terminal (kernel/pty.h) */
    FD_KIND_SOUND      = 11,  /* /dev/dsp or /dev/mixer (kernel/sound.h)   */
} fd_kind_t;

/* Pipe ring shared by a reader fd + writer fd.  Allocated by SYS_PIPE;
 * refcount tracks how many reader + writer fds point at it (dup2 / fork
 * bump these; close decrements; the ring is freed only when both sides
 * hit zero).  4 KiB capacity matches Linux's historical PIPE_BUF. */
#define PIPE_RING_CAP  4096u
typedef struct pipe_ring {
    uint8_t  buf[PIPE_RING_CAP];
    uint32_t head;       /* write cursor (producer)                   */
    uint32_t tail;       /* read cursor (consumer)                    */
    int      refcount_r; /* live reader fds pointing at this ring     */
    int      refcount_w; /* live writer fds pointing at this ring     */
} pipe_ring_t;

/* Per-fd flag bits, mirrored from Linux fcntl O_NONBLOCK.  Stored in
 * fd_entry_t.flags and consulted by SYS_READ on FD_KIND_KEYBOARD to
 * decide whether to block-yield or return -EAGAIN immediately when the
 * keyboard ring is empty. */
#define FD_FLAG_NONBLOCK  0x800u

typedef struct fd_entry {
    fd_kind_t kind;
    int       refs;     /* references beyond the first; 0 = sole owner */
    /* file-kind state (zero/NULL for other kinds) */
    uint8_t  *data;     /* kmalloc'd buffer, owned by this slot      */
    uint32_t  size;     /* logical EOF in data (also device size for BLOCKDEV) */
    uint32_t  capacity; /* FILE: bytes allocated in *data; size <= capacity */
    uint32_t  pos;      /* current read/seek position                 */
    uint32_t  flags;    /* FD_FLAG_*; per-fd modes (e.g. O_NONBLOCK)  */
    int       dev_node; /* BLOCKDEV: devfs node; SOUND: stream, -1 = mixer */
    int       sock_id;  /* FD_KIND_SOCKET: ksock pool index           */
    uint8_t   dirty;    /* FILE: data differs from on-disk; flush on close */
    uint8_t   writable; /* FILE: opened with O_WRONLY or O_RDWR        */
    uint8_t   flushing; /* FILE: a write-back is running; writers wait    */
    uint8_t   append;   /* FILE: O_APPEND -- force pos = size before write */
    uint8_t   lazy;     /* FILE: read-only, demand-streamed via the page cache
                         * (data == NULL; reads served by path+size+pos)   */
    char      path[VFS_PATH_MAX];  /* FILE: absolute path for close-flush */
    /* PIPE-kind state.  pipe is shared across all fds (reader + writer
     * across fork / dup2) that name the same end; pipe_is_writer selects
     * which side this fd is on (drives refcount bumps + EOF semantics). */
    pipe_ring_t *pipe;
    uint8_t      pipe_is_writer;
    uint8_t      pty_is_master;
    int          pty;            /* FD_KIND_PTY: index */
} fd_entry_t;

typedef struct fd_table {
    fd_entry_t *slots[TASK_MAX_FDS];     /* NULL or kind NONE = free */
    uint8_t     cloexec[TASK_MAX_FDS];   /* FD_CLOEXEC, per descriptor */
} fd_table_t;

/*
 * fd_table_create_default -- allocate a new table with fds 0/1/2 pre-bound
 * (stdin=keyboard, stdout=vga, stderr=vga+serial). Returns NULL on OOM.
 */
fd_table_t *fd_table_create_default(void);

/*
 * fd_table_destroy -- close every open fd, free file buffers, free the table.
 * Safe to call with NULL.
 */
void fd_table_destroy(fd_table_t *tbl);

/*
 * fd_table_clone -- the child's table for fork().  Files, block devices and
 * sockets are shared with the parent.  Terminal and pipe entries are copied
 * (pipe ends are reference counted in the ring) so that a child switching its
 * stdin to O_NONBLOCK does not leave the shell's stdin that way.  Returns NULL
 * on OOM.
 */
fd_table_t *fd_table_clone(const fd_table_t *src);

/*
 * fd_alloc -- return the lowest free fd, or -1 if the table is full or memory
 * is short.  Its slot holds a zeroed entry of kind NONE, which stays free until
 * the caller sets a kind.
 */
int fd_alloc(fd_table_t *tbl);

/*
 * fd_get -- return the slot for fd, or NULL if fd is out of range or unused.
 */
fd_entry_t *fd_get(fd_table_t *tbl, int fd);

/*
 * fd_close -- close fd, free file buffer if present, clear the slot.
 * Returns 0 on success, -1 if fd is invalid.
 */
int fd_close(fd_table_t *tbl, int fd);

/* Share oldfd's entry with the lowest free fd >= minfd (dup, F_DUPFD), or with
 * newfd after closing it (dup2).  Return the fd, or -1. */
int fd_dup(fd_table_t *tbl, int oldfd, int minfd);
int fd_dup2(fd_table_t *tbl, int oldfd, int newfd);

/* What the fd is ready for, as poll(2) event bits. */
#define FD_POLLIN    0x001
#define FD_POLLOUT   0x004
#define FD_POLLERR   0x008
#define FD_POLLHUP   0x010
#define FD_POLLNVAL  0x020
int fd_poll(const fd_entry_t *e);

/* Resize a writable, buffered file; growth reads as zeros.  0, or -1 if it is
 * too large. */
int fd_truncate(fd_entry_t *e, uint32_t size);

/* Write a dirty file back now.  0, or -1 for a bad fd or a failed write. */
int fd_sync(fd_entry_t *e);

/* execve: close every descriptor marked FD_CLOEXEC. */
void fd_close_on_exec(fd_table_t *tbl);

/* A task was killed from the scheduler, where nothing may block.  Drop its pipe
 * and pty ends now so the other side sees EOF; the rest waits for fd_table_destroy. */
void fd_table_hangup(fd_table_t *tbl);

/* ------------------------------------------------------------------------
 * Generic in-kernel terminal I/O on the *calling task's* standard streams.
 *
 * These are the kernel-side equivalents of write(1)/read(0) -- the moral
 * analogue of Linux's kernel_write()/kernel_read() -- for in-kernel code that
 * wants to talk to whatever terminal the invoking ring-3 task owns (a text VT,
 * whose bytes reach the framebuffer console's ANSI parser, or an mxterm window
 * over a pipe).  Consumers reference these; the syscall layer must not depend
 * on any particular consumer.
 * ------------------------------------------------------------------------ */

/* True if output on `e` goes to a terminal emulator that understands escape
 * sequences rather than to a text VT: a pty slave, or a pipe. */
int fd_is_remote_terminal(const fd_entry_t *e);

/* Write to fd 1.  Returns bytes written, or -1 if it has no usable stdout. */
long kfd_stdout_write(const char *buf, unsigned int len);

/* One raw input byte from fd 0: a forwarded pipe byte (blocking) when piped,
 * else keyboard_getchar().  Returns 0-255, or -1 on EOF. */
int kfd_stdin_getbyte(void);

/* Terminal size: the window size when stdout is a pty, else the VESA TTY
 * usable area, else 80x25. */
void kfd_term_size(unsigned int *cols, unsigned int *rows);

/* Non-zero when stdout (fd 1) is a pipe (i.e. running under an mxterm window). */
int kfd_stdout_is_pipe(void);

#endif /* _KERNEL_FD_H */
