/*
 * signal.c - per-task signal subsystem (Linux i386 model, minimal core).
 *
 * Design points:
 *   - Per-task sig_pending / sig_mask bitmaps live on task_t (added in the
 *     earlier per-task plumbing slice); the per-task handler table lives
 *     here in this file's accessor, alongside the delivery + default-
 *     action machinery.
 *   - Delivery is "polled at safe points": sig_deliver() is called from
 *     schedule() on both the outgoing and incoming tasks.  Default
 *     actions that terminate transition the task to TASK_DEAD so the
 *     existing reaper picks it up via the slot-reuse path - no inline
 *     PD/fd free, which was the regression source pre-#128.
 *   - User handlers run through a frame on the user stack that ends in
 *     SYS_SIGRETURN; see signal_check_user().
 *   - SIGKILL and SIGSTOP cannot have their disposition overridden.
 *     SIGKILL always terminates regardless of mask or installed handler.
 *
 * The legacy g_sigint / keyboard_sigint_consume path was removed in
 * phase 3: the keyboard ISR now delivers SIGINT directly to the focused
 * task via sig_send(), shell tasks install SIG_IGN at startup so they
 * survive Ctrl+C at their own prompt, and shell_exec_elf simply yields
 * until the child reaches TASK_DEAD (the kernel does the killing).
 */

#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/serial.h>
#include <kernel/isr.h>
#include <kernel/syscall.h>
#include <kernel/vmm.h>
#include <kernel/timer.h>
#include <kernel/uaccess.h>
#include <stddef.h>
#include <string.h>

/* Per-task handler table.  Indexed by task_pool slot, not by pid, so
 * lookups don't have to walk the live list.  Keeping it out of task_t
 * itself avoids bloating the struct used by every task accessor and
 * lets the kernel boot before signal.c has been wired up. */
extern struct task *task_get(int i);
extern int          task_count(void);

static ksigaction_t s_actions[MAX_TASKS][NSIG];

/* Map a task_t* back to its slot index by linear search across the
 * pool.  task_count() is tiny (≤ MAX_TASKS) so this is cheaper than
 * carrying an index field on task_t for one subsystem's use. */
static int slot_of(struct task *t)
{
    int n = task_count();
    for (int i = 0; i < n; i++) {
        if (task_get(i) == t)
            return i;
    }
    return -1;
}

/* Default action classifier.  Returns non-zero iff the default action
 * for signo is "terminate" (or "core" - we don't dump cores yet, so
 * core ≡ terminate).  Everything else is treated as "ignore" by
 * default. */
int sig_default_terminates(int signo)
{
    switch (signo) {
    case SIGHUP:
    case SIGINT:
    case SIGQUIT:
    case SIGILL:
    case SIGTRAP:
    case SIGABRT:
    case SIGFPE:
    case SIGKILL:
    case SIGUSR1:
    case SIGSEGV:
    case SIGUSR2:
    case SIGPIPE:
    case SIGALRM:
    case SIGTERM:
        return 1;
    /* SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP - default is ignore/stop, not
     * terminate.  Stop semantics aren't implemented yet (no TASK_STOPPED
     * state); treat as ignore for now. */
    default:
        return 0;
    }
}

void sig_task_init(struct task *t)
{
    if (!t)
        return;
    t->sig_pending = 0;
    t->sig_mask    = 0;
    int slot = slot_of(t);
    if (slot < 0)
        return;
    memset(s_actions[slot], 0, sizeof(s_actions[slot]));   /* SIG_DFL */
    t->alarm_at = 0;
    t->alarm_interval = 0;
}

void sig_task_fork(struct task *child, struct task *parent)
{
    int c = slot_of(child), p = slot_of(parent);
    if (c < 0 || p < 0)
        return;
    memcpy(s_actions[c], s_actions[p], sizeof(s_actions[c]));
    child->sig_mask = parent->sig_mask;
}

