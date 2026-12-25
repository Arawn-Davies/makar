#ifndef _MAKAR_SYSCALLS_H
#define _MAKAR_SYSCALLS_H

/*
 * makar_syscalls.h -- the canonical syscall-number ABI, shared verbatim by the
 * kernel (<kernel/syscall.h>) and userspace (src/userspace/syscall.h) so the two
 * never drift.  Linux-uapi style: the kernel tree owns the contract, userspace
 * consumes it (the userspace build adds -I../kernel/include; this header is
 * staged to /usr/include for in-OS tcc + the kernel rebuild).  Numbers ONLY --
 * no types, so it includes nothing and works under -nostdinc.
 */
/*
 * Syscall numbers - Linux i386 ABI subset.
 *
 * Registers (int 0x80 calling convention):
 *   EAX = syscall number
 *   EBX = arg1, ECX = arg2, EDX = arg3
 *   Return value written back to EAX (negative errno on error).
 */
#define SYS_EXIT       1    /* void exit(int status)                            */
#define SYS_FORK       2    /* pid_t fork(void) -- COW clone of caller          */
#define SYS_READ       3    /* ssize_t read(int fd, void *buf, size_t len)      */
#define SYS_WRITE      4    /* ssize_t write(int fd, const void *buf, size_t)   */
#define SYS_OPEN       5    /* int open(const char *path, int flags)            */
#define SYS_CLOSE      6    /* int close(int fd)                                */
#define SYS_UNLINK     10   /* int unlink(const char *path)  -- alias of 1208    */
#define SYS_EXECVE     11   /* int execve(const char *path, char *const argv[], char *const envp[]) */
#define SYS_CHDIR      12   /* int chdir(const char *path) -- set calling task's cwd */
#define SYS_LSEEK      19   /* off_t lseek(int fd, off_t offset, int whence)   */
#define SYS_GETPID     20   /* pid_t getpid(void)                               */
#define SYS_DUP        41   /* int dup(int oldfd) -- lowest free fd, Linux i386 */
#define SYS_PIPE       42   /* int pipe(int pipefd[2]) -- alloc reader+writer  */
#define SYS_DUP2       63   /* int dup2(int oldfd, int newfd) -- Linux i386 ABI*/
#define SYS_WAIT4      114  /* pid_t wait4(pid, int *status, int options, void *rusage) */
#define SYS_KILL       37   /* int kill(int pid, int signo)                     */
#define SYS_RENAME     38   /* int rename(const char *old, const char *new)     */
#define SYS_MKDIR      39   /* int mkdir(const char *path, mode_t mode)         */
#define SYS_RMDIR      40   /* int rmdir(const char *path)                      */
#define SYS_BRK        45   /* void *brk(void *addr)                            */
#define SYS_MUNMAP     91   /* int munmap(void *addr, size_t len)               */
#define SYS_MPROTECT  125   /* int mprotect(addr, len, prot) -- toggles writable */
#define SYS_MMAP2     192   /* void *mmap2(addr,len,prot,flags,fd,pgoff) -- anon + file-backed */
/* musl/Linux process-startup syscalls (hosted toolchain bring-up) */
#define SYS_IOCTL          54   /* int ioctl(fd, req, arg)  -- terminals; see makar_abi.h */
#define SYS_WRITEV        146   /* ssize_t writev(fd, const struct iovec*, int)     */
#define SYS_RT_SIGPROCMASK 175  /* int rt_sigprocmask(how, set, oldset, sigsetsize) -- stub */
#define SYS_FUTEX         240   /* int futex(...) -- no-op (single-threaded) */
#define SYS_SET_THREAD_AREA 243 /* int set_thread_area(struct user_desc*) -- TLS    */
#define SYS_EXIT_GROUP    252   /* void exit_group(int status) -- == exit           */
#define SYS_SET_TID_ADDRESS 258 /* int set_tid_address(int *tidptr) -> tid          */
#define SYS_LOGOUT          1260 /* int logout(void) - end root login session        */
#define SYS_GUI_CLOSE       1261 /* int gui_close(void) - return to root text mode   */
#define SYS_LOGIN           1266 /* int login(const char *user, const char *pass)    */
#define SYS_SIGNAL     48   /* sig_handler_t signal(int signo, sig_handler_t)   */
#define SYS_STAT      106   /* int stat(const char *path, struct stat *st)      */
#define SYS_FSTAT     108   /* int fstat(int fd, struct stat *st)               */
#define SYS_READDIR   1141   /* int readdir(path, idx, struct dirent *)          */
#define SYS_SIGRETURN  119  /* void sigreturn(void) -- not for direct use      */
#define SYS_DEBUG      1100  /* void debug(uint32_t cp)      [Makar ext]         */
#define SYS_YIELD      158  /* void sched_yield(void)                           */
/* Makar extensions: 1000 + n.  Linux i386 owns everything below 1000, and a
 * hosted libc uses it: musl's madvise(219), getdents64(220) and tkill(238) must
 * never land on a Makar call.  Add new extensions past the highest here. */
