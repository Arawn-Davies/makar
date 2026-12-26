#ifndef _KERNEL_SIGNAL_H
#define _KERNEL_SIGNAL_H

#include <stdint.h>

#include <makar_signals.h>

/* Number of signal slots carried in the per-task pending/mask bitmaps
 * and in the per-task handler table.  Bit (n-1) corresponds to signal
 * n, so this is one past the highest signal number we support. */
#define SIG_MAX  31
#define NSIG     (SIG_MAX + 1)

/* Bitmask helper: SIG_BIT(SIGINT) == (1 << 1). */
#define SIG_BIT(n)  (1u << ((n) - 1))

/* Special handler sentinels matching the POSIX SIG_DFL / SIG_IGN ABI:
 * the kernel checks pointer identity, never dereferences these values. */
typedef void (*sig_handler_t)(int signo);

#define SIG_DFL  ((sig_handler_t)0)
#define SIG_IGN  ((sig_handler_t)1)

/* Forward declarations to avoid pulling task.h into every signal user. */
struct task;
struct registers;

/* sig_task_init - reset a task's signal state to defaults.
 *
 * Called from task_create and tasking_init.  Clears pending/mask and
 * sets every handler slot to SIG_DFL. */
void sig_task_init(struct task *t);

/* sig_send - post a signal to a target task.
 *
 * Sets the pending bit; actual effect (default action / mask check /
 * future handler invocation) happens at the next delivery point on the
 * target task (currently: top of schedule() for both the outgoing and
 * incoming tasks).  Safe to call from IRQ context.
 *
 * No-op if t is NULL, if signo is out of range, or if t is DEAD. */
void sig_send(struct task *t, int signo);

/* sig_send_pid - convenience wrapper around sig_send that resolves a
 * pid via task_by_pid().  Returns 0 on success, -1 if no task with
 * that pid exists. */
int sig_send_pid(int pid, int signo);

/* sig_deliver - process any unmasked pending signals on t.
 *
 * If a default-terminate action fires, the task's state transitions
 * to TASK_DEAD; the scheduler / slot-reuse path then reaps it.
 * User-defined handlers are not yet invoked - a signal with a user
 * handler installed is left pending (to be picked up once trampoline
 * + sigreturn lands).  No-op if t is NULL or DEAD. */
void sig_deliver(struct task *t);

/* sig_set_handler - install a handler for signo on task t.
 *
 * SIG_DFL / SIG_IGN are accepted.  SIGKILL and SIGSTOP cannot have
 * their handler overridden (returns -1 in that case).  Returns 0 on
 * success, -1 on error. */
int sig_set_handler(struct task *t, int signo, sig_handler_t handler);

/* sig_get_handler - read the currently installed handler for signo
 * on task t.  Returns SIG_DFL on any error (out-of-range signo,
 * NULL task, or task not in the pool) -- callers that care can
 * range-check signo themselves first. */
sig_handler_t sig_get_handler(struct task *t, int signo);

/* rt_sigaction's struct, as the kernel sees it.  Only signals 1-31 exist here,
 * so mask[1] is ignored. */
typedef struct {
    uint32_t handler, flags, restorer;
    uint32_t mask[2];
} ksigaction_t;

#define SA_SIGINFO   0x00000004u
#define SA_RESTART   0x10000000u
#define SA_NODEFER   0x40000000u
#define SA_RESETHAND 0x80000000u

/* Install *act (if not NULL) and report the previous action in *old (if not
 * NULL).  Returns 0, or -1 for a signal that can't be caught. */
int sig_action(struct task *t, int signo, const ksigaction_t *act, ksigaction_t *old);

/* fork: the child takes over the parent's actions and mask. */
void sig_task_fork(struct task *child, struct task *parent);

/* True if the calling task has a signal waiting for one of its handlers.  A
 * blocking syscall then gives up with one of these: -ERESTARTSYS runs again
 * after the handler if it was installed with SA_RESTART, else becomes -EINTR. */
int sig_interrupted(void);
#define EINTR_RET      (-4)
#define ERESTARTSYS_RET (-512)

