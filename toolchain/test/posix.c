/*
 * posix.c -- what ordinary hosted programs expect of the system, checked through
 * musl.  Built static and dynamic; run by shell-smoke.sh.  Prints one line per
 * check to stderr and exits non-zero if any failed.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pty.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int fails;

static void check(int ok, const char *what)
{
    fprintf(stderr, "musl: %s %s\n", ok ? "ok" : "BAD", what);
    fails += !ok;
}

static volatile sig_atomic_t got;
static void on_sig(int s) { got = s; }

static void files(void)
{
    char buf[64];
    struct stat st;
    FILE *f = fopen("/tmp/musl.txt", "w");
    check(f && fprintf(f, "%s %d %.3f\n", "line", 42, 2.5) == 14 && fclose(f) == 0, "fprintf to a file");
    f = fopen("/tmp/musl.txt", "r");
    check(f && fgets(buf, sizeof(buf), f) && !strcmp(buf, "line 42 2.500\n"), "fgets");
    check(f && fseek(f, 5, SEEK_SET) == 0 && fscanf(f, "%63s", buf) == 1 && !strcmp(buf, "42"), "fseek and fscanf");
    if (f) fclose(f);
    check(stat("/tmp/musl.txt", &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 14, "stat");
    check(stat("/tmp", &st) == 0 && S_ISDIR(st.st_mode), "stat on a directory");
    check(unlink("/tmp/musl.txt") == 0 && access("/tmp/musl.txt", F_OK) == -1 && errno == ENOENT, "unlink");

    int n = 0, me = 0;
    DIR *d = opendir("/apps");
    for (struct dirent *e; d && (e = readdir(d)); n++)
        me += !strcmp(e->d_name, "sh.elf");
    if (d) closedir(d);
    check(n > 20 && me == 1, "readdir");
    check(realpath("/apps/../apps/./sh.elf", buf) && !strcmp(buf, "/apps/sh.elf"), "realpath");
    check(chdir("/apps") == 0 && getcwd(buf, sizeof(buf)) && !strcmp(buf, "/apps"), "chdir and getcwd");
}

static void processes(char *self)
{
    int st = 0;
    pid_t p = fork();
    if (p == 0) {
        errno = 5;                     /* errno lives in TLS */
        setenv("MUSL_CHILD", "yes", 1);
        execl(self, self, "child", (char *)0);
        _exit(99);
    }
    check(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 7, "fork, setenv, exec, waitpid");

    char *av[] = { self, "child", 0 };
    char *ev[] = { "MUSL_CHILD=yes", 0 };
    st = 0;
    check(posix_spawn(&p, self, 0, 0, av, ev) == 0 && waitpid(p, &st, 0) == p &&
          WIFEXITED(st) && WEXITSTATUS(st) == 7, "posix_spawn");
    check(posix_spawn(&p, "/apps/none", 0, 0, av, ev) == ENOENT, "posix_spawn reports ENOENT");

    p = fork();
    if (p == 0) for (;;) pause();
    kill(p, SIGTERM);
    check(waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "WIFSIGNALED");
    p = fork();
    if (p == 0) abort();
    check(waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT, "abort");
}

static void signals(void)
{
    struct sigaction sa = { .sa_handler = on_sig };
    sigset_t set, old;
    sigaction(SIGUSR1, &sa, 0);
    raise(SIGUSR1);
    check(got == SIGUSR1, "sigaction and raise");
    got = 0;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    raise(SIGUSR1);
    int early = got;
    sigsuspend(&old);
    check(!early && got == SIGUSR1, "sigsuspend");
    sigprocmask(SIG_SETMASK, &old, 0);

    sigaction(SIGALRM, &sa, 0);
    alarm(1);
    struct timespec ts = { 5, 0 }, left;
    check(nanosleep(&ts, &left) == -1 && errno == EINTR && left.tv_sec >= 3, "alarm interrupts nanosleep");
}