#define SYS_GETKEY     1200  /* int getkey(int nonblock) - one key, or -EAGAIN   */
#define SYS_PUTCH_AT   1201  /* int putch_at(tty_cell_t*, uint32_t n)            */
#define SYS_SET_CURSOR 1202  /* void set_cursor(uint32_t col, uint32_t row)      */
#define SYS_TTY_CLEAR  1203  /* void tty_clear(uint8_t clr)                      */
#define SYS_TERM_SIZE  1204  /* uint32_t term_size() → (cols<<16)|rows           */
#define SYS_WRITE_FILE 1205  /* int write_file(path, buf, len)                   */
#define SYS_LS_DIR     1206  /* int ls_dir(path, buf, bufsz) → bytes written     */
#define SYS_DISK_INFO    1207  /* int disk_info(buf, bufsz) → bytes written        */
#define SYS_DELETE_FILE  1208  /* int delete_file(path)                            */
#define SYS_RENAME_FILE  1209  /* int rename_file(old_path, new_path)              */
#define SYS_DELETE_DIR   1210  /* int delete_dir(path)                             */
#define SYS_WRITE_SERIAL 1211  /* ssize_t write_serial(const void *buf, size_t len)*/
#define SYS_KEYBOARD_RAW 1212  /* void keyboard_raw(int on)   - see keyboard.h     */
#define SYS_SHELL_CLEAR  1213  /* void shell_clear(void)     - same as `clear`     */
#define SYS_UPTIME       1214  /* uint32_t uptime_ticks(void) - 100 Hz timer ticks */
#define SYS_GETCWD       1215  /* int getcwd(char *buf, size_t size) - copy task cwd */
#define SYS_FB_INFO      1216  /* uint32_t fb_info(void) - VESA only; 0 if VGA-only.
                                * Returns (width << 16) | height when available. */
#define SYS_DRAW_LINE    1217  /* int draw_line(uint32_t xy0, uint32_t xy1,
                                *               uint32_t rgb)
                                * Bresenham line in framebuffer pixels.  Coords
                                * packed (x << 16) | y.  Returns 0 on success,
                                * (uint32_t)-1 if pixel mode unavailable.
                                * Clipped to drawable area (status row excluded). */
#define SYS_CARET_STYLE  1218  /* uint32_t caret_style(uint32_t style) - set the
                                * VESA caret style (0=line, 2=flashing block),
                                * returns the previous style.  No-op (returns 0)
                                * in VGA-text mode.  Used by vix.elf. */
#define SYS_MOUSE_READ   1256  /* uint32_t mouse_read(void) - pop one PS/2 mouse
                                * event; 0 if none.  Packed: bit31=valid,
                                * bits0-2 buttons (L/R/M), bits8-15 dx int8,
                                * bits16-23 dy int8 (+y down). */
#define SYS_FB_PRESENT   1257  /* int fb_present(const void *backbuf) - blit a
                                * width*height*32bpp (pitch=width*4) user back
                                * buffer full-frame to the framebuffer.  0 ok,
                                * -1 if no pixel FB / not focused. */