int sig_action(struct task *t, int signo, const ksigaction_t *act, ksigaction_t *old)
{
    int slot = slot_of(t);
    if (slot < 0 || signo < 1 || signo > SIG_MAX)
        return -1;
    if (act && (signo == SIGKILL || signo == SIGSTOP))
        return -1;
    ksigaction_t prev = s_actions[slot][signo];
    if (act)
        s_actions[slot][signo] = *act;
    if (old)
        *old = prev;
    return 0;
}

/* The lowest pending, unmasked signal with a user handler, or 0. */
static int next_caught(struct task *t)
{
    uint32_t ready = t->sig_pending & ~t->sig_mask;
    for (int sig = 1; ready && sig <= SIG_MAX; sig++) {
        if (!(ready & SIG_BIT(sig)) || sig == SIGKILL)
            continue;
        sig_handler_t h = sig_get_handler(t, sig);
        if (h != SIG_DFL && h != SIG_IGN)
            return sig;
    }
    return 0;
}

int sig_interrupted(void)
{
    struct task *t = task_current();
    return t && next_caught(t) != 0;
}

void sig_syscall_exit(registers_t *regs, uint32_t nr)
{
    if (regs->eax != (uint32_t)ERESTARTSYS_RET)
        return;
    struct task *t = task_current();
    int sig = t ? next_caught(t) : 0;
    if ((regs->cs & 3u) == 3u &&
        (!sig || (s_actions[slot_of(t)][sig].flags & SA_RESTART))) {
        regs->eax  = nr;
        regs->eip -= 2u;        /* back onto the int $0x80 */
    } else {
        regs->eax = (uint32_t)EINTR_RET;
    }
}

uint32_t sig_set_alarm(struct task *t, uint32_t ticks, uint32_t interval)
{
    uint32_t now  = timer_get_ticks();
    uint32_t left = (t->alarm_at && (int32_t)(t->alarm_at - now) > 0) ? t->alarm_at - now : 0;
    uint32_t at   = ticks ? now + ticks : 0;
    if (ticks && !at)
        at = 1;                 /* 0 means "off" */
    t->alarm_interval = interval;
    t->alarm_at = at;
    return left;
}

void sig_send(struct task *t, int signo)
{
    if (!t)
        return;
    if (signo < 1 || signo > SIG_MAX)
        return;
    if (t->state == TASK_DEAD)
        return;
    t->sig_pending |= SIG_BIT(signo);
}

int sig_send_pid(int pid, int signo)
{
    struct task *t = task_by_pid(pid);
    if (!t)
        return -1;
    sig_send(t, signo);
    return 0;
}

int sig_set_handler(struct task *t, int signo, sig_handler_t handler)
{
    if (!t)
        return -1;
    if (signo < 1 || signo > SIG_MAX)
        return -1;
    if (signo == SIGKILL || signo == SIGSTOP)
        return -1;
    int slot = slot_of(t);
    if (slot < 0)
        return -1;
    memset(&s_actions[slot][signo], 0, sizeof(ksigaction_t));
    s_actions[slot][signo].handler = (uint32_t)(uintptr_t)handler;
    s_actions[slot][signo].flags   = SA_RESTART;      /* BSD signal() */
    return 0;
}

static sig_handler_t handler_for(struct task *t, int signo)
{
    int slot = slot_of(t);
    if (slot < 0)
        return SIG_DFL;
    return (sig_handler_t)(uintptr_t)s_actions[slot][signo].handler;
}

sig_handler_t sig_get_handler(struct task *t, int signo)
{
    if (!t || signo < 1 || signo > SIG_MAX)
        return SIG_DFL;
    return handler_for(t, signo);
}

