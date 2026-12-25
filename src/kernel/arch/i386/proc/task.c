/*
 * task.c -- Cooperative kernel multitasking.
 *
 * Implements a simple round-robin scheduler over a fixed pool of kernel tasks.
 * Tasks voluntarily yield the CPU via task_yield(); no preemptive switching
 * occurs inside interrupt handlers, so the IRQ frame and task frame never mix.
 *
 * The spinner in tty.c continues to be driven directly by the PIT IRQ callback
 * (timer.c) and therefore updates on every tick regardless of which task is
 * currently executing.
 */

#include <kernel/task.h>
#include <kernel/timer.h>
#include <kernel/vtty.h>
#include <kernel/keyboard.h>
#include <kernel/fd.h>
#include <kernel/signal.h>
#include <kernel/heap.h>
#include <kernel/vmm.h>
#include <kernel/surface.h>
#include <kernel/fpu.h>
#include <kernel/paging.h>
#include <kernel/descr_tbl.h>
#include <kernel/system.h>
#include <kernel/tty.h>
#include <kernel/asm.h>
#include <kernel/serial.h>
#include <kernel/vfs.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * Internal state
 * ------------------------------------------------------------------------- */

static task_t  task_pool[MAX_TASKS];
static int     task_pool_count = 0;
static task_t *current_task    = NULL;
static int     tasking_active  = 0;
static int     next_pid        = 2;   /* idle task gets PID 1; created tasks start at 2 */

/* schedule() re-entrancy guard.  Single-CPU only; an MP port would need
 * this per-CPU and protected by a different primitive.  Set to 1 across
 * schedule()'s critical section; checked at entry to bail on nested
 * calls (either an IRQ that managed to land during the pre-cli window
 * or some future kernel code that calls task_yield() from inside one of
 * the helpers schedule() invokes).
 *
 * Without this, the scheduler relied entirely on cli/sti discipline:
 * the timer IRQ runs with IF=0 from isr_common_stub, so re-entry via
 * IRQ was already prevented in practice -- but the guarantee was
 * implicit and one stray sti would have re-opened the hole.  The flag
 * makes the invariant explicit so future code can't accidentally undo
 * it. */
static volatile int in_schedule = 0;

/* Preemptive-syscall control (see task.h).  g_preempt_enabled = 1 makes the
 * int-0x80 dispatcher run with interrupts on; s_preempt_count lets a short
 * section suppress the timer yield without masking interrupts. */
volatile int g_preempt_enabled = 1;
static volatile int s_preempt_count = 0;

void preempt_disable(void) { __atomic_add_fetch(&s_preempt_count, 1, __ATOMIC_SEQ_CST); }
void preempt_enable(void)
{
    if (__atomic_load_n(&s_preempt_count, __ATOMIC_SEQ_CST) > 0)
        __atomic_sub_fetch(&s_preempt_count, 1, __ATOMIC_SEQ_CST);
}
void task_lock_taken(void)    { if (current_task) current_task->locks_held++; }
void task_lock_released(void) { if (current_task) current_task->locks_held--; }

/* The timer may yield only when no section has asked to stay atomic and the
 * scheduler isn't already mid-switch.  Independent of g_preempt_enabled: in the
 * legacy mode the timer still preempts ring-3 between syscalls as before. */
int sched_can_preempt(void)
{
    return __atomic_load_n(&s_preempt_count, __ATOMIC_SEQ_CST) == 0 && !in_schedule;
}

/* Save EFLAGS and disable interrupts; return the prior EFLAGS so the
 * caller can restore exactly the IF state it had on entry. */
static inline uint32_t irq_save_disable(void)
{
    uint32_t f;
    asm volatile("pushfl; popl %0; cli" : "=r"(f) :: "memory");
    return f;
}

static inline void irq_restore(uint32_t f)
{
    asm volatile("pushl %0; popfl" :: "r"(f) : "memory", "cc");
}

