/*
 * linuxtest.elf - the Linux behaviour a hosted libc relies on, checked with raw
 * system calls so that it needs no musl toolchain.  Exit 0 = pass.
 */

#include "syscall.h"

static int g_fail = 0;

static void check(int ok, const char *what)
{
    unsigned int n = 0;
    while (what[n]) n++;
    sys_write_serial(ok ? "linuxtest: ok " : "linuxtest: BAD ", ok ? 14 : 15);
    sys_write_serial(what, n);
    sys_write_serial("\n", 1);
    if (!ok) g_fail = 1;
}

static void test_fds(void)
{
    char b[8];
    int p[2];

    /* dup and fork share the file offset. */
    int fd = sys_open("/tmp/lt.txt", O_RDWR | O_CREAT | O_TRUNC);
    sys_write(fd, "abcdef", 6);
    sys_lseek(fd, 0, 0);
    int d = sys_dup(fd);
    sys_read(fd, b, 2);
    check(sys_read(d, b, 1) == 1 && b[0] == 'c', "dup shares the offset");
    int pid = sys_fork();
    if (pid == 0) { sys_read(fd, b, 1); sys_exit(0); }
    sys_wait4(pid, 0, 0);
    check(sys_read(fd, b, 1) == 1 && b[0] == 'e', "fork shares the offset");
    sys_close(fd);
    check(sys_read(d, b, 1) == 1 && b[0] == 'f', "file lives until the last close");
    sys_close(d);

    int hi = sys_fcntl(1, F_DUPFD, 20);
    check(hi == 20, "F_DUPFD honours the minimum");
    check(sys_fcntl(hi, F_SETFD, FD_CLOEXEC) == 0 &&
          sys_fcntl(hi, F_GETFD, 0) == FD_CLOEXEC, "FD_CLOEXEC round trip");
    sys_close(hi);

    /* A killed writer must give its reader EOF straight away. */
    sys_pipe(p);
    pid = sys_fork();
    if (pid == 0) for (;;) sys_yield();
    sys_close(p[1]);
    sys_kill(pid, SIGKILL);
    check(sys_read(p[0], b, 1) == 0, "EOF when the pipe writer is killed");
    sys_wait4(pid, 0, 0);
    sys_close(p[0]);
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void test_exec(char **argv)
{
    int st = 0;
    static char big[1500];
    for (unsigned int i = 0; i < sizeof(big) - 1; i++) big[i] = 'x';

    int pid = sys_fork();
    if (pid == 0) {
        char *av[] = { argv[0], "child", big, 0 };
        char *ev[] = { "LT_ONE=1", "LT_TWO=two", 0 };
        sys_execve(argv[0], av, ev);
        sys_exit(99);
    }
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(st == (42 << 8), "envp, long argv, auxv and Linux exit status");

    pid = sys_fork();
    if (pid == 0) for (;;) sys_yield();
    sys_kill(pid, SIGKILL);
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(st == SIGKILL, "wait status of a killed child");
}

/* Runs in the child of test_exec. */
static int exec_child(int argc, char **argv, char **envp)
{
    unsigned int len = 0, have = 0;
    if (argc != 3 || ((unsigned long)(argv - 1) & 15) != 0) return 1;
    while (argv[2][len]) len++;
    if (len != 1499) return 2;
    if (!envp[0] || !str_eq(envp[0], "LT_ONE=1") ||
        !envp[1] || !str_eq(envp[1], "LT_TWO=two") || envp[2]) return 3;
    /* AT_PAGESZ(6), AT_SECURE(23) and AT_RANDOM(25) must be there. */
    for (unsigned long *a = (unsigned long *)(envp + 3); a[0]; a += 2) {
        if (a[0] == 6 && a[1] == 4096) have |= 1;
        if (a[0] == 23 && a[1] == 0)   have |= 2;
        if (a[0] == 25 && a[1])        have |= 4;
    }
    return have == 7 ? 42 : 4;
}

/* Far deeper than the pages mapped at exec. */
static int deep_stack(int n)
{
    volatile char pad[4096];
    pad[0] = (char)n;
    return n ? deep_stack(n - 1) + pad[0] - (char)n : 1;
}

static void test_random(void)
{
    static unsigned char a[4096], b[4096];
    unsigned int same = 0, ones = 0;
    int fd = sys_open("/dev/urandom", O_RDONLY);
    long n1 = sys_getrandom(a, sizeof(a), 0);
    long n2 = sys_read(fd, b, sizeof(b));
    for (unsigned int i = 0; i < sizeof(a); i++) {
        same += a[i] == b[i];
        for (int k = 0; k < 8; k++) ones += (a[i] >> k) & 1;
    }
    /* Expect 16 equal bytes and 16384 set bits; the margins are over 7 sigma. */
    check(n1 == 4096 && n2 == 4096 && same < 48 && ones > 15700 && ones < 17068,
          "getrandom and /dev/urandom");
    sys_close(fd);

    fd = sys_open("/dev/zero", O_RDONLY);
    a[0] = a[99] = 1;
    check(sys_read(fd, a, 100) == 100 && !a[0] && !a[99], "/dev/zero");
    sys_close(fd);
}

static long sys5(long nr, long a, long b, long c, long d, long e)
{
    long r;
    __asm__ volatile("int $0x80" : "=a"(r)
                     : "a"(nr), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e)
                     : "memory", "cc");
    return r;
}