void sig_deliver(struct task *t)
{
    if (!t || t->state == TASK_DEAD || t->locks_held)
        return;

    if (t->alarm_at && (int32_t)(timer_get_ticks() - t->alarm_at) >= 0) {
        t->sig_pending |= SIG_BIT(SIGALRM);
        t->alarm_at = t->alarm_interval ? timer_get_ticks() + t->alarm_interval : 0;
    }

    uint32_t deliverable = t->sig_pending & ~t->sig_mask;
    if (!deliverable)
        return;

    for (int sig = 1; sig <= SIG_MAX; sig++) {
        uint32_t bit = SIG_BIT(sig);
        if (!(deliverable & bit))
            continue;

        /* SIGKILL ignores mask and handler entirely -- except for
         * tasks marked unkillable (idle + shells).  Killing one of
         * those would leave the kernel deadlocked or a VT permanently
         * unusable, so drop the signal silently. */
        if (sig == SIGKILL) {
            t->sig_pending &= ~bit;
            if (t->unkillable) {
                Serial_WriteString("[signal] SIGKILL dropped on unkillable pid=");
                Serial_WriteDec((uint32_t)t->pid);
                Serial_WriteString("\n");
                continue;
            }
            /* Mirror task_exit's zombie decision so a wait4-ing ring-3
             * parent can reap us (and reclaim keyboard focus); status is
             * the POSIX 128+signo shell convention. */
            t->exit_signo = SIGKILL;
            task_terminate(t, 128 + SIGKILL);
            Serial_WriteString("[signal] pid=");
            Serial_WriteDec((uint32_t)t->pid);
            Serial_WriteString(" terminated by SIGKILL\n");
            return;
        }

        sig_handler_t h = handler_for(t, sig);

        if (h == SIG_IGN) {
            t->sig_pending &= ~bit;
            continue;
        }

        if (h == SIG_DFL) {
            t->sig_pending &= ~bit;
            if (sig_default_terminates(sig)) {
                if (t->unkillable) {
                    Serial_WriteString("[signal] sig ");
                    Serial_WriteDec((uint32_t)sig);
                    Serial_WriteString(" dropped on unkillable pid=");
                    Serial_WriteDec((uint32_t)t->pid);
                    Serial_WriteString("\n");
                    continue;
                }
                /* Mirror task_exit's zombie decision so a wait4-ing ring-3
                 * parent reaps us and reclaims keyboard focus; status is
                 * the POSIX 128+signo shell convention (e.g. SIGINT -> 130). */
                t->exit_signo = sig;
                task_terminate(t, 128 + sig);
                Serial_WriteString("[signal] pid=");
                Serial_WriteDec((uint32_t)t->pid);
                Serial_WriteString(" terminated by signal ");
                Serial_WriteDec((uint32_t)sig);
                Serial_WriteString("\n");
                return;
            }
            /* Default action is ignore for the rest. */
            continue;
        }

        /* User handler: signal_check_user() runs it on the way back to
         * ring 3.  Keep looking, a fatal signal may be waiting too. */
    }
}

/* ---------------------------------------------------------------------------
 * Ring-3 trampoline delivery (slice 8 phase 4)
 *
 * Called from isr.c at the end of every interrupt dispatch.  If the
 * interrupted frame is ring 3 AND the calling task has a deliverable
 * (pending & unmasked) signal with a user-installed handler, we build
 * a sigframe on the user stack and redirect regs->eip to the handler.
 * The handler returns into the trampoline at the bottom of the
 * sigframe, which executes SYS_SIGRETURN to restore state.
 *
 * Default-action / SIG_IGN cases are handled at schedule()'s
 * sig_deliver instead -- they don't need a user-stack trampoline,
 * just kernel-side state mutation.  Those run before we ever return
 * to user mode, so a default-terminate task never reaches this
 * function (it's TASK_DEAD by then).
 * --------------------------------------------------------------------------- */

/* Trampoline bytes: movl $SYS_SIGRETURN, %eax; int $0x80; nop.
 * Constant so the compiler embeds it in .rodata; we memcpy at delivery. */
static const uint8_t s_sigreturn_trampoline[8] = {
    0xb8,
    (uint8_t)(SYS_SIGRETURN      ),
    (uint8_t)(SYS_SIGRETURN >>  8),
    (uint8_t)(SYS_SIGRETURN >> 16),
    (uint8_t)(SYS_SIGRETURN >> 24),
    0xcd, 0x80,
    0x90,
};

