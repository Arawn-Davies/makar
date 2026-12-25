/*
 * uaccess.c - validation of pointers passed in from ring 3.  See
 * kernel/uaccess.h.
 *
 * Checking once at entry is enough: a task has a single thread and its address
 * space is not shared, so nothing can unmap a page behind a running syscall.
 */
#include <kernel/uaccess.h>
#include <kernel/syscall.h>
#include <kernel/isr.h>
#include <kernel/task.h>
#include <kernel/vmm.h>
#include <kernel/ipc.h>
#include <makar_abi.h>

#define PTE_P   0x1u
#define PTE_W   0x2u
#define PTE_U   0x4u
#define PDE_PS  0x80u

#define EFAULT_RET      (-14)
#define UACCESS_STR_MAX 0x10000u   /* longest accepted string (URLs, commands) */

/* An unmapped page the page-fault handler would fill on demand; the ranges
 * mirror try_handle_anon_fault() in debug.c. */
static int is_reserved(const task_t *t, uint32_t a)
{
    if (t->user_brk_base && a >= t->user_brk_base && a < t->user_brk)
        return 1;
    if (t->user_brk && a >= USER_STACK_TOP - USER_STACK_PAGES * 0x1000u)
        return a < USER_STACK_TOP;
    return t->mmap_next && a >= USER_MMAP_BASE && a < t->mmap_next;
}

/* `va` is the first byte accessed in its page, not the page base: the heap can
 * end mid-page, and past the break nothing gets filled in. */
static int page_ok(const task_t *t, uint32_t va, int write)
{
    uint32_t pde = t->page_dir[va >> 22];
    if (!(pde & PTE_P))
        return is_reserved(t, va);
    if (!(pde & PTE_U) || (pde & PDE_PS))
        return 0;
    uint32_t pte = ((uint32_t *)(pde & ~0xFFFu))[(va >> 12) & 0x3FFu];
    if (!(pte & PTE_P))
        return is_reserved(t, va);
    if (!(pte & PTE_U))
        return 0;
    /* A COW page is read-only but the fault handler makes it writable. */
    return !write || (pte & (PTE_W | VMM_PTE_COW));
}

int uaccess_ok(uint32_t addr, uint32_t len, int write)
{
    const task_t *t = task_current();
    if (len == 0)
        return 1;
    if (!t || !t->page_dir || !vmm_user_range_ok(addr, len))
        return 0;
    uint32_t end = addr + len;
    for (uint32_t va = addr; va < end; va = (va & ~0xFFFu) + 0x1000u)
        if (!page_ok(t, va, write))
            return 0;
    return 1;
}

int uaccess_str_ok(uint32_t addr)
{
    for (uint32_t n = 0; n < UACCESS_STR_MAX; n++) {
        uint32_t a = addr + n;
        if ((n == 0 || (a & 0xFFFu) == 0) && !uaccess_ok(a, 1, 0))
            return 0;
        if (*(const volatile char *)(uintptr_t)a == '\0')
            return 1;
    }
    return 0;
}

enum { U_STR, U_IN, U_OUT };      /* string, kernel reads it, kernel writes it */
enum { R_BX, R_CX, R_DX, R_FIXED };

typedef struct {
    uint16_t nr;
    uint8_t  arg;     /* register holding the pointer                         */
    uint8_t  kind;
    uint8_t  len;     /* register holding the element count, or R_FIXED (one) */
    uint8_t  null_ok; /* the handler gives NULL a meaning                     */
    uint16_t size;    /* bytes per element                                    */
} uarg_t;

