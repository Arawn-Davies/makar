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

int main(void)
{
    test_fds();
    return g_fail;
}