/* -------------------------------------------------------------------------
 * init_task_stack
 *
 * Pre-populates the stack of a brand-new task so that the first call to
 * task_switch() into this task behaves as if task_switch() was called from
 * within the entry function.
 *
 * task_switch() saves: pushf, push ebp, push ebx, push esi, push edi.
 * It then does: pop edi, pop esi, pop ebx, pop ebp, popf, ret.
 *
 * The "ret" pops the top-of-stack as the return address, so we place the
 * entry function pointer there.  Below that we place task_exit() so that if
 * entry() ever returns the task is cleanly terminated.
 *
 * Stack layout (high → low, ESP points to the lowest element):
 *
 *   task_exit   <- if entry() returns (below entry on the stack)
 *   entry       <- popped by "ret" in task_switch
 *   eflags=0x202<- popf  (IF=1, bit 1 always 1)
 *   ebp=0
 *   ebx=0
 *   esi=0
 *   edi=0       <- initial ESP
 * ------------------------------------------------------------------------- */
static void init_task_stack(task_t *t, void (*entry)(void))
{
    uint32_t *sp = (uint32_t *)(t->stack + TASK_STACK_SIZE);

    *--sp = (uint32_t)(uintptr_t)task_exit;   /* fallback if entry() returns */
    *--sp = (uint32_t)(uintptr_t)entry;       /* return address for ret      */
    *--sp = 0x00000202u;                      /* EFLAGS: IF=1, reserved=1    */
    *--sp = 0;                                /* ebp                         */
    *--sp = 0;                                /* ebx                         */
    *--sp = 0;                                /* esi                         */
    *--sp = 0;                                /* edi                         */

    t->esp = (uint32_t)(uintptr_t)sp;
}

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

void tasking_init(void)
{
    task_t *idle = &task_pool[0];

    /* task_pool[0] represents the current execution context (idle/kernel). */
    memset(idle, 0, sizeof(*idle));
    idle->esp      = 0;                  /* filled in by task_switch on first yield */
    idle->stack    = NULL;               /* uses the original boot stack             */
    idle->page_dir = paging_kernel_pd(); /* shares the kernel address space          */
    idle->state    = TASK_RUNNING;
    idle->name     = "idle";
    idle->next     = idle;               /* circular list of one for now             */
    idle->pid      = 1;
    idle->user_brk = 0;
    idle->user_brk_base = 0;
    fpu_init_state(idle->fpu_state);
    idle->tls_gs = 0x23u; idle->tls_active = 0;
    /* Seed idle->cwd from the boot-time scratch cwd that vfs_init() /
     * vfs_auto_mount() populated (typically "/" after rootfs election).  This
     * is the one-shot handoff: from this point onward vfs_getcwd() routes
     * to task_current()->cwd, and the boot scratch buffer is unused. */
    {
        const char *boot_cwd = vfs_getcwd();
        size_t n = strlen(boot_cwd);
        if (n >= VFS_PATH_MAX) n = VFS_PATH_MAX - 1;
        memcpy(idle->cwd, boot_cwd, n);
        idle->cwd[n] = '\0';
    }
    idle->tty      = TASK_TTY_NONE;
    /* The idle task is unkillable: a SIGKILL/SIGTERM landing on it
     * would mark it DEAD and the kernel has no fallback runnable when
     * idle is gone (the scheduler bails out and the system hangs). */
    idle->unkillable = 1;
    /* sig_task_init zeroes sig_pending/sig_mask and resets the per-task
     * handler table held in signal.c to SIG_DFL across all signals. */
    sig_task_init(idle);
    /* Idle gets the default stdin/stdout/stderr table too: test_mode
     * boots run ktest_run_all from this context, and any code path that
     * dispatches int 0x80 from the idle context (ktests, in-kernel
     * diagnostics) expects fds 0/1/2 to resolve. The cost is one
     * fd_table_t (~520 B) for the lifetime of the kernel. */
    idle->fd_table    = fd_table_create_default();
    idle->exec_params = NULL;

    task_pool_count = 1;
    current_task    = idle;
    tasking_active  = 1;
}