static void waiting(void)
{
    int p[2];
    char c = 0;
    pipe(p);
    struct pollfd pf = { p[0], POLLIN, 0 };
    check(poll(&pf, 1, 50) == 0, "poll timeout");
    write(p[1], "z", 1);
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(p[0], &rd);
    struct timeval tv = { 1, 0 };
    check(select(p[0] + 1, &rd, 0, 0, &tv) == 1 && FD_ISSET(p[0], &rd) &&
          read(p[0], &c, 1) == 1 && c == 'z', "select");
    FILE *f = popen("echo Hello; exit 3", "r");
    char buf[64] = "";
    check(f && fgets(buf, sizeof(buf), f) && !strcmp(buf, "Hello\n") && WEXITSTATUS(pclose(f)) == 3, "popen");
    close(p[0]);
    close(p[1]);
}

static void library(void)
{
    char buf[80];
    unsigned char a[32], b[32];
    check(getentropy(a, 32) == 0 && getentropy(b, 32) == 0 && memcmp(a, b, 32), "getentropy");
    snprintf(buf, sizeof(buf), "%.6f %g %Lf", sqrt(2.0), 1e100, 0.5L);
    check(!strcmp(buf, "1.414214 1e+100 0.500000"), "floating-point printf");
    check(strtod("3.25e2", 0) == 325.0, "strtod");

    char *m = malloc(3 << 20);
    int ok = m != 0;
    if (m) memset(m, 'q', 3 << 20);
    m = realloc(m, 6 << 20);
    ok = ok && m && m[0] == 'q' && m[(3 << 20) - 1] == 'q';
    free(m);
    check(ok, "large malloc and realloc");

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    usleep(50000);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    check(ms >= 45 && ms < 2000, "usleep and clock_gettime");
    check(time(0) > 1700000000, "time");

    struct utsname u;
    check(uname(&u) == 0 && !strcmp(u.machine, "i686") && strstr(u.version, "Makar"), "uname");
    check(sysconf(_SC_OPEN_MAX) == 64, "sysconf");
}

static void terminals(void)
{
    int m, s, st;
    char name[64], buf[64];
    struct termios t;
    struct winsize w = { 30, 90, 0, 0 };
    check(openpty(&m, &s, name, 0, &w) == 0 && isatty(s) && isatty(m), "openpty");
    check(ttyname(s) && !strcmp(ttyname(s), name), "ttyname");
    check(tcgetattr(s, &t) == 0, "tcgetattr");
    cfmakeraw(&t);
    check(tcsetattr(s, TCSANOW, &t) == 0 && write(m, "\r", 1) == 1 &&
          read(s, buf, 1) == 1 && buf[0] == '\r', "raw mode");
    close(m);
    close(s);

    pid_t pid = forkpty(&m, 0, 0, &w);
    if (pid == 0) {
        int fd = open("/dev/tty", O_RDWR);
        struct winsize g;
        ioctl(fd, TIOCGWINSZ, &g);
        dprintf(fd, "%d %d %d", g.ws_row, g.ws_col, tcgetpgrp(fd) == getpid());
        _exit(0);
    }
    int n = 0, r;
    while ((r = read(m, buf + n, sizeof(buf) - 1 - n)) > 0) n += r;
    buf[n] = 0;
    waitpid(pid, &st, 0);
    check(!strcmp(buf, "30 90 1"), "forkpty and /dev/tty");
    close(m);
    int f = open("/tmp/tty.txt", O_RDWR | O_CREAT, 0600);
    check(!isatty(f) && errno == ENOTTY, "a file is not a terminal");
    close(f);
    unlink("/tmp/tty.txt");
}

int main(int argc, char **argv)
{
#ifndef __makar__
#error "build this with i686-makar-gcc"
#endif
    if (argc > 1 && !strcmp(argv[1], "child")) {
        const char *v = getenv("MUSL_CHILD");
        return v && !strcmp(v, "yes") ? 7 : 1;
    }
    files();
    processes(argv[0]);
    signals();
    waiting();
    terminals();
    library();
    fprintf(stderr, "musl: %d failed\n", fails);
    return fails != 0;
}