typedef struct { void *handler; unsigned int flags; void *restorer; unsigned int mask[2]; } kact_t;
#define SA_SIGINFO 4u
#define SA_RESTART 0x10000000u

static volatile int g_hits, g_info_ok, g_mask_ok;

static void on_sig(int sig, int *info, unsigned int *uctx)
{
    unsigned int m[2] = { 0, 0 };
    double f = 1.5;
    g_hits++;
    g_info_ok = info[0] == sig && uctx[19] >= 0x40000000u;
    sys5(SYS_RT_SIGPROCMASK, 0, 0, (long)m, 8, 0);
    g_mask_ok = m[0] == ((1u << (SIGUSR1 - 1)) | (1u << (SIGTERM - 1)));
    __asm__ volatile("fninit; fldl %0" :: "m"(f));      /* clobber the FPU */
}

static void test_signals(void)
{
    kact_t act = { (void *)on_sig, SA_SIGINFO, 0, { 1u << (SIGTERM - 1), 0 } }, old;
    unsigned int set[2] = { 1u << (SIGUSR1 - 1), 0 }, pend[2];
    double x = 2.25, y;
    int p[2], me = sys_getpid(), st;
    char c;

    sys5(SYS_RT_SIGACTION, SIGUSR1, (long)&act, 0, 8, 0);
    sys5(SYS_RT_SIGACTION, SIGUSR1, 0, (long)&old, 8, 0);
    check(old.handler == act.handler && old.flags == act.flags, "sigaction reads back");

    __asm__ volatile("fninit; fldl %0" :: "m"(x));
    sys_kill(me, SIGUSR1);
    __asm__ volatile("fstpl %0" : "=m"(y));
    check(g_hits == 1 && g_info_ok, "SA_SIGINFO handler gets siginfo and context");
    check(g_mask_ok, "handler runs with sa_mask and its own signal blocked");
    check(y == x, "FPU state survives a handler");

    sys5(SYS_RT_SIGPROCMASK, 0, (long)set, 0, 8, 0);
    sys_kill(me, SIGUSR1);
    sys5(SYS_RT_SIGPENDING, (long)pend, 8, 0, 0, 0);
    int held = g_hits == 1 && (pend[0] & set[0]);
    sys5(SYS_RT_SIGPROCMASK, 1, (long)set, 0, 8, 0);
    check(held && g_hits == 2, "blocked signal waits until unblocked");

    /* A child signals us while we block in read(). */
    sys_pipe(p);
    for (int restart = 0; restart < 2; restart++) {
        act.flags = SA_SIGINFO | (restart ? SA_RESTART : 0);
        sys5(SYS_RT_SIGACTION, SIGUSR1, (long)&act, 0, 8, 0);
        int pid = sys_fork();
        if (pid == 0) {
            int ts[2] = { 0, 100000000 };
            sys5(SYS_NANOSLEEP, (long)ts, 0, 0, 0, 0);
            sys_kill(me, SIGUSR1);
            sys5(SYS_NANOSLEEP, (long)ts, 0, 0, 0, 0);
            sys_write(p[1], "r", 1);
            sys_exit(0);
        }
        long r = sys_read(p[0], &c, 1);
        syscall3(SYS_WAIT4, pid, (long)&st, 0);
        if (restart) check(r == 1 && c == 'r', "SA_RESTART resumes read");
        else         check(r == -4 && sys_read(p[0], &c, 1) == 1, "read returns EINTR");
    }

    act.flags = SA_SIGINFO;
    act.mask[0] = 0;
    sys5(SYS_RT_SIGACTION, SIGALRM, (long)&act, 0, 8, 0);
    g_hits = 0;
    sys5(SYS_ALARM, 1, 0, 0, 0, 0);
    check(sys5(SYS_PAUSE, 0, 0, 0, 0, 0) == -4 && g_hits == 1, "alarm ends pause");

    sys5(SYS_RT_SIGACTION, SIGCHLD, (long)&act, 0, 8, 0);
    g_hits = 0;
    int pid = sys_fork();
    if (pid == 0) sys_exit(0);
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(g_hits == 1, "SIGCHLD when a child exits");
    act.handler = 0;
    sys5(SYS_RT_SIGACTION, SIGCHLD, (long)&act, 0, 8, 0);
    sys_close(p[0]);
    sys_close(p[1]);
}