task_t *task_create(const char *name, void (*entry)(void))
{
    task_t *t = NULL;

    /* Allocate the fd table up front so an OOM here can't leave a slot
     * unlinked from the circular task list (the reclaim path mutates the
     * list before populating, and a half-initialised DEAD slot off-list
     * would loop-forever the next reclaim's "while prev->next != t"). */
    fd_table_t *new_fds = fd_table_create_default();
    if (!new_fds)
        return NULL;

    /* Serialize the task-pool mutation (slot claim, DEAD-slot reclaim, run-list
     * relink, task_pool_count/next_pid bumps) against the timer IRQ -> schedule()
     * which walks ->next, and against a concurrent task_create/task_fork.  A
     * no-op while syscalls still run with IF=0; load-bearing once preemptive sti
     * is flipped on.  The up-front fd-table alloc above is outside the lock so a
     * slow kmalloc doesn't extend the critical section. */
    uint32_t _tf = irq_save_disable();

    /* Try to reclaim a DEAD slot before allocating a new one. */
    for (int i = 1; i < task_pool_count; i++) {
        if (task_pool[i].state == TASK_DEAD) {
            t = &task_pool[i];

            /* Unlink from the circular list so we can re-insert after current. */
            task_t *prev = current_task;
            while (prev->next != t)
                prev = prev->next;
            prev->next = t->next;

            /* Defensively free a user PD that the scheduler reaper missed. */
            if (t->page_dir && t->page_dir != paging_kernel_pd())
                vmm_free_pd(t->page_dir);

            /* Reap the dead task's fd table (mirrors the PD reaper - we
             * deliberately don't free it from task_exit to avoid running
             * kfree from a context that's about to switch stacks). */
            if (t->fd_table) {
                fd_table_destroy(t->fd_table);
                t->fd_table = NULL;
            }

            /* Reap an exec_params buffer that the child task never
             * consumed (e.g. it was killed before exec_task_entry ran). */
            if (t->exec_params) {
                kfree(t->exec_params);
                t->exec_params = NULL;
            }

            /* Reap the per-shell-task scripting variable table.  Same
             * deferred-free pattern as fd_table: don't touch from
             * task_exit (which may run in arbitrary scheduler context).
             * sh_vars_free_for nulls t->script_vars after freeing. */
            if (t->script_vars) {
                extern void sh_vars_free_for(void *task);
                sh_vars_free_for(t);
                t->script_vars = NULL;
            }

            /* Reuse the existing kernel stack. */
            memset(t->stack, 0, TASK_STACK_SIZE);
            break;
        }
    }

    if (!t) {
        if (task_pool_count >= MAX_TASKS) {
            irq_restore(_tf);
            fd_table_destroy(new_fds);
            return NULL;
        }

        uint8_t *stack = (uint8_t *)kmalloc(TASK_STACK_SIZE);
        if (!stack) {
            irq_restore(_tf);
            fd_table_destroy(new_fds);
            return NULL;
        }

        t = &task_pool[task_pool_count++];
        /* Zero a freshly-claimed slot before populating, so unset fields
         * (cwd[], sig_*, fd_table) start in a known state. */
        memset(t, 0, sizeof(*t));
        t->stack = stack;
    }

    t->page_dir    = paging_kernel_pd();
    t->state       = TASK_READY;
    t->name        = name;
    t->user_brk    = 0;
    t->user_brk_base = 0;
    t->mmap_next   = 0;
    fpu_init_state(t->fpu_state);
    t->tls_gs = 0x23u; t->tls_active = 0;   /* default %gs = user data; no TLS yet */
    t->pid         = next_pid++;
    t->parent_pid  = current_task ? current_task->pid : 0;
    t->exit_status = 0;
    t->exit_signo  = 0;
    t->pgid        = t->sid = t->pid;
    t->umask       = 022;
    memset(&t->cred, 0, sizeof(t->cred));      /* root */
    ipc_task_init(t);   /* reset IPC state (covers reused slots too) */
    t->kticks      = 0;
    t->locks_held  = 0;
    t->unkillable  = 0;     /* default: ordinary task, no protection   */
    t->fb_touched  = 0;     /* clean slate even when reclaiming a DEAD slot
                             * whose prior occupant ran a fullscreen ELF;
                             * otherwise shell_exec_elf would clear-screen
                             * for every subsequent line-mode child. */
    t->fd_table    = new_fds;
    t->exec_params = NULL;
    t->script_vars = NULL;

    /* Reset signal state.  Must run after the slot is on the task pool
     * (either freshly allocated above or reclaimed from a DEAD slot) so
     * sig_task_init's slot_of() lookup in signal.c finds it. */
    sig_task_init(t);

    /* Inherit CWD and TTY binding from the creating task, mirroring POSIX
     * fork-then-exec semantics. */
    if (current_task) {
        size_t n = strlen(current_task->cwd);
        if (n >= VFS_PATH_MAX) n = VFS_PATH_MAX - 1;
        memcpy(t->cwd, current_task->cwd, n);
        t->cwd[n] = '\0';
        t->tty    = current_task->tty;
    } else {
        t->cwd[0] = '/';
        t->cwd[1] = '\0';
        t->tty    = TASK_TTY_NONE;
    }

    init_task_stack(t, entry);

    t->next            = current_task->next;
    current_task->next = t;

    irq_restore(_tf);
    return t;
}