#define SYS_FB_PRESENT_RECT 1269 /* int fb_present_rect(buf, (x<<16)|y, (w<<16)|h):
                                * blit only that sub-rect of the full-frame back
                                * buffer.  Lets the WM update the cursor without
                                * re-pushing the whole frame.  0 ok, -1 as above. */

/* Shared pixel surfaces (kernel/surface.h): the one shared-memory primitive.
 * A window manager creates a surface, a forked graphical child maps the same
 * physical frames by id, both draw into it; the WM composites.  See
 * docs/syscalls.md. */
#define SYS_SURFACE_CREATE  1259 /* int surface_create(int w, int h) -> id / -1   */
#define SYS_SURFACE_MAP     1262 /* void *surface_map(int id) -> addr / NULL       */
#define SYS_SURFACE_INFO    1263 /* uint32_t surface_info(int id) -> (w<<16)|h /-1 */
#define SYS_SURFACE_DESTROY 1264 /* int surface_destroy(int id) -> 0 / -1          */
#define SYS_SURFACE_UNMAP   1268 /* int surface_unmap(int id) -> 0/-1 (resize realloc) */

/* Change the *current session user's* password (graphical passwd dialog).
 * Verifies `old` against /etc/shadow then sets `new`.  Returns 0 ok, -2 if the
 * current password is wrong, -1 otherwise (bad args / read-only live rootfs). */
#define SYS_PASSWD          1270 /* int passwd(const char *old, const char *new)    */
#define SYS_CAD_PENDING     1271 /* int cad_pending(void) - test+clear Ctrl-Alt-Del */
/* 1272 was SYS_PTY_WINSIZE; terminals are ptys now (TIOCSWINSZ). */
#define SYS_INSTALL_EXEC    1273 /* int install_exec(cmd, ptr) - stepped headless
                                 * installer for the GUI front-end.  EBX cmd:
                                 * 0=begin(params*) 1=step(progress*) 2=finish(params*).
                                 * Returns the engine's int result (see installer.h). */

/*
 * Admin syscalls (1219..1229).
 *
 * Each gates on task_is_admin() (always true today; future login model
 * tightens this).  Side-effect semantics + arg validation live in
 * kernel/admin.h helpers; the dispatcher is a thin marshaller.
 *
 * String args are read directly from the calling task's address space
 * (the caller's PD is loaded when int 0x80 runs, so a kernel-mode
 * dereference reaches user memory).
 *
 * Return:
 *   >= 0  success or current state (e.g. SYS_SCHED_QUANTUM returns ticks)
 *   -1    permission denied OR generic failure
 *   <-1   admin-helper-specific negative errno
 */
#define SYS_REBOOT         1219  /* int reboot(void) - noreturn on success */
#define SYS_SHUTDOWN       1220  /* int shutdown(void) - noreturn on success */
#define SYS_SETMODE        1221  /* int setmode(const char *mode) */
#define SYS_FGCOL          1222  /* int fgcol(const char *colour) */
#define SYS_BGCOL          1223  /* int bgcol(const char *colour) */
#define SYS_EJECT          1224  /* int eject(void) */
#define SYS_MOUNT          1225  /* int mount(const char *dev, const char *mnt) */
#define SYS_UMOUNT         1226  /* int umount(const char *target) -- NULL ok */
#define SYS_MKFS           1227  /* int mkfs(const char *dev, const char *fstype) */
#define SYS_SCHED_QUANTUM  1228  /* int sched_quantum(int new_value) -- <0 = query */
#define SYS_VERBOSE        1229  /* int verbose(int onoff) -- 1/0/-1 */
#define SYS_SHELL_READY    1231  /* void shell_ready_marker(void) - emit the
                                 * `[shell:ready vt=N]` sync marker on COM1
                                 * if g_serial_verbose; no-op otherwise.
                                 * Userspace shell calls this before each
                                 * prompt so the in-guest test drivers'
                                 * serial sync keeps working unchanged. */
