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

int main(int argc, char **argv, char **envp)
{
    if (argc > 1) return exec_child(argc, argv, envp);
    test_fds();
    test_exec(argv);
    test_random();
    check(deep_stack(200) == 1, "stack grows to 800 KiB");
    return g_fail;
}