static void test_poll(void)
{
    struct { int fd; short events, revents; } pf[2];
    unsigned int rd[2] = { 0, 0 }, wr[2] = { 0, 0 };
    int tv[2] = { 0, 50000 }, p[2];
    char c;

    sys_pipe(p);
    pf[0].fd = p[0]; pf[0].events = 1;
    pf[1].fd = p[1]; pf[1].events = 4;
    unsigned int t0 = sys_uptime();
    long r = sys5(SYS_POLL, (long)pf, 1, 200, 0, 0);
    unsigned int dt = sys_uptime() - t0;
    check(r == 0 && dt >= 18 && dt < 200, "poll times out");
    r = sys5(SYS_POLL, (long)pf, 2, -1, 0, 0);
    check(r == 1 && !pf[0].revents && pf[1].revents == 4, "poll: pipe writable");
    rd[0] = 1u << p[0];
    r = sys5(SYS_NEWSELECT, p[0] + 1, (long)rd, 0, 0, (long)tv);
    check(r == 0 && rd[0] == 0, "select times out and clears the set");
    sys_write(p[1], "x", 1);
    rd[0] = 1u << p[0];
    wr[0] = 1u << p[1];
    r = sys5(SYS_NEWSELECT, p[1] + 1, (long)rd, (long)wr, 0, 0);
    check(r == 2 && rd[0] && wr[0], "select: readable and writable");
    sys_read(p[0], &c, 1);
    sys_close(p[1]);
    r = sys5(SYS_POLL, (long)pf, 1, -1, 0, 0);
    check(r == 1 && (pf[0].revents & 0x10), "poll: hangup when the writer is gone");
    sys_close(p[0]);
    pf[0].fd = p[0];
    check(sys5(SYS_POLL, (long)pf, 1, 0, 0, 0) == 1 && pf[0].revents == 0x20, "poll: bad fd");
}