/* Resolve a syscall that returned ERESTARTSYS_RET; `nr` is its number. */
void sig_syscall_exit(struct registers *regs, uint32_t nr);

/* Raise SIGALRM after `ticks` PIT ticks (0 = cancel), then every `interval`
 * ticks if that is non-zero.  Returns the ticks that were left. */
uint32_t sig_set_alarm(struct task *t, uint32_t ticks, uint32_t interval);

/* sig_check_and_clear - test and clear a pending signal on the calling
 * task.  Returns 1 if the bit was set (and clears it), 0 otherwise.
 * Useful for tasks that want to react to a signal without exposing
 * themselves to the default-terminate action -- install SIG_IGN first,
 * then poll this. */
int sig_check_and_clear(int signo);

/* sig_default_terminates - true if the default action for signo is to
 * terminate the receiving task.  Used by sig_deliver and exposed for
 * ktest. */
int sig_default_terminates(int signo);

/* ---------------------------------------------------------------------------
 * Ring-3 signal trampoline (slice 8 phase 4)
 *
 * When a user-defined handler is installed for a pending unblocked
 * signal, signal_check_user (called at the end of isr_handler /
 * irq_handler, i.e. just before iret to ring 3) builds a sigframe on
 * the calling task's user stack, redirects regs->eip to the handler,
 * and lets iret run.  The handler returns into the trampoline embedded
 * at the bottom of the sigframe, which invokes SYS_SIGRETURN.
 * SYS_SIGRETURN reads the sigframe back from the user stack and
 * restores the interrupted state so the next iret resumes the original
 * ring-3 instruction.
 * --------------------------------------------------------------------------- */

#define SIGFRAME_MAGIC 0x53494746u   /* "SIGF" */

/* On-user-stack frame layout.  Kept compact and 4-byte aligned.  Do not
 * reorder ret_addr / signo: the handler is invoked via iret with esp
 * pointing at ret_addr and reads signo at [esp+4] (cdecl). */
typedef struct sigframe {
    uint32_t ret_addr;        /* points at trampoline[0] below          */
    uint32_t signo;           /* handler's arguments; the last two are  */
    uint32_t info;            /* meaningful with SA_SIGINFO             */
    uint32_t uctx;
    uint32_t saved_eip;
    uint32_t saved_cs;
    uint32_t saved_eflags;
    uint32_t saved_useresp;
    uint32_t saved_ss;
    uint32_t saved_eax;
    uint32_t saved_ebx;
    uint32_t saved_ecx;
    uint32_t saved_edx;
    uint32_t saved_esi;
    uint32_t saved_edi;
    uint32_t saved_ebp;
    uint32_t saved_ds;
    uint32_t magic;           /* SIGFRAME_MAGIC                         */
    uint32_t saved_mask;
    uint8_t  trampoline[8];   /* movl $SYS_SIGRETURN,%eax; int $0x80    */
    uint32_t siginfo[32];     /* siginfo_t: signo, errno, code, ...     */
    uint32_t ucontext[59];    /* ucontext_t up to uc_sigmask, read-only */
    uint8_t  fpu[512];        /* fxsave image                           */
} sigframe_t;

/* True if a sigframe at `base` lies wholly inside the user stack. */
int sig_frame_in_stack(uint32_t base);

/* SYS_SIGRETURN: load the interrupted state from a sigframe.  The frame is
 * user-writable, so privileged EFLAGS bits and the segment selectors are
 * forced to safe values rather than copied. */
void sig_restore_frame(struct registers *regs, const sigframe_t *sf);

/* The whole of sigreturn: registers, signal mask and FPU state. */
void sig_return(struct registers *regs, const sigframe_t *sf);

/* Called from isr.c at the end of every interrupt dispatch.  No-op
 * unless the interrupted frame is ring 3, the calling task has an
 * unmasked pending signal, and that signal has a non-default
 * non-ignore handler installed. */
void signal_check_user(struct registers *regs);

#endif /* _KERNEL_SIGNAL_H */