/* The sigframe must lie in the user stack.  ESP is whatever ring 3 left in it,
 * so without this check the kernel would write the frame anywhere it can. */
int sig_frame_in_stack(uint32_t base)
{
    return base >= USER_STACK_TOP - USER_STACK_PAGES * 4096u &&
           base <= USER_STACK_TOP - sizeof(sigframe_t);
}

/* Flags ring 3 may set for itself: CF PF AF ZF SF TF DF OF AC ID.  IOPL, IF,
 * NT, RF and VM are the kernel's (IOPL=3 would grant raw port I/O). */
#define EFLAGS_USER_MASK 0x00240DD5u
#define EFLAGS_FIXED     0x00000202u   /* IF + the always-one bit */

void sig_restore_frame(registers_t *regs, const sigframe_t *sf)
{
    regs->eip     = sf->saved_eip;
    regs->eflags  = (sf->saved_eflags & EFLAGS_USER_MASK) | EFLAGS_FIXED;
    regs->useresp = sf->saved_useresp;
    regs->eax     = sf->saved_eax;
    regs->ebx     = sf->saved_ebx;
    regs->ecx     = sf->saved_ecx;
    regs->edx     = sf->saved_edx;
    regs->esi     = sf->saved_esi;
    regs->edi     = sf->saved_edi;
    regs->ebp     = sf->saved_ebp;
    /* The frame sits in user memory, so its selectors are not trusted: a
     * ring-0 CS would iret into user code at full privilege. */
    regs->cs      = 0x1Bu;
    regs->ss      = 0x23u;
    regs->ds      = 0x23u;
}

void sig_return(registers_t *regs, const sigframe_t *sf)
{
    /* fxrstor needs 16-byte alignment, which interrupt entry does not give the
     * stack, so align by hand. */
    uint8_t raw[512 + 15], *fpu = (uint8_t *)(((uintptr_t)raw + 15u) & ~15u);

    sig_restore_frame(regs, sf);
    task_current()->sig_mask = sf->saved_mask & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
    memcpy(fpu, sf->fpu, 512);
    /* fxrstor faults on reserved MXCSR bits, and ring 3 could have set them. */
    *(uint32_t *)(void *)(fpu + 24) &= 0xFFBFu;
    __asm__ volatile("fxrstor (%0)" :: "r"(fpu) : "memory");
}