static void test_files(void)
{
    static unsigned char buf[512];
    static unsigned int st[24];
    int names = 0, found = 0, sane = 1;
    long n;

    int fd = sys_open("/apps", O_RDONLY | O_DIRECTORY);
    while ((n = sys5(SYS_GETDENTS64, fd, (long)buf, sizeof(buf), 0, 0)) > 0)
        for (long o = 0; o < n; ) {
            unsigned int rec = buf[o + 16] | (buf[o + 17] << 8);
            if (rec < 24 || (rec & 7) || o + (long)rec > n) { sane = 0; break; }
            if (str_eq((char *)buf + o + 19, "linuxtest.elf")) found++;
            names++;
            o += rec;
        }
    check(n == 0 && sane && names > 20 && found == 1, "getdents64 lists /apps");
    sys_close(fd);

    n = sys5(SYS_STAT64, (long)"/apps", (long)st, 0, 0, 0);
    check(n == 0 && (st[4] & S_IFMT) == S_IFDIR, "stat64 on a directory");
    n = sys5(SYS_STAT64, (long)"/apps/linuxtest.elf", (long)st, 0, 0, 0);
    check(n == 0 && (st[4] & S_IFMT) == S_IFREG && st[11] > 1000, "stat64 on a file");
    check(sys5(SYS_STAT64, (long)"/apps/none", (long)st, 0, 0, 0) == -2, "stat64: ENOENT");

    fd = sys_open("/tmp/lt.dat", O_RDWR | O_CREAT | O_TRUNC);
    sys_write(fd, "0123456789", 10);
    n = sys5(SYS_PREAD64, fd, (long)buf, 4, 3, 0);
    check(n == 4 && buf[0] == '3' && buf[3] == '6' && sys_lseek(fd, 0, 1) == 10, "pread keeps the offset");
    unsigned int res[2];
    n = sys5(SYS_LLSEEK, fd, 0, 2, (long)res, 0);
    check(n == 0 && res[0] == 2 && res[1] == 0, "_llseek");
    sys5(SYS_FTRUNCATE, fd, 5, 0, 0, 0);
    sys5(SYS_FSTAT64, fd, (long)st, 0, 0, 0);
    check(st[11] == 5, "ftruncate and fstat64");
    sys_close(fd);
    check(sys_open("/tmp/lt.dat", O_RDWR | O_CREAT | O_EXCL) == -17, "O_EXCL");
    sys_unlink("/tmp/lt.dat");
}

static void test_process(void)
{
    static char uts[6 * 65];
    int st, me = sys_getpid();

    sys5(SYS_UNAME, (long)uts, 0, 0, 0, 0);
    check(str_eq(uts, "Linux") && str_eq(uts + 4 * 65, "i686"), "uname");

    int pid = sys_fork();
    if (pid == 0) {
        int ok = sys5(SYS_GETPGRP, 0, 0, 0, 0, 0) != sys_getpid();
        ok = ok && sys5(SYS_SETSID, 0, 0, 0, 0, 0) == sys_getpid();
        ok = ok && sys5(SYS_GETPGRP, 0, 0, 0, 0, 0) == sys_getpid();
        ok = ok && sys5(SYS_SETRESUID32, 1000, 1000, 1000, 0, 0) == 0;
        ok = ok && sys5(SYS_GETUID32, 0, 0, 0, 0, 0) == 1000;
        ok = ok && sys5(SYS_SETUID32, 0, 0, 0, 0, 0) == -1;
        sys_exit(ok ? 7 : 1);
    }
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(st == (7 << 8), "setsid, and setuid can't be undone");

    /* vfork-style clone, as posix_spawn does it. */
    pid = (int)sys5(SYS_CLONE, 0x4100 | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) sys_exit(sys_getppid() == me ? 9 : 1);
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(pid > 0 && st == (9 << 8), "clone");
    check(syscall3(SYS_WAIT4, -1, 0, 0) == -10, "wait4 without children: ECHILD");
    check(sys5(9999, 0, 0, 0, 0, 0) == -38, "unknown call: ENOSYS");
}

/* What an ordinary user may not do.  Returns the number of the first check that
 * failed: once it is no longer root, a task can't write to the serial port. */