#define SYS_CURSOR_POS     1232  /* uint32_t cursor_pos(void) -> (col<<16)|row */
#define SYS_VT_ENTER       1233  /* int vt_enter(int focus_new) - attach this task
                                 * as a makmux shell on the next VT slot. */
#define SYS_VT_CLOSE       1234  /* int vt_close(pid_t pid) - close task's VT */
#define SYS_VT_OPEN_REQUEST 1235 /* int vt_open_request(void) - consume Alt+T */
#define SYS_VT_STATE       1236 /* uint32_t vt_state(void) -> active<<16 | mask */
#define SYS_VT_CLOCK_REQUEST 1237 /* int vt_clock_request(void) - consume Alt+F5 */
#define SYS_PCI_INFO         1239 /* int pci_info(char *buf, uint32_t bufsz) - render
                                  * pci_devices[] as text.  Returns bytes written. */
#define SYS_INSTALL          1238 /* int install(void) - run the Limine installer TUI;
                                  * blocks the calling task until the installer
                                  * exits.  Returns 0 on success, -1 otherwise. */
#define SYS_GETHOSTNAME    1230  /* int gethostname(char *buf, size_t size) - read
                                 * /etc/hostname (or fallback "makar"), copy up
                                 * to size-1 bytes, NUL-terminate.  Returns
                                 * strlen on success, -1 if buf invalid. */
#define SYS_WHOAMI         1247  /* int whoami(char *buf, size_t size) - copy the
                                 * current session's username (auth_current_user,
                                 * "user" on live boots) up to size-1 bytes,
                                 * NUL-terminate.  Returns strlen, -1 if invalid. */
#define SYS_STATUSBAR      1241  /* int statusbar(int cmd) - reserve/free the bottom
                                 * status row (mechanism for userspace statusbar.elf).
                                 * cmd: 1=enable (reserve), 0=disable (free), <0=query.
                                 * Returns the resulting enabled state (0/1). */
#define SYS_VT_OPEN_APP    1242  /* int vt_open_app(const char *path) - open an app
                                 * in a named tab: switch to it if it exists, else
                                 * queue for makmux to spawn.  Returns 1/0. */
#define SYS_VT_TAKE_APP    1248  /* int vt_take_app(char *buf, int cap) - makmux
                                 * drains one queued app path.  Returns 1/0. */
#define SYS_VT_SETNAME     1244  /* int vt_setname(const char *name) - name the
                                 * calling task's VT tab (shown in the status bar). */
#define SYS_VT_GETNAME     1245  /* int vt_getname(int slot, char *buf, int cap) -
                                 * copy slot's tab name (empty for unnamed VT
                                 * shells).  Returns strlen.  Used by statusbar. */
#define SYS_STATFS         1246  /* int statfs(uint32_t *total_kb, uint32_t *free_kb)
                                 * rootfs usage in KiB (ext2 only).  Returns 0/-1. */

/* Microkernel IPC (MINIX-style synchronous message passing).  ebx = endpoint
 * pid (or IPC_ANY for recv), ecx = ipc_msg_t*.  See kernel/ipc.h. */
#define SYS_IPC_SEND       1249  /* int ipc_send(int dst, const ipc_msg_t *)        */
#define SYS_IPC_RECV       1250  /* int ipc_recv(int from, ipc_msg_t *)             */
#define SYS_IPC_SENDREC    1251  /* int ipc_sendrec(int dst, ipc_msg_t *)           */
#define SYS_IPC_NBRECV     1267  /* int ipc_nbrecv(int from, ipc_msg_t *) -> 0/-EAGAIN */
#define SYS_NET_INFO       1253  /* int net_info(char *buf, uint32_t bufsz)         */
#define SYS_NET_CTL        1254  /* int net_ctl(int cmd)                            */
#define SYS_WGET           1255  /* int wget(const char *url, const char *outpath)
                                 * -> bytes saved, or negative on error           */

