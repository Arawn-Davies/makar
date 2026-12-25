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

int main(int argc, char **argv, char **envp)
{
    if (argc > 1) return exec_child(argc, argv, envp);
    test_fds();
    test_exec(argv);
    test_random();
    test_signals();
    test_poll();
    test_files();
    test_process();
    check(deep_stack(200) == 1, "stack grows to 800 KiB");
    return g_fail;
}