static const uarg_t s_uargs[] = {
    { SYS_READ,          R_CX, U_OUT, R_DX,    0, 1 },
    { SYS_WRITE,         R_CX, U_IN,  R_DX,    0, 1 },
    { SYS_WRITEV,        R_CX, U_IN,  R_DX,    0, 8 },
    { SYS_OPEN,          R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_UNLINK,        R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_EXECVE,        R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_CHDIR,         R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_RENAME,        R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_RENAME,        R_CX, U_STR, R_FIXED, 0, 0 },
    { SYS_MKDIR,         R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_RMDIR,         R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_PIPE,          R_BX, U_OUT, R_FIXED, 0, 8 },
    { SYS_WAIT4,         R_CX, U_OUT, R_FIXED, 1, 4 },
    { SYS_GETTIMEOFDAY,  R_BX, U_OUT, R_FIXED, 0, sizeof(struct timeval) },
    { SYS_CLOCK_GETTIME, R_CX, U_OUT, R_FIXED, 0, sizeof(struct timespec) },
    { SYS_SET_THREAD_AREA, R_BX, U_OUT, R_FIXED, 0, 16 },
    { SYS_STAT,          R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_STAT,          R_CX, U_OUT, R_FIXED, 0, sizeof(struct stat) },
    { SYS_FSTAT,         R_CX, U_OUT, R_FIXED, 0, sizeof(struct stat) },
    { SYS_GETRANDOM,     R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_CONNECT,       R_CX, U_IN,  R_FIXED, 0, sizeof(struct sockaddr_in) },

    { SYS_READDIR,       R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_READDIR,       R_DX, U_OUT, R_FIXED, 0, sizeof(struct dirent) },
    { SYS_PUTCH_AT,      R_BX, U_IN,  R_CX,    0, sizeof(tty_cell_t) },
    { SYS_WRITE_FILE,    R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_WRITE_FILE,    R_CX, U_IN,  R_DX,    0, 1 },
    { SYS_LS_DIR,        R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_LS_DIR,        R_CX, U_OUT, R_DX,    0, 1 },
    { SYS_DISK_INFO,     R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_PCI_INFO,      R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_DELETE_FILE,   R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_RENAME_FILE,   R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_RENAME_FILE,   R_CX, U_STR, R_FIXED, 0, 0 },
    { SYS_DELETE_DIR,    R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_WRITE_SERIAL,  R_BX, U_IN,  R_CX,    0, 1 },
    { SYS_GETCWD,        R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_SETMODE,       R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_FGCOL,         R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_BGCOL,         R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_MOUNT,         R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_MOUNT,         R_CX, U_STR, R_FIXED, 0, 0 },
    { SYS_UMOUNT,        R_BX, U_STR, R_FIXED, 1, 0 },
    { SYS_MKFS,          R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_MKFS,          R_CX, U_STR, R_FIXED, 0, 0 },
    { SYS_GETHOSTNAME,   R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_WHOAMI,        R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_VT_OPEN_APP,   R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_VT_TAKE_APP,   R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_VT_SETNAME,    R_BX, U_STR, R_FIXED, 1, 0 },
    { SYS_VT_GETNAME,    R_CX, U_OUT, R_DX,    0, 1 },
    { SYS_STATFS,        R_BX, U_OUT, R_FIXED, 1, 4 },
    { SYS_STATFS,        R_CX, U_OUT, R_FIXED, 1, 4 },
    { SYS_IPC_SEND,      R_CX, U_IN,  R_FIXED, 0, sizeof(ipc_msg_t) },
    { SYS_IPC_RECV,      R_CX, U_OUT, R_FIXED, 0, sizeof(ipc_msg_t) },
    { SYS_IPC_SENDREC,   R_CX, U_OUT, R_FIXED, 0, sizeof(ipc_msg_t) },
    { SYS_IPC_NBRECV,    R_CX, U_OUT, R_FIXED, 0, sizeof(ipc_msg_t) },
    { SYS_LOGIN,         R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_LOGIN,         R_CX, U_STR, R_FIXED, 0, 0 },
    { SYS_PASSWD,        R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_PASSWD,        R_CX, U_STR, R_FIXED, 0, 0 },
    { SYS_NET_INFO,      R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_NET_CONFIG,    R_BX, U_IN,  R_FIXED, 0, sizeof(net_cfg_t) },
    { SYS_NET_RESOLVE,   R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_NET_RESOLVE,   R_CX, U_OUT, R_FIXED, 0, 4 },
    { SYS_WGET,          R_BX, U_STR, R_FIXED, 0, 0 },
    { SYS_WGET,          R_CX, U_STR, R_FIXED, 0, 0 },
    { SYS_VIDEO_NAME,    R_BX, U_OUT, R_CX,    0, 1 },
    { SYS_CLIP_SET,      R_BX, U_IN,  R_CX,    1, 1 },
    { SYS_CLIP_GET,      R_BX, U_OUT, R_CX,    1, 1 },
};

static uint32_t reg_arg(const registers_t *r, uint8_t which)
{
    return which == R_BX ? r->ebx : which == R_CX ? r->ecx : r->edx;
}

/* execve's argv or envp: a NULL-terminated array of strings, or NULL. */
static int check_strv(uint32_t v)
{
    for (; v; v += 4u) {
        if (!uaccess_ok(v, 4, 0)) return 0;
        uint32_t s = *(const uint32_t *)(uintptr_t)v;
        if (!s) break;
        if (!uaccess_str_ok(s)) return 0;
    }
    return 1;
}

/* Arguments a flat table can't describe: pointers inside user memory, and
 * sizes packed into other arguments. */
static int check_special(const registers_t *r)
{
    switch (r->eax) {
    case SYS_EXECVE:
        return check_strv(r->ecx) && check_strv(r->edx);
    case SYS_WRITEV: {
        const uint32_t *iov = (const uint32_t *)(uintptr_t)r->ecx;
        for (uint32_t i = 0; i < r->edx; i++)
            if (!uaccess_ok(iov[i * 2u], iov[i * 2u + 1u], 0)) return 0;
        return 1;
    }
    case SYS_HWCURSOR_DEFINE: {
        uint32_t w = r->ecx >> 16, h = r->ecx & 0xFFFFu;
        if (w > 1024u || h > 1024u) return 0;
        return uaccess_ok(r->ebx, w * h * 4u, 0);
    }
    case SYS_INSTALL_EXEC:
        switch (r->ebx) {
        case 0: case 2: return uaccess_ok(r->ecx, sizeof(install_params_t), 0);
        case 1: return uaccess_ok(r->ecx, sizeof(install_progress_t), 1);
        case 3: return uaccess_ok(r->ecx, INSTALL_MAX_DRIVES * sizeof(install_drive_t), 1);
        default: return 1;            /* the handler rejects the command */
        }
    default:
        return 1;
    }
}

int uaccess_check_syscall(const registers_t *regs)
{
    /* Kernel callers (ktest drives the dispatcher directly) pass kernel
     * pointers and are trusted. */
    if ((regs->cs & 3u) != 3u)
        return 0;

    for (unsigned i = 0; i < sizeof(s_uargs) / sizeof(s_uargs[0]); i++) {
        const uarg_t *a = &s_uargs[i];
        if (a->nr != regs->eax)
            continue;
        uint32_t p = reg_arg(regs, a->arg);
        if (!p && a->null_ok)
            continue;
        if (a->kind == U_STR) {
            if (!uaccess_str_ok(p)) return EFAULT_RET;
            continue;
        }
        uint32_t count = (a->len == R_FIXED) ? 1u : reg_arg(regs, a->len);
        if (count > USER_STACK_TOP / a->size)
            return EFAULT_RET;        /* more than the address space holds */
        if (!uaccess_ok(p, count * a->size, a->kind == U_OUT))
            return EFAULT_RET;
    }
    return check_special(regs) ? 0 : EFAULT_RET;
}