/* Back to Linux i386 ABI numbers for the next set. */
#define SYS_FCNTL      55   /* int fcntl(int fd, int cmd, int arg) - F_GETFL/F_SETFL */
#define SYS_GETPPID    64   /* pid_t getppid(void)                              */
#define SYS_GETTIMEOFDAY 78 /* int gettimeofday(struct timeval *, void *)       */
#define SYS_CLOCK_GETTIME 265 /* int clock_gettime(clockid_t, struct timespec *)*/

/* Display-driver hooks (see kernel/video.h).  video_caps returns VIDEO_CAP_*;
 * the hwcursor calls drive the active driver's hardware cursor sprite (no-op /
 * -1 on a driver without VIDEO_CAP_HW_CURSOR, e.g. the dumb LFB). */
#define SYS_VIDEO_CAPS      1274 /* unsigned video_caps(void)                       */
#define SYS_HWCURSOR_DEFINE 1275 /* int hwcursor_define(argb,(w<<16)|h,(hx<<16)|hy) */
#define SYS_HWCURSOR_MOVE   1276 /* void hwcursor_move(x, y)                        */
#define SYS_HWCURSOR_SHOW   1277 /* void hwcursor_show(on)                          */
#define SYS_VIDEO_NAME      1278 /* int video_name(char *buf, int cap) - active backend name */
#define SYS_MAKX_SERVER     1279 /* int makx_server(void) - display-server (gui.elf) pid, 0 if no GUI session */

/* Linux i386 calls that hosted libcs use (proc/syscall_linux.c). */
#define SYS_TIME              13  /* time_t time(time_t *) */
#define SYS_CHMOD             15  /* accepted; modes are not stored */
#define SYS_SETUID            23  /* 16-bit id calls: same as the 32-bit ones */
#define SYS_GETUID            24
#define SYS_ALARM             27  /* unsigned alarm(unsigned sec) */
#define SYS_PAUSE             29  /* int pause(void) */
#define SYS_ACCESS            33  /* int access(path, mode) */
#define SYS_SYNC              36
#define SYS_SETGID            46
#define SYS_GETGID            47
#define SYS_GETEUID           49
#define SYS_GETEGID           50
#define SYS_SETPGID           57  /* int setpgid(pid, pgid) */
#define SYS_UMASK             60
#define SYS_GETPGRP           65
#define SYS_SETSID            66
#define SYS_READLINK          85  /* no symlinks: -EINVAL or -ENOENT */
#define SYS_FTRUNCATE         93
#define SYS_FCHMOD            94
#define SYS_SETITIMER        104  /* ITIMER_REAL only */
#define SYS_FSYNC            118
#define SYS_CLONE            120  /* fork, vfork and posix_spawn flags; no threads */
#define SYS_UNAME            122
#define SYS_GETPGID          132
#define SYS_FCHDIR           133
#define SYS_LLSEEK           140
#define SYS_NEWSELECT        142
#define SYS_READV            145
#define SYS_GETSID           147
#define SYS_FDATASYNC        148
#define SYS_NANOSLEEP        162
#define SYS_POLL             168
#define SYS_RT_SIGRETURN     173
#define SYS_RT_SIGACTION     174
#define SYS_RT_SIGPENDING    176
#define SYS_RT_SIGSUSPEND    179
#define SYS_PREAD64          180
#define SYS_PWRITE64         181
#define SYS_LINUX_GETCWD     183  /* returns the length including the NUL, unlike SYS_GETCWD */
#define SYS_VFORK            190  /* same as fork */
#define SYS_UGETRLIMIT       191
#define SYS_FTRUNCATE64      194
#define SYS_STAT64           195
#define SYS_LSTAT64          196
#define SYS_FSTAT64          197
#define SYS_LCHOWN32         198  /* chown is accepted; owners are not stored */
#define SYS_GETUID32         199
#define SYS_GETGID32         200
#define SYS_GETEUID32        201
#define SYS_GETEGID32        202
#define SYS_SETREUID32       203
#define SYS_SETREGID32       204
#define SYS_GETGROUPS32      205
#define SYS_SETGROUPS32      206
#define SYS_FCHOWN32         207
#define SYS_SETRESUID32      208
#define SYS_GETRESUID32      209
#define SYS_SETRESGID32      210
#define SYS_GETRESGID32      211
#define SYS_CHOWN32          212
#define SYS_SETUID32         213
#define SYS_SETGID32         214
#define SYS_MADVISE          219
#define SYS_GETDENTS64       220
#define SYS_FCNTL64          221
#define SYS_GETTID           224
#define SYS_TKILL            238
#define SYS_CLOCK_GETRES     266
#define SYS_CLOCK_NANOSLEEP  267
#define SYS_TGKILL           270
#define SYS_OPENAT           295  /* the *at calls take AT_FDCWD or an absolute path */
#define SYS_MKDIRAT          296
#define SYS_FSTATAT64        300
#define SYS_UNLINKAT         301
#define SYS_RENAMEAT         302
#define SYS_READLINKAT       305
#define SYS_FCHMODAT         306
#define SYS_FACCESSAT        307
#define SYS_PSELECT6         308
#define SYS_PPOLL            309
#define SYS_DUP3             330
#define SYS_PIPE2            331
#define SYS_PRLIMIT64        340
#define SYS_RENAMEAT2        353
#define SYS_CLOCK_GETTIME64  403

