/* cred.c - what users other than root may do.
 *
 * Everything started from the machine's own screens runs as root.  A program such
 * as an SSH server can switch to another user, and from then on these rules apply.
 *
 * Files have no owners on disk, so access goes by path: a user may change files in
 * their own home directory and /tmp, and read everything but other people's homes,
 * /root, the password file, the kernel log and mounted disks.
 */

#include <kernel/cred.h>
#include <kernel/auth.h>
#include <kernel/fd.h>
#include <kernel/isr.h>
#include <kernel/pty.h>
#include <kernel/syscall.h>
#include <kernel/task.h>
#include <kernel/vfs.h>
#include <string.h>

#define EPERM  1

/* The caller, or NULL if no rules apply to it. */
static const task_t *limited(void)
{
    const task_t *t = task_current();
    return t && t->cred.euid != 0 ? t : NULL;
}

/* What follows `dir` in `path`: "" for dir itself, "/..." for something in it,
 * NULL if path is elsewhere. */
static const char *below(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (strncmp(path, dir, n) != 0 || (path[n] && path[n] != '/'))
        return NULL;
    return path + n;
}

/* What follows the caller's home directory in `abs`, as below() gives it. */
static const char *below_home(const task_t *t, const char *abs)
{
    const char *rest = below(abs, "/home");
    if (!rest || !*rest || !t->user[0])
        return NULL;
    size_t n = strlen(t->user);
    if (strncmp(rest + 1, t->user, n) != 0 || (rest[1 + n] && rest[1 + n] != '/'))
        return NULL;
    return rest + 1 + n;
}

/* The same file can be reached by several names: FAT ignores case and dots and
 * spaces at the end, ISO 9660 a ";1".  Reduce them to one. */
static void plain_path(const char *abs, char out[VFS_PATH_MAX])
{
    size_t o = 0;
    int version = 0;
    for (const char *p = abs; *p && o < VFS_PATH_MAX - 1; p++) {
        if (*p == '/') {
            while (o && (out[o - 1] == '.' || out[o - 1] == ' ')) o--;
            version = 0;
        }
        if (*p == ';') version = 1;
        if (!version)
            out[o++] = *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
    }
    while (o && (out[o - 1] == '.' || out[o - 1] == ' ')) o--;
    out[o] = '\0';
}

static int may_use_device(const char *name)
{
    static const char *const ok[] = {
        "null", "zero", "random", "urandom", "tty", "ptmx", NULL
    };
    for (int i = 0; ok[i]; i++)
        if (strcmp(name, ok[i]) == 0)
            return 1;
    return strncmp(name, "pts/", 4) == 0;       /* pty_open_slave() checks the owner */
}

int cred_may_access(const char *abs, int write)
{
    static const char *const hidden[] = { "/root", "/etc/shadow", "/log", NULL };
    const task_t *t = limited();
    const char *rest;
    char path[VFS_PATH_MAX];

    if (!t)
        return 1;
    if ((rest = below(abs, "/dev")) != NULL)
        return *rest ? may_use_device(rest + 1) : !write;
    if ((rest = below_home(t, abs)) != NULL || (rest = below(abs, "/tmp")) != NULL)
        return *rest || !write;
    if (write)
        return 0;

    plain_path(abs, path);
    for (int i = 0; hidden[i]; i++)
        if (below(path, hidden[i]))
            return 0;
    if ((rest = below(path, "/home")) != NULL || (rest = below(path, "/mnt")) != NULL)
        return !*rest;
    return 1;
}

int cred_check_syscall(const registers_t *regs)
{
    const task_t *t = limited();
    if (!t || regs->eax < 1000u)                /* Linux's calls check for themselves */
        return 0;

    switch (regs->eax) {
    case SYS_READDIR:     case SYS_LS_DIR:      case SYS_GETCWD:
    case SYS_WRITE_FILE:  case SYS_DELETE_FILE: case SYS_RENAME_FILE:
    case SYS_DELETE_DIR:
    case SYS_GETHOSTNAME: case SYS_WHOAMI:      case SYS_UPTIME:
    case SYS_STATFS:      case SYS_DISK_INFO:   case SYS_PCI_INFO:
    case SYS_NET_INFO:    case SYS_NET_RESOLVE:
        return 0;

    /* On a pty or a pipe these are escape sequences.  Without one they would
     * draw on the machine's own screen and read its keyboard. */
    case SYS_PUTCH_AT:    case SYS_SET_CURSOR:  case SYS_TTY_CLEAR:
    case SYS_TERM_SIZE:
        return kfd_stdout_is_pipe() ? 0 : -EPERM;
    case SYS_GETKEY: {
        const fd_entry_t *in = fd_get(t->fd_table, 0);
        return in && (in->kind == FD_KIND_PTY || in->kind == FD_KIND_PIPE) ? 0 : -EPERM;
    }
    default:
        return -EPERM;
    }
}

int cred_may_signal(const task_t *to)
{
    const task_t *t = limited();
    return !t || t->cred.euid == to->cred.uid || t->cred.uid == to->cred.uid;
}

uint32_t cred_owner(const char *abs)
{
    const task_t *t = limited();
    int n = pty_number(abs);
    if (n >= 0)
        return pty_owner(n);
    return t && below_home(t, abs) ? t->cred.euid : 0;
}

void cred_set_euid(uint32_t euid)
{
    task_t *t = task_current();
    char name[SHADOW_NAME_MAX + 1] = "";
    if (euid >= CRED_FIRST_UID)
        shadow_user_at((int)(euid - CRED_FIRST_UID), name);
    else if (euid == 0)
        strcpy(name, "root");
    /* The name stays with the task, so that a change to the password file can't
     * hand a running session somebody else's files. */
    strcpy(t->user, name);
    t->cred.euid = euid;
}