/* -------------------------------------------------------------------------
 * task_fork – implementation of SYS_FORK (slice 12d).
 *
 * Steps:
 *   1. Reserve a task pool slot (reclaim DEAD if possible, else extend).
 *   2. Allocate kernel stack + default fd table up front so OOM unwinds
 *      can't leave a half-populated slot in the run list.
 *   3. Clone the parent's address space via vmm_clone_pd_cow.
 *   4. Replace the default fd table with a clone of the parent's.
 *   5. Inherit cwd, tty, user_brk; reset signal handler table.
 *   6. Lay down the child's kernel stack so its first task_switch ret
 *      enters fork_child_iret with a copy of parent_regs (EAX = 0) as
 *      the iret frame.
 *   7. Link into the circular run list right after current_task.
 * ------------------------------------------------------------------------- */
extern void fork_child_iret(void);   /* in task_asm.S */

task_t *task_fork(registers_t *parent_regs)
{
    /* Up-front allocations.  Done before touching the pool so any OOM
     * here is a clean -EAGAIN-style failure, with no slot to roll back. */
    fd_table_t *child_fds = fd_table_clone(current_task->fd_table);
    if (!child_fds)
        return NULL;

    uint32_t *child_pd = vmm_clone_pd_cow(current_task->page_dir);
    if (!child_pd) {
        fd_table_destroy(child_fds);
        return NULL;
    }

    /* Reserve a slot (same logic as task_create, modulo the explicit
     * stack/PD init below).  IRQ-guarded for the same reason -- see the lock
     * comment in task_create; the up-front fd/PD clones above stay outside it. */
    uint32_t _tf = irq_save_disable();
    task_t *t = NULL;
    for (int i = 1; i < task_pool_count; i++) {
        if (task_pool[i].state == TASK_DEAD) {
            t = &task_pool[i];

            task_t *prev = current_task;
            while (prev->next != t)
                prev = prev->next;
            prev->next = t->next;

            if (t->page_dir && t->page_dir != paging_kernel_pd())
                vmm_free_pd(t->page_dir);
            if (t->fd_table) {
                fd_table_destroy(t->fd_table);
                t->fd_table = NULL;
            }
            if (t->exec_params) {
                kfree(t->exec_params);
                t->exec_params = NULL;
            }
            if (t->script_vars) {
                extern void sh_vars_free_for(void *task);
                sh_vars_free_for(t);
                t->script_vars = NULL;
            }
            memset(t->stack, 0, TASK_STACK_SIZE);
            break;
        }
    }
    if (!t) {
        if (task_pool_count >= MAX_TASKS) {
            irq_restore(_tf);
            vmm_free_pd(child_pd);
            fd_table_destroy(child_fds);
            return NULL;
        }
        uint8_t *stack = (uint8_t *)kmalloc(TASK_STACK_SIZE);
        if (!stack) {
            irq_restore(_tf);
            vmm_free_pd(child_pd);
            fd_table_destroy(child_fds);
            return NULL;
        }
        t = &task_pool[task_pool_count++];
        memset(t, 0, sizeof(*t));
        t->stack = stack;
    }

    t->page_dir    = child_pd;
    t->state       = TASK_READY;
    t->name        = current_task->name;     /* same image */
    t->user_brk    = current_task->user_brk;
    t->user_brk_base = current_task->user_brk_base;
    t->mmap_next   = current_task->mmap_next;
    fpu_save(t->fpu_state);         /* the FPU still holds the caller's state */
    t->tls_gs     = current_task->tls_gs;
    t->tls_base   = current_task->tls_base;
    t->tls_limit  = current_task->tls_limit;
    t->tls_pages  = current_task->tls_pages;
    t->tls_active = current_task->tls_active;
    memcpy(&t->cred, &current_task->cred, sizeof(t->cred));
    t->pgid       = current_task->pgid;
    t->sid        = current_task->sid;
    t->umask      = current_task->umask;
    t->pid         = next_pid++;
    t->parent_pid  = current_task->pid;       /* fork: parent is the caller */
    t->exit_status = 0;
    t->exit_signo  = 0;
    t->kticks      = 0;
    t->locks_held  = 0;
    t->unkillable  = 0;
    /* A freshly forked child has drawn nothing yet, so it must NOT inherit the
     * parent's fb_touched: when a parent reaps a child, SYS_WAIT4 repaints the
     * text VT over the framebuffer if the child's fb_touched is set ("fullscreen
     * app exited, clear its frame").  The makx display server fb_presents every
     * frame (its fb_touched is always 1), so an inherited flag made every client
     * it reaped -- doom, terminal, etc. -- flash the blue text VT through on
     * close.  A child that actually draws sets its own flag. */
    t->fb_touched  = 0;
    t->fd_table    = child_fds;
    t->exec_params = NULL;
    t->script_vars = NULL;  /* child gets fresh scripting state; non-POSIX
                             * but the only consumer is in-kernel shell */

    sig_task_init(t);
    sig_task_fork(t, current_task);

    /* Inherit cwd + tty from parent.
     * VTTY_ROOT_SLOT children (ls, cat, command substitutions) must
     * inherit the slot so their SYS_WRITE output flows through vtty_bufs[4]
     * and keeps the VT-buffer cursor in sync with the framebuffer cursor.
     * SYS_PUTCH_AT guards status-bar rows from corrupting vt->fg/bg, so
     * fullscreen apps that call it (makmux, vix, ...) are also safe. */
    {
        size_t n = strlen(current_task->cwd);
        if (n >= VFS_PATH_MAX) n = VFS_PATH_MAX - 1;
        memcpy(t->cwd, current_task->cwd, n);
        t->cwd[n] = '\0';
        t->tty    = current_task->tty;
    }

    /* Lay down the child's kernel stack:
     *
     *   [high]
     *   registers_t       <- copy of parent's, EAX patched to 0
     *   fork_child_iret   <- task_switch ret target
     *   eflags = 0x002    <- popf (IF=0 in kernel mode; user EFLAGS
     *                       restored from the iret frame)
     *   ebp = 0
     *   ebx = 0
     *   esi = 0
     *   edi = 0           <- t->esp (top of saved task_switch frame)
     *   [low]
     */
    uint8_t *kstack_top = t->stack + TASK_STACK_SIZE;
    registers_t *child_regs = (registers_t *)(kstack_top - sizeof(registers_t));
    memcpy(child_regs, parent_regs, sizeof(registers_t));
    child_regs->eax     = 0;             /* fork() returns 0 in the child */
    child_regs->eflags |= 0x200u;        /* ensure IF=1 in user mode */

    uint32_t *sp = (uint32_t *)child_regs;
    *--sp = (uint32_t)(uintptr_t)fork_child_iret;
    *--sp = 0x00000002u;                 /* EFLAGS for popf: reserved bit only */
    *--sp = 0;                           /* ebp */
    *--sp = 0;                           /* ebx */
    *--sp = 0;                           /* esi */
    *--sp = 0;                           /* edi */
    t->esp = (uint32_t)(uintptr_t)sp;

    /* Link into the run list right after the parent. */
    t->next            = current_task->next;
    current_task->next = t;

    irq_restore(_tf);
    return t;
}