static int as_user(int rootpid, const char *rootpty)
{
    static unsigned int st[24];
    static char b[128];
    static const char *const closed[] = {
        "/etc/shadow", "/ETC/SHADOW", "/etc/../etc/shadow", "/etc/shadow.", "/etc/shadow;1",
        "/root", "/log", "/dev/hda", "/dev/sr0", "/dev/tty0", "/dev/mouse", 0
    };
    static const char *const fixed[] = { "/etc/motd", "/apps/sh.elf", "/new", "/home/new", 0 };
    int n = 0, fd;

    if (sys5(SYS_SETRESGID32, 1000, 1000, 1000, 0, 0) != 0 ||
        sys5(SYS_SETRESUID32, 1000, 1000, 1000, 0, 0) != 0)
        return 100;
    for (int i = 0; closed[i]; i++) {
        n++;
        if (sys_open(closed[i], O_RDONLY) >= 0) return n;
    }
    if (sys_open(rootpty, O_RDWR | O_NOCTTY) != -13) return 20;
    n = 20;
    for (int i = 0; fixed[i]; i++) {
        n++;
        if (sys_open(fixed[i], O_RDWR | O_CREAT) != -13 || sys_unlink(fixed[i]) >= 0 ||
            sys5(SYS_RENAME, (long)fixed[i], (long)"/tmp/lt.mv", 0, 0, 0) >= 0 ||
            sys_write_file(fixed[i], "x", 1) >= 0)
            return n;
    }
    if (sys_mkdir("/lt.dir", 0755) >= 0) return 30;
    if (sys_ls_dir("/root", b, sizeof(b)) > 0) return 31;
    if (sys_chdir("/root") >= 0) return 32;
    if (sys5(SYS_ACCESS, (long)"/etc/shadow", 4, 0, 0, 0) != -13) return 33;
    if (sys5(SYS_ACCESS, (long)"/apps/sh.elf", 2, 0, 0, 0) != -13) return 34;

    if (sys_kill(rootpid, 0) != -1 || sys_kill(rootpid, SIGKILL) != -1) return 40;
    if (sys5(SYS_TKILL, rootpid, SIGKILL, 0, 0, 0) != -1) return 41;
    if (sys5(SYS_SETUID32, 0, 0, 0, 0, 0) != -1) return 42;
    if (sys_write_serial("linuxtest: BAD user wrote to serial\n", 36) >= 0) return 43;
    if (sys_getkey_nb() != -1) return 44;
    if (sys_mount("/dev/hda1", "/mnt/lt") >= 0) return 45;

    /* ... and what still has to work. */
    fd = sys_open("/tmp/lt.user", O_RDWR | O_CREAT | O_TRUNC);
    if (fd < 0 || sys_write(fd, "hi", 2) != 2) return 50;
    sys_close(fd);
    if (sys_unlink("/tmp/lt.user") != 0) return 51;
    if (sys5(SYS_STAT64, (long)"/apps/sh.elf", (long)st, 0, 0, 0) != 0 || st[6] != 0) return 52;
    fd = sys_open("/etc/passwd", O_RDONLY);
    if (fd < 0 || sys_read(fd, b, 26) != 26) return 53;
    b[25] = 0;
    if (!str_eq(b, "root:x:0:0::/root:/bin/sh")) return 54;
    sys_close(fd);
    if ((fd = sys_open("/dev/null", O_RDWR)) < 0) return 55;
    sys_close(fd);
    if ((fd = sys_open("/dev/ptmx", O_RDWR)) < 0 || sys_ioctl(fd, TIOCGPTN, (long)&n) != 0) return 56;
    char path[] = "/dev/pts/?";
    path[9] = (char)('0' + n);
    if (n > 9 || sys_open(path, O_RDWR | O_NOCTTY) < 0) return 57;
    if (sys5(SYS_STAT64, (long)path, (long)st, 0, 0, 0) != 0 || st[6] != 1000) return 58;
    if (sys5(SYS_CHOWN32, (long)path, 0, 0, 0, 0) != -1) return 59;
    int pid = sys_fork();
    if (pid == 0) {
        char *av[] = { "/apps/linuxtest.elf", "cat", 0 };
        sys_execve(av[0], av, 0);
        sys_exit(1);
    }
    return pid > 0 && sys_kill(pid, SIGKILL) == 0 ? 0 : 60;
}

