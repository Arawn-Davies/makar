/*
 * ringtest.elf - ring 3 must not be able to crash or take over the kernel.
 *
 *   ringtest         run the checks that should all be refused; exit 0 = pass
 *   ringtest div     divide by zero            (parent expects status 8,  SIGFPE)
 *   ringtest ud      illegal instruction       (parent expects status 4,  SIGILL)
 *   ringtest esp     signal with ESP in kernel (parent expects status 11, SIGSEGV)
 *
 * The last three are meant to die, so incore.sh checks their exit status; that
 * the shell survives to check it is the real assertion.
 */

#include "syscall.h"

static int g_fail = 0;

static void check(int ok, const char *what)
{
    unsigned int n = 0;
    while (what[n]) n++;
    sys_write_serial(ok ? "ringtest: ok " : "ringtest: BAD ", ok ? 13 : 14);
    sys_write_serial(what, n);
    sys_write_serial("\n", 1);
    if (!ok) g_fail = 1;
}

/* Rewrite our own sigframe to ask for ring 0 and IOPL 3 on return.  Word
 * offsets follow sigframe_t in kernel/signal.h; signo is word 1. */
static void tamper_handler(int signo)
{
    volatile unsigned int *f = (volatile unsigned int *)&signo - 1;
    f[5]  = 0x08;        /* saved_cs: kernel code */
    f[6] |= 0x3000;      /* saved_eflags: IOPL 3  */
    f[8]  = 0x10;        /* saved_ss: kernel data */
}

static void plain_handler(int signo) { (void)signo; }

/* Read-only MAP_PRIVATE map of page 0 of `fd`.  sys_mmap() is anonymous-only,
 * and the offset (0 here) goes in EBP, which a constraint cannot name. */
static volatile char *map_file(int fd)
{
    long r;
    __asm__ volatile("pushl %%ebp\n\txorl %%ebp, %%ebp\n\tint $0x80\n\tpopl %%ebp"
                     : "=a"(r)
                     : "a"(SYS_MMAP2), "b"(0), "c"(0x1000), "d"(1), "S"(2), "D"(fd)
                     : "memory", "cc");
    return (volatile char *)r;
}

static int refused(long r) { return r < 0 && r > -4096; }