void signal_check_user(registers_t *regs)
{
    /* Only consider tasks about to iret to ring 3.  The CS low two
     * bits encode the requested privilege level; user code segments
     * are RPL=3 (0x1B == GDT index 3 | RPL 3). */
    if ((regs->cs & 0x3u) != 0x3u)
        return;

    struct task *t = task_current();
    if (!t)
        return;

    /* A fatal signal ends the task here and now, with its files closed properly.
     * (schedule() does it for tasks that never come this way.) */
    for (int sig = 1; !t->unkillable && sig <= SIG_MAX; sig++) {
        uint32_t ready = t->sig_pending & (~t->sig_mask | SIG_BIT(SIGKILL));
        if (!(ready & SIG_BIT(sig)) || !sig_default_terminates(sig) ||
            (sig != SIGKILL && sig_get_handler(t, sig) != SIG_DFL))
            continue;
        t->exit_signo  = sig;
        t->exit_status = 128 + sig;
        task_exit();   /* noreturn */
    }

    int sig = next_caught(t);
    if (!sig)
        return;
    ksigaction_t act = s_actions[slot_of(t)][sig];

    /* The ABI wants ESP + 4 on a 16-byte boundary at function entry. */
    uint32_t base = ((regs->useresp - sizeof(sigframe_t)) & ~15u) - 4u;
    if (!sig_frame_in_stack(base) || !uaccess_ok(base, sizeof(sigframe_t), 1)) {
        Serial_WriteString("[signal] no user stack for handler; killing pid=");
        Serial_WriteDec((uint32_t)t->pid);
        Serial_WriteString("\n");
        t->exit_status = SIGSEGV;
        t->exit_signo  = SIGSEGV;
        task_exit();   /* noreturn */
    }
    sigframe_t *uf = (sigframe_t *)(uintptr_t)base;

    uf->ret_addr     = base + (uint32_t)offsetof(sigframe_t, trampoline);
    uf->signo        = (uint32_t)sig;
    uf->info         = base + (uint32_t)offsetof(sigframe_t, siginfo);
    uf->uctx         = base + (uint32_t)offsetof(sigframe_t, ucontext);
    uf->saved_eip    = regs->eip;
    uf->saved_cs     = regs->cs;
    uf->saved_eflags = regs->eflags;
    uf->saved_useresp= regs->useresp;
    uf->saved_ss     = regs->ss;
    uf->saved_eax    = regs->eax;
    uf->saved_ebx    = regs->ebx;
    uf->saved_ecx    = regs->ecx;
    uf->saved_edx    = regs->edx;
    uf->saved_esi    = regs->esi;
    uf->saved_edi    = regs->edi;
    uf->saved_ebp    = regs->ebp;
    uf->saved_ds     = regs->ds;
    uf->magic        = SIGFRAME_MAGIC;
    /* rt_sigsuspend swapped the mask; the handler's return puts it back. */
    uf->saved_mask   = t->sig_suspended ? t->sig_saved_mask : t->sig_mask;
    t->sig_suspended = 0;
    memcpy(uf->trampoline, s_sigreturn_trampoline, sizeof(s_sigreturn_trampoline));

    memset(uf->siginfo, 0, sizeof(uf->siginfo));
    uf->siginfo[0] = (uint32_t)sig;

    /* Linux gregs order, so that programs which look at the context can. */
    uint32_t *g = uf->ucontext;
    memset(g, 0, sizeof(uf->ucontext));
    g[5]  = t->tls_gs; g[6]  = regs->ds;  g[7]  = regs->ds;      g[8]  = regs->ds;
    g[9]  = regs->edi; g[10] = regs->esi; g[11] = regs->ebp;     g[12] = regs->useresp;
    g[13] = regs->ebx; g[14] = regs->edx; g[15] = regs->ecx;     g[16] = regs->eax;
    g[19] = regs->eip; g[20] = regs->cs;  g[21] = regs->eflags;  g[22] = regs->useresp;
    g[23] = regs->ss;  g[25] = uf->saved_mask; g[27] = uf->saved_mask;

    /* The kernel leaves the FPU alone, so it still holds the program's state. */
    uint8_t raw[512 + 15], *fpu = (uint8_t *)(((uintptr_t)raw + 15u) & ~15u);
    __asm__ volatile("fxsave (%0)" :: "r"(fpu) : "memory");
    memcpy(uf->fpu, fpu, 512);

    /* Redirect iret to the handler with esp at the sigframe head.
     * Handler is invoked cdecl with [esp]=ret_addr, [esp+4]=signo. */
    regs->useresp = base;
    regs->eip     = act.handler;
    regs->eflags &= ~0x500u;            /* TF, DF */

    t->sig_pending &= ~SIG_BIT(sig);
    t->sig_mask |= act.mask[0] & ~(SIG_BIT(SIGKILL) | SIG_BIT(SIGSTOP));
    if (!(act.flags & SA_NODEFER))
        t->sig_mask |= SIG_BIT(sig);
    if (act.flags & SA_RESETHAND)
        sig_set_handler(t, sig, SIG_DFL);
}

int sig_check_and_clear(int signo)
{
    if (signo < 1 || signo > SIG_MAX)
        return 0;
    struct task *t = task_current();
    if (!t)
        return 0;
    uint32_t bit = SIG_BIT(signo);
    if (!(t->sig_pending & bit))
        return 0;
    t->sig_pending &= ~bit;
    return 1;
}