task_t *task_by_pid(int pid)
{
    for (int i = 0; i < task_pool_count; i++) {
        task_t *t = &task_pool[i];
        if (t->pid == pid && t->state != TASK_DEAD)
            return t;
    }
    return NULL;
}

task_t *task_current(void)
{
    return current_task;
}

/*
 * task_is_admin – the one privilege check for admin syscalls.
 *
 * No user model yet; every task runs as root.  When uid/cap support
 * lands this becomes the single point where the actual check goes
 * (e.g. `return t->uid == 0 || (t->caps & CAP_SYS_ADMIN);`).
 */
int task_is_admin(task_t *t)
{
    if (!t) t = current_task;
    (void)t;
    return 1;
}

task_t *task_get(int i)
{
    if (i < 0 || i >= task_pool_count)
        return NULL;
    return &task_pool[i];
}

int task_count(void)
{
    return task_pool_count;
}

/* -------------------------------------------------------------------------
 * schedule – internal round-robin scheduler.
 *
 * Walks the circular task list looking for the next READY task.  If no other
 * runnable task exists, returns without switching (the current task keeps
 * running).
 * ------------------------------------------------------------------------- */
static void schedule(void)
{
    if (!tasking_active || task_pool_count < 2)
        return;

    uint32_t saved_eflags = irq_save_disable();

    /* Re-entrancy guard.  If we got here while another schedule() is
     * already in flight on this CPU (timer IRQ that beat the cli, or a
     * helper that recursed), bail without doing anything -- the outer
     * schedule() will finish its work.  The caller's IF state is
     * restored so we don't silently leave IRQs masked on the way out. */
    if (in_schedule) {
        irq_restore(saved_eflags);
        return;
    }
    in_schedule = 1;

    /* Signal delivery point #1: outgoing task.  A default-terminate
     * disposition transitions current_task to TASK_DEAD here, after
     * which the runnable-task search below naturally walks past it. */
    if (current_task->state == TASK_RUNNING)
        sig_deliver(current_task);

    task_t *next = current_task->next;

    /* Walk up to task_pool_count steps looking for a runnable task.
     * sig_deliver on each candidate so a pending terminate-signal that
     * arrived while the task was READY (e.g. via sig_send from another
     * task or an IRQ) is honoured before we resume it. */
    for (int i = 0; i < task_pool_count; i++) {
        if (next->state == TASK_READY) {
            sig_deliver(next);
            if (next->state == TASK_READY)
                break;
        }
        next = next->next;
    }

    if (next == current_task || next->state != TASK_READY) {
        in_schedule = 0;
        irq_restore(saved_eflags);
        return;   /* nothing else to run */
    }

    task_t *prev = current_task;
    if (prev->state == TASK_RUNNING)
        prev->state = TASK_READY;

    current_task        = next;
    current_task->state = TASK_RUNNING;
    /* Stamp the switch-in tick so the timer IRQ measures this task's slice
     * from here (see timer_callback's effective-quantum preemption). */
    current_task->last_sched_tick = timer_get_ticks();

    /* Update the TSS so Ring-3 → Ring-0 transitions land on this task's
       kernel stack.  Skip the idle task which uses the original boot stack. */
    if (current_task->stack)
        tss_set_kernel_stack((uint32_t)(current_task->stack + TASK_STACK_SIZE));

    /* Switch address space only when it actually changes, to avoid an
       unnecessary TLB flush between kernel tasks sharing the kernel PD. */
    if (current_task->page_dir != prev->page_dir)
        vmm_switch(current_task->page_dir);

    /* Detach the outgoing task's user PD if it exited.  We deliberately do
     * NOT free the PD here; freeing it inline in schedule() was the source
     * of two distinct regressions:
     *   1. Pre-#128: a UAF caused by a timer IRQ landing inside vmm_free_pd
     *      and re-entering schedule() with state==DEAD.
     *   2. Post-#128 (with cli around the free): test runs would either
     *      enter a TF=1 single-step storm after the reap or hang silently
     *      with no panic and no further serial output.
     * Both regressions occur after a ring-3 child task exits.  The PD is
     * instead freed by task_create's slot-reuse path (below), which runs
     * in stable kernel context with no impending CR3/stack swap.  Up to
     * MAX_TASKS - live_count dead PDs may be held briefly; with MAX_TASKS=8
     * and ~5 boot tasks that is at most ~12 KiB and is bounded. */
    if (prev->state == TASK_DEAD &&
        prev->page_dir &&
        prev->page_dir != paging_kernel_pd() &&
        prev->page_dir != current_task->page_dir) {
        Serial_WriteString("[reaper] deferring PD free for dead pid=");
        Serial_WriteDec((uint32_t)prev->pid);
        Serial_WriteString(" (reclaimed on slot reuse)\n");
        /* Leave prev->page_dir pointing at the dead PD so task_create's
         * defensive free-on-reuse picks it up.  CR3 is already on
         * current_task->page_dir from the vmm_switch above, so the
         * dead PD is not the active address space. */
    }

    /* Release the re-entrancy guard BEFORE swapping stacks.  Fresh
     * tasks start from the frame init_task_stack baked into their
     * kernel stack and never run this schedule() epilogue -- their
     * first execution jumps straight to the entry function via
     * task_switch's ret.  If we cleared the flag only after
     * task_switch, the first time we scheduled into a new task the
     * flag would stay 1 forever and every subsequent schedule() would
     * bail at the re-entry check, deadlocking the kernel after the
     * first context switch.  Re-entered tasks (the not-fresh path)
     * resume after task_switch and just restore IF -- the flag is
     * already clear so there's nothing more to do. */
    in_schedule = 0;
    /* Save the outgoing task's x87/SSE state, restore the incoming task's.
     * Fresh tasks have a clean fpu_init_state'd area, so their first restore
     * here is valid. */
    fpu_save(prev->fpu_state);
    fpu_restore(current_task->fpu_state);
    /* Point the shared GDT TLS slot and %gs at the incoming task's thread block.
     * Before the switch, because a forked child never runs what follows it; the
     * kernel itself does not use %gs. */
    if (current_task->tls_active)
        gdt_set_tls(current_task->tls_base, current_task->tls_limit,
                    current_task->tls_pages, 1);
    {
        uint16_t _sel = (uint16_t)current_task->tls_gs;
        __asm__ volatile("movw %0, %%gs" :: "r"(_sel));
    }
    task_switch(&prev->esp, current_task->esp);

    /* Re-entered task: restore the IF state we had on entry to this
     * invocation of schedule().  task_switch's popfl already restored
     * THIS task's EFLAGS to what was saved when we called task_switch
     * (IF=0 from our irq_save_disable), so we still need this. */
    irq_restore(saved_eflags);
}