#define SYS_GETRANDOM        355 /* ssize_t getrandom(void *buf, size_t len, unsigned flags) */

/* Sockets: TCP and UDP over IPv4 (proc/syscall_socket.c).  The kernel owns the
 * TCP/IP stack; programs own the protocols above it (HTTP, TLS, SSH).  read(),
 * write(), close() and poll() work on a socket like on any descriptor. */
#define SYS_SOCKETCALL       102 /* the calls below, by index and argument array */
#define SYS_SOCKET           359 /* int socket(int domain, int type, int proto) -> fd */
#define SYS_SOCKETPAIR       360
#define SYS_BIND             361
#define SYS_CONNECT          362 /* int connect(int fd, const struct sockaddr_in*, int len) */
#define SYS_LISTEN           363
#define SYS_ACCEPT4          364
#define SYS_GETSOCKOPT       365
#define SYS_SETSOCKOPT       366
#define SYS_GETSOCKNAME      367
#define SYS_GETPEERNAME      368
#define SYS_SENDTO           369
#define SYS_SENDMSG          370
#define SYS_RECVFROM         371
#define SYS_RECVMSG          372
#define SYS_SOCK_SHUTDOWN    373 /* shutdown(2); SYS_SHUTDOWN turns the machine off */
/* Name lookup for programs without a resolver of their own; musl has one and
 * finds the server in /etc/resolv.conf. */
#define SYS_NET_RESOLVE     1282 /* int net_resolve(const char *host, unsigned char ip[4]) */

/* System clipboard -- one kernel-held byte buffer shared by every task, so
 * Cut/Copy/Paste work across GUI apps (the desktop-UX slice).  Text today (apps
 * treat it as UTF-8/ASCII); the ABI is just bytes. */
#define SYS_CLIP_SET        1283 /* int clip_set(const void *buf, unsigned len) -> len stored */
#define SYS_CLIP_GET        1284 /* int clip_get(void *buf, unsigned cap) -> total len (may exceed cap) */
#define SYS_SETTIME         1285 /* int settime((year<<16)|(mon<<8)|day, (hour<<16)|(min<<8)|sec) -> write CMOS RTC, 0 ok */
#define SYS_NET_CONFIG      1286 /* int net_config(const net_cfg_t *) -> static IP/mask/gw/DNS or DHCP; 0 ok */

/* video_caps() bits (mirror VID_CAP_* in kernel/video.h). */
#define VIDEO_CAP_ACCEL_COPY 0x1u
#define VIDEO_CAP_HW_CURSOR  0x2u

#endif /* _MAKAR_SYSCALLS_H */