int main(int argc, char **argv)
{
    if (argc > 1 && argv[1][0] == 'd') {
        /* asm: the compiler may turn a C division into a compare. */
        __asm__ volatile("xorl %%ecx, %%ecx\n\txorl %%edx, %%edx\n\tidivl %%ecx"
                         ::: "eax", "ecx", "edx", "cc");
        return 0;
    }
    if (argc > 1 && argv[1][0] == 'u') {
        __asm__ volatile("ud2");
        return 0;
    }
    if (argc > 1 && argv[1][0] == 'e') {
        sys_signal(SIGUSR1, plain_handler);
        __asm__ volatile("movl %0, %%esp\n\tint $0x80\n\thlt"
                         :: "r"(0xC0300000u), "a"(SYS_KILL),
                            "b"(sys_getpid()), "c"(SIGUSR1));
        return 0;
    }

    check(refused(syscall2(SYS_MUNMAP, (long)0xFD000000u, 0x400000)), "munmap framebuffer");
    check(refused(syscall2(SYS_MUNMAP, (long)0xC0100000u, 0x1000)), "munmap kernel image");
    check(refused(syscall2(SYS_MUNMAP, (long)0xBFFEF000u, 0x2000)), "munmap past the stack top");
    check(refused(syscall2(SYS_MUNMAP, (long)0x90000000u, (long)0xF0000000u)), "munmap wrapping length");
    check(refused(syscall3(SYS_MPROTECT, (long)0xFD000000u, 0x1000, 3)), "mprotect framebuffer");
    check(refused(syscall4(SYS_MMAP2, (long)0xBFFF0000u, 0x1000, 3, 0x32)), "mmap fixed above user space");
    check(refused(syscall4(SYS_MMAP2, 0x50000000, (long)0xF0000000u, 3, 0x32)), "mmap fixed wrapping length");
    check(refused(syscall4(SYS_MMAP2, 0, (long)0x90000000u, 3, 0x22)), "mmap wrapping length");

    /* Every pointer argument is checked: kernel memory, unmapped memory, a
     * range that runs off the end, and pointers nested in user memory. */
    void *kern = (void *)0xC0300000u, *hole = (void *)0x70000000u;
    char tiny[4] = { 0, 'x', 'x', 'x' };
    unsigned int iov[2] = { 0xC0300000u, 16 };
    char *bad_argv[2] = { (char *)kern, 0 };
    int zfd = sys_open("/apps/hello.elf", O_RDONLY);
    check(syscall3(SYS_READ, zfd, (long)kern, 16) == -14, "read into the kernel");
    check(syscall3(SYS_READ, zfd, (long)hole, 16) == -14, "read into a hole");
    check(syscall3(SYS_READ, zfd, (long)0xBFFEFFF8u, 64) == -14, "read past the stack top");
    sys_close(zfd);
    check(syscall3(SYS_WRITE, 2, (long)kern, 16) == -14, "write from the kernel");
    check(syscall3(SYS_WRITEV, 2, (long)iov, 1) == -14, "writev from the kernel");
    check(syscall3(SYS_OPEN, (long)hole, 0, 0) == -14, "open with a bad path");
    check(syscall2(SYS_STAT, (long)"/apps", (long)kern) == -14, "stat into the kernel");
    check(syscall3(SYS_EXECVE, (long)"/apps/hello.elf", (long)bad_argv, 0) == -14, "execve argv from the kernel");
    check(syscall2(SYS_IPC_NBRECV, -1, 0) == -14, "ipc to NULL");
    check(syscall2(SYS_GETCWD, (long)kern, 64) == -14, "getcwd into the kernel");
    syscall2(SYS_DISK_INFO, (long)tiny, 1);
    check(tiny[1] == 'x' && tiny[2] == 'x', "disk_info respects a tiny buffer");
    volatile char *lazy = (volatile char *)sys_mmap(0, 0x2000, 3, 0x22, -1, 0);
    check(syscall2(SYS_GETCWD, (long)lazy + 0xFFE, 64) > 0, "untouched mmap pages are accepted");

    /* Numbers musl uses that once reached a Makar call: madvise (reboot),
     * getdents64 (shut down), tkill (installer). */
    check(syscall3(219, 0, 0, 0) == 0 && syscall3(220, -1, 0, 0) < 0 &&
          syscall2(238, 0, 0) < 0, "Linux numbers never reach a Makar call");

    /* The calls that check their own pointers (syscall_linux.c). */
    int dfd = sys_open("/apps", O_RDONLY);
    check(syscall3(SYS_GETDENTS64, dfd, (long)kern, 512) == -14, "getdents64 into the kernel");
    sys_close(dfd);
    check(syscall2(SYS_STAT64, (long)"/apps", (long)kern) == -14, "stat64 into the kernel");
    check(syscall2(SYS_STAT64, (long)kern, (long)tiny) == -14, "stat64 of a kernel path");
    check(syscall3(SYS_POLL, (long)kern, 1, 0) == -14, "poll on kernel memory");
    check(syscall4(SYS_NEWSELECT, 3, (long)kern, 0, 0) == -14, "select on kernel memory");
    check(syscall3(SYS_RT_SIGACTION, SIGUSR2, 0, (long)kern) == -14, "sigaction into the kernel");
    check(syscall3(SYS_READV, 0, (long)kern, 1) == -14, "readv with a kernel iovec");
    check(syscall1(SYS_UNAME, (long)kern) == -14, "uname into the kernel");
    check(syscall2(SYS_CLOCK_GETTIME64, 0, (long)kern) == -14, "clock_gettime64 into the kernel");

    long brk0 = sys_brk(0);
    check(sys_brk((void *)0xD0000000u) == brk0, "brk into the kernel");

    /* The valid cases must still work. */
    volatile char *p = (volatile char *)sys_mmap(0, 0x2000, 3, 0x22, -1, 0);
    p[0] = 1; p[0x1000] = 2;
    check(p[0] == 1 && p[0x1000] == 2, "mmap usable");
    check(sys_munmap((void *)p, 0x2000) == 0, "munmap own mapping");

    /* Pages shared with other programs.  A read-only file map is the page
     * cache's own frame: making it writable must give us a private copy. */
    int fd = sys_open("/apps/hello.elf", O_RDONLY);
    volatile char *f1 = map_file(fd);
    check(syscall3(SYS_MPROTECT, (long)f1, 0x1000, 3) == 0, "mprotect own file map");
    f1[0] = 'X';
    volatile char *f2 = map_file(fd);
    check(f1[0] == 'X' && f2[0] == 0x7F, "mprotect write stays private");
    sys_close(fd);

    /* munmap of a surface drops our mapping, not the surface's pages. */
    int sid = sys_surface_create(8, 8);
    volatile unsigned int *s1 = (volatile unsigned int *)sys_surface_map(sid);
    s1[0] = 0x1234;
    sys_munmap((void *)s1, 0x1000);
    volatile unsigned int *m = (volatile unsigned int *)sys_mmap(0, 0x8000, 3, 0x22, -1, 0);
    for (int i = 0; i < 8; i++) m[i * 1024] = 0x5555;   /* reuse any freed frame */
    volatile unsigned int *s2 = (volatile unsigned int *)sys_surface_map(sid);
    check(s2[0] == 0x1234, "munmap keeps surface pages");

    /* fork must leave a surface shared, in both directions. */
    int pid = sys_fork();
    if (pid == 0) { s2[1] = 7; sys_exit(0); }
    s2[2] = 9;
    sys_wait4(pid, 0, 0);
    volatile unsigned int *s3 = (volatile unsigned int *)sys_surface_map(sid);
    check(s2[1] == 7 && s3[1] == 7 && s3[2] == 9, "surface shared across fork");
    sys_surface_destroy(sid);

    sys_signal(SIGUSR1, tamper_handler);
    sys_kill(sys_getpid(), SIGUSR1);
    unsigned int cs, fl;
    __asm__ volatile("movl %%cs, %0\n\tpushfl\n\tpopl %1" : "=r"(cs), "=r"(fl));
    check((cs & 3) == 3, "sigreturn keeps ring 3");
    check((fl & 0x3000) == 0, "sigreturn keeps IOPL 0");

    return g_fail;
}