void task_yield(void)
{
    if (!tasking_active)
        return;
    schedule();
}

void task_terminate(task_t *t, int status)
{
    /* Universal exit path (task_exit + signal kills).  Release the dying task's
     * keyboard binding; if it was the focused task this also forces cooked mode
     * + clears modifiers (a game in scancode mode / kbtester in raw mode would
     * otherwise leave the keyboard stuck -- e.g. Alt's scancode 0x38 read as
     * '8' after doom).  Was previously only done by the in-kernel shell, so
     * userland-sh.elf-launched apps never reset it. */
    keyboard_release_task(t);
    if (!t)
        return;

    /* If the root GUI task is exiting, hand input + display back to the root
     * text session so mak.sh0's keyboard works again (covers Exit GUI, crash,
     * and kill paths uniformly). */
    vtty_task_exited(t);

    /* Detach from the IPC graph before the slot can be reused: wake any
     * senders blocked on us and unlink us from a receiver's queue. */
    ipc_task_cleanup(t);

    /* Drop any shared-surface mappings (and creator refs) this task holds, so
     * their table slots free up now.  Must run while t->page_dir is intact. */
    surface_release_task(t);

    t->exit_status = status;
    fd_table_hangup(t->fd_table);   /* no-op after task_exit's full close */

    /* Decide whether to leave a zombie behind for wait4.  Only makes
     * sense when the parent is a live ring-3 task that could plausibly
     * issue SYS_WAIT4.  Kernel-internal tasks (shell/idle, page_dir ==
     * kernel_pd) don't wait4, so their children go straight to DEAD and
     * free their pool slot immediately on next task_create. */
    int leave_zombie = 0;
    if (t->parent_pid > 0) {
        task_t *p = task_by_pid(t->parent_pid);
        if (p && p->page_dir && p->page_dir != paging_kernel_pd()) {
            /* A parent that ignores SIGCHLD doesn't want zombies either. */
            leave_zombie = sig_get_handler(p, SIGCHLD) != SIG_IGN;
            sig_send(p, SIGCHLD);
        }
    }
    t->state = leave_zombie ? TASK_ZOMBIE : TASK_DEAD;
}

void __attribute__((noreturn)) task_exit(void)
{
    /* Close files here, in the task's own context, where a write-back may
     * sleep.  A reader waiting for EOF on our pipe must not depend on when
     * this pool slot gets reused. */
    if (current_task && current_task->fd_table) {
        fd_table_t *fds = current_task->fd_table;
        current_task->fd_table = NULL;
        fd_table_destroy(fds);
    }

    disable_interrupts();
    if (current_task) {
        /* Auto-reap any of our own zombie children -- they have no
         * surviving wait4-er to clean them up. */
        for (int i = 1; i < task_pool_count; i++) {
            task_t *c = &task_pool[i];
            if (c->state == TASK_ZOMBIE && c->parent_pid == current_task->pid)
                c->state = TASK_DEAD;
        }

        /* exit_status was set by SYS_EXIT (or kill_userspace_fault) before
         * we got here; preserve it through the zombie/dead decision. */
        task_terminate(current_task, current_task->exit_status);
    }
    enable_interrupts();

    /* Keep rescheduling until another runnable task takes over. */
    for (;;)
        schedule();
}