static void test_users(void)
{
    char path[] = "/dev/pts/?";
    int st = -1, n = 0, me = sys_getpid();
    int m = sys_open("/dev/ptmx", O_RDWR);
    sys_ioctl(m, TIOCGPTN, (long)&n);
    path[9] = (char)('0' + n);

    int pid = sys_fork();
    if (pid == 0) sys_exit(as_user(me, path));
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    if (st != 0) {
        char num[] = "linuxtest: as_user stopped at 000\n";
        for (int i = 32, v = (st >> 8) & 255; i > 29; i--, v /= 10) num[i] = (char)('0' + v % 10);
        sys_write_serial(num, sizeof(num) - 1);
    }
    check(st == 0, "limits of an ordinary user");

    /* chown hands the terminal over. */
    st = -1;
    sys5(SYS_CHOWN32, (long)path, 1000, 5, 0, 0);
    pid = sys_fork();
    if (pid == 0) {
        sys5(SYS_SETRESUID32, 1000, 1000, 1000, 0, 0);
        sys_exit(sys_open(path, O_RDWR | O_NOCTTY) >= 0 ? 0 : 1);
    }
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(st == 0, "chown on a pty");
    sys_close(m);
}

/* Start `av` on a new pty and return the master; its number goes to *n. */
static int on_pty(char **av, int *n, int *pid)
{
    int m = sys_open("/dev/ptmx", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (m < 0 || sys_ioctl(m, TIOCGPTN, (long)n) != 0) return -1;
    char path[] = "/dev/pts/?";
    path[9] = (char)('0' + *n);
    *pid = sys_fork();
    if (*pid == 0) {
        sys_setsid();
        int s = sys_open(path, O_RDWR);
        sys_dup2(s, 0); sys_dup2(s, 1); sys_dup2(s, 2);
        if (s > 2) sys_close(s);
        sys_execve(av[0], av, 0);
        sys_exit(127);
    }
    return m;
}

/* Read from `fd` until `want` appears, for up to 5 s. */
static int expect(int fd, const char *want)
{
    static char seen[2048];
    int len = 0;
    unsigned int t0 = sys_uptime();
    while (sys_uptime() - t0 < 500 && len < 2000) {
        long n = sys_read(fd, seen + len, 1);
        if (n != 1) { sys_yield(); continue; }
        len++;
        int w = 0;
        while (want[w]) w++;
        if (len < w) continue;
        int i = 0;
        while (i < w && seen[len - w + i] == want[i]) i++;
        if (i == w) return 1;
    }
    return 0;
}

static void test_pty(void)
{
    char b[64], path[] = "/dev/pts/?";
    struct termios t;
    struct winsize w = { 40, 100, 0, 0 }, got = { 0, 0, 0, 0 };
    int n = -1, m = sys_open("/dev/ptmx", O_RDWR | O_NONBLOCK);
    check(m >= 0 && sys_ioctl(m, TIOCGPTN, (long)&n) == 0 && n >= 0, "/dev/ptmx");
    path[9] = (char)('0' + n);
    int s = sys_open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    check(s >= 0 && sys_ioctl(s, TCGETS, (long)&t) == 0 && (t.c_lflag & ICANON), "/dev/pts and TCGETS");
    check(sys_ioctl(m, TIOCSWINSZ, (long)&w) == 0 && sys_ioctl(s, TIOCGWINSZ, (long)&got) == 0 &&
          got.ws_row == 40 && got.ws_col == 100, "window size");

    sys_write(m, "ax\177b", 4);
    check(sys_read(s, b, 64) == -11, "line mode waits for Enter");
    sys_write(m, "\rnext", 5);
    check(sys_read(s, b, 64) == 3 && b[0] == 'a' && b[1] == 'b' && b[2] == '\n', "line editing");
    check(sys_read(m, b, 64) == 8 && b[2] == '\b' && b[5] == 'b' && b[6] == '\r' && b[7] == '\n', "echo");

    t.c_lflag &= ~(unsigned int)(ICANON | ECHO);
    sys_ioctl(s, TCSETS, (long)&t);
    check(sys_read(s, b, 64) == 4 && b[0] == 'n' && b[3] == 't', "raw mode");
    sys_write(s, "x\ny", 3);
    check(sys_read(m, b, 64) == 4 && b[1] == '\r' && b[2] == '\n', "output newlines");
    sys_close(s);
    check(sys_read(m, b, 64) == -5, "EIO once the other end is closed");
    sys_close(m);
    check(sys_open(path, O_RDWR) == -2, "a closed pty is gone");
    int f = sys_open("/dev/null", O_RDWR);
    check(sys_ioctl(f, TCGETS, (long)&t) == -25, "/dev/null is not a terminal");
    sys_close(f);

    int pid, st = 0;
    char *shell[] = { "/apps/sh.elf", "--user=root", 0 };
    m = on_pty(shell, &n, &pid);
    /* Left arrow, then b before a. */
    sys_write(m, "echo [a]\033[D\033[Db\r", 16);
    check(expect(m, "\n[ba]"), "a shell on a pty, with arrow keys");
    sys_write(m, "\004", 1);
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(st == 0, "Ctrl-D ends the shell");
    sys_close(m);

    char *wait[] = { "/apps/sh.elf", "-c", "echo ready; sleep 60", 0 };
    m = on_pty(wait, &n, &pid);
    int up = expect(m, "ready");
    unsigned int t0 = sys_uptime();
    sys_write(m, "\003", 1);
    while (syscall3(SYS_WAIT4, pid, (long)&st, 1) == 0 && sys_uptime() - t0 < 500) sys_yield();
    check(up && sys_uptime() - t0 < 500, "Ctrl-C reaches the command");
    sys_close(m);

    char *cat[] = { "/apps/linuxtest.elf", "cat", 0 };
    m = on_pty(cat, &n, &pid);
    up = expect(m, "ready");
    sys_close(m);
    syscall3(SYS_WAIT4, pid, (long)&st, 0);
    check(up && st == 1, "closing the terminal sends SIGHUP");
}

static struct sockaddr_in loopback(int port)
{
    struct sockaddr_in sa;
    char *p = (char *)&sa;
    for (unsigned i = 0; i < sizeof sa; i++) p[i] = 0;
    sa.sin_family = AF_INET;
    sa.sin_port   = mk_htons((unsigned short)port);
    sa.sin_addr.s_addr = 0x0100007Fu;       /* 127.0.0.1 */
    return sa;
}

static int same(const char *a, const char *b, int n)
{
    while (n > 0 && *a == *b) { a++; b++; n--; }
    return n <= 0;
}

static void test_sockets(void)
{
    char b[64];
    int err = 0, len = sizeof err;
    struct { int fd; short events, revents; } pf;

    int l = sys_socket(AF_INET, SOCK_STREAM, 0);
    if (l == -100) {                        /* -ENETDOWN */
        sys_write_serial("linuxtest: no network, sockets skipped\n", 39);
        return;
    }
    struct sockaddr_in sa = loopback(2222), peer;
    check(sys_bind(l, &sa, sizeof sa) == 0 && sys_listen(l, 4) == 0, "bind and listen");
    sys_fcntl(l, F_SETFL, O_NONBLOCK);
    check(sys_accept4(l, 0, 0, 0) == -EAGAIN, "non-blocking accept");
    sys_fcntl(l, F_SETFL, 0);
    int l2 = sys_socket(AF_INET, SOCK_STREAM, 0);
    check(sys_bind(l2, &sa, sizeof sa) == 0 ? sys_listen(l2, 4) == -98 : 1,
          "a port has one listener");
    sys_close(l2);

    int pid = sys_fork();
    if (pid == 0) {
        static char big[1000];
        int c = sys_socket(AF_INET, SOCK_STREAM, 0);
        if (sys_connect(c, &sa, sizeof sa) != 0) sys_exit(1);
        sys_write(c, "ping", 4);
        if (sys_read(c, b, sizeof b) != 4 || !same(b, "pong", 4)) sys_exit(2);
        /* More than the socket buffers hold, to a reader that starts late. */
        for (int i = 0; i < 200; i++)
            for (int off = 0; off < 1000; ) {
                for (int k = 0; k < 1000; k++) big[k] = (char)(i + k);
                long n = sys_write(c, big + off, 1000u - (unsigned)off);
                if (n <= 0) sys_exit(3);
                off += (int)n;
            }
        syscall2(SYS_SOCK_SHUTDOWN, c, 1);
        sys_exit(sys_read(c, b, 4) == 3 && sys_read(c, b, 4) == 0 ? 0 : 4);
    }
    len = sizeof peer;
    int s = sys_accept4(l, &peer, &len, 0);
    check(s >= 0 && len == sizeof peer && peer.sin_addr.s_addr == 0x0100007Fu,
          "accept reports the peer");
    check(sys_read(s, b, sizeof b) == 4 && same(b, "ping", 4), "read from a client");
    sys_write(s, "pong", 4);
    syscall2(SYS_NANOSLEEP, (long)&(struct timespec){ 0, 300000000 }, 0);
    long total = 0, n;
    int good = 1;
    while ((n = sys_read(s, b, sizeof b)) > 0)
        for (long i = 0; i < n; i++, total++)
            if (b[i] != (char)(total / 1000 + total % 1000)) good = 0;
    check(n == 0 && total == 200000 && good, "200 KB arrive in order, then EOF");
    check(sys_write(s, "end", 3) == 3, "write after the peer has shut down");
    sys_close(s);
    int st = -1;
    sys_wait4(pid, &st, 0);
    check(st == 0, "client side of the connection");
    sys_close(l);

    /* Nobody listens there now. */
    int c = sys_socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int r = sys_connect(c, &sa, sizeof sa);
    check(r == -115 || r == -111, "non-blocking connect");
    pf.fd = c; pf.events = 4; pf.revents = 0;
    syscall3(SYS_POLL, (long)&pf, 1, 5000);
    len = sizeof err;
    sys_getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &len);
    check(r == -111 || ((pf.revents & 4) && err == 111), "a refused connection is reported");
    sys_close(c);

    int u1 = sys_socket(AF_INET, SOCK_DGRAM, 0), u2 = sys_socket(AF_INET, SOCK_DGRAM, 0);
    sa = loopback(0);
    sys_bind(u1, &sa, sizeof sa);
    len = sizeof sa;
    syscall3(SYS_GETSOCKNAME, u1, (long)&sa, (long)&len);
    check(sa.sin_port != 0, "bind to port 0 picks one");
    check(sys_connect(u2, &sa, sizeof sa) == 0 && sys_write(u2, "one", 3) == 3 &&
          sys_write(u2, "three", 5) == 5, "send datagrams");
    sys_sock_timeout(u1, 1);
    check(sys_read(u1, b, sizeof b) == 3 && sys_read(u1, b, 2) == 2, "datagrams keep their bounds");
    check(sys_read(u1, b, sizeof b) == -EAGAIN, "SO_RCVTIMEO");
    sys_close(u1);
    sys_close(u2);

    int f = sys_open("/etc/resolv.conf", O_RDONLY);
    check(f >= 0 && sys_read(f, b, 11) == 11 && same(b, "nameserver ", 11), "/etc/resolv.conf");
    sys_close(f);
}

int main(int argc, char **argv, char **envp)
{
    if (argc == 2 && str_eq(argv[1], "cat")) {
        sys_write(1, "ready", 5);
        for (;;) sys_yield();
    }
    if (argc > 1) return exec_child(argc, argv, envp);
    test_fds();
    test_exec(argv);
    test_random();
    test_signals();
    test_poll();
    test_files();
    test_process();
    test_users();
    test_pty();
    test_sockets();
    check(deep_stack(200) == 1, "stack grows to 800 KiB");
    return g_fail;
}
