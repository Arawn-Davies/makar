/*
 * keyboard.c -- PS/2 keyboard driver (layered, SMP-ready).
 *
 *   IRQ1 byte  -->  [decoder]      scancode set 1 + e0/e1 prefixes,
 *                                  strict make/break separation.
 *               -->  [translator]  keycode + modifier state -> cooked byte
 *                                  (ASCII printable, ASCII control, or one
 *                                   of the KEY_* sentinel bytes 0x80..0x88).
 *               -->  [router]      per-task SPSC ring (with proper memory
 *                                  ordering) or the global fallback ring.
 *
 * Public API (kernel/keyboard.h) is unchanged -- this is a drop-in replacement
 * for the previous monolithic handler.
 *
 * ===========================================================================
 * 1. WHY THIS REWRITE EXISTS
 * ===========================================================================
 *
 * The prior driver had three classes of latent bug, each of which has been
 * directly observed in production (see PR #123 thread):
 *
 *   1. "Sticky e0" -- the extended_key flag was a single bit set on every
 *      0xE0 byte and cleared only by the next non-prefix byte. If a byte was
 *      ever dropped (typematic burst, lost EOI under load, an emulator
 *      hiccup) the bit persisted and silently corrupted the *next* normal
 *      scancode -- e.g. a plain 'a' arriving in DEC_AFTER_E0 would surface
 *      as KEY_ARROW_<something>. The new decoder is a four-state machine,
 *      and an unexpected prefix byte cleanly restarts the relevant prefix
 *      instead of poisoning what follows.
 *
 *   2. SPSC ring race -- the IRQ producer wrote `slot->buf[head]` and then
 *      incremented `head` with no barrier between the two stores. On -O2
 *      the compiler is free to reorder, and a consumer that observed the
 *      new head before the new byte landed would read stale ring memory.
 *      That is the most likely cause of the "sporadic single-character noise
 *      not correlated to keystrokes" symptom flagged in CLAUDE.md slice #5.
 *      Producer and consumer now bracket every data/head pair with
 *      smp_wmb()/smp_rmb() so neither the compiler nor a future SMP runtime
 *      can shuffle the ordering.
 *
 *   3. Slot-table tearing -- the old kb_find_or_register() mutated the slot
 *      array and kb_nslots from task context with no synchronisation. An
 *      IRQ1 firing mid-mutation would walk a partial table and either
 *      dereference garbage or route to the wrong task. The new design is
 *      lock-free and uses a fixed-slot scheme (slots are never compacted;
 *      owner==NULL means free). All updates go through atomic builtins so
 *      the IRQ side always observes a consistent snapshot, and cross-CPU
 *      registration races are resolved by a single CAS.
 *
 * ===========================================================================
 * 2. UNSIGNED CHAR END-TO-END
 * ===========================================================================
 *
 * Internal types are uint8_t / unsigned char throughout the pipeline. The
 * sentinel keycodes (KEY_ARROW_UP and friends in keyboard.h) live in
 * 0x80..0x88. When stored as a signed `char` and widened to `int` they
 * sign-extend to 0xFFFFFF80.., which is fatal to any comparison that goes
 * via `int` -- e.g. `c >= 0x80` evaluates to false for a signed char with
 * value (char)0x80 because it becomes -128 < 128. As long as both operands
 * stay `char`, equality survives the widening; that's why the public API
 * still returns `char`. But the entire *producer* pipeline is unsigned, and
 * the conversion happens at exactly one place: the keyboard_{getchar,poll}
 * return path.
 *
 * ===========================================================================
 * 3. MEMORY ORDERING / SMP READINESS
 * ===========================================================================
 *
 * Makar is currently UP, but the design is SMP-correct so we do not have to
 * revisit this driver when SMP lands. The relevant facts:
 *
 *   - x86 (and x86_64) is TSO. Plain aligned scalar loads and stores up to
 *     pointer width are atomic, and the only reordering hardware will do is
 *     StoreLoad (a load may be observed before an earlier store to a
 *     different address). Inside the SPSC ring's data/head pair, both
 *     ordering directions we care about are StoreStore (producer) and
 *     LoadLoad (consumer), neither of which x86 reorders. So smp_wmb() and
 *     smp_rmb() collapse to compiler-only barriers on this architecture --
 *     same as Linux's barrier.h on i386.
 *
 *   - Cross-CPU full barriers (smp_mb()) require LOCK or MFENCE. We do not
 *     need one anywhere in the data path. The atomic builtins used for
 *     pointer publication are already SEQ_CST on x86 by the way GCC emits
 *     them on aligned stores.
 *
 *   - The IRQ handler can in principle run concurrently on two CPUs in the
 *     future (per-CPU local APIC vectors, or one CPU servicing keyboard
 *     while another sends to a task). The kb_io_lock spinlock serialises
 *     the controller drain so two CPUs can't tear the PS/2 byte stream.
 *     It is irq-safe (cli before acquire, restore on release) and on UP
 *     reduces to a no-op contention path.
 *
 * ===========================================================================
 * 4. CONTROLLER HYGIENE
 * ===========================================================================
 *
 * On every IRQ we read the status register first, drain up to a bounded
 * number of bytes from the data port, and skip mouse bytes (AUXB=1). We
 * filter the controller's own response codes (0x00 buffer-error, 0xAA BAT-
 * pass, 0xFA ack, 0xFE resend, 0xFF buffer-overflow) defensively. The
 * decoder never blocks; if the controller wedges, we ack what we have and
 * return.
 */

#include <kernel/keyboard.h>
#include <kernel/mouse.h>
#include <kernel/i8042.h>
#include <kernel/auth.h>
#include <kernel/vtty.h>
#include <kernel/isr.h>
#include <kernel/asm.h>
#include <kernel/atomic.h>
#include <kernel/task.h>
#include <kernel/signal.h>
#include <kernel/pty.h>
#include <kernel/timer.h>
#include <kernel/vesa_tty.h>
#include <kernel/serial.h>
#include <kernel/sound.h>
#include <kernel/ktest.h>
#include <kernel/debug.h>   /* KPANIC -- debug panic chord */

/* ===========================================================================
 * Memory-ordering primitives
 *
 * Modeled after Linux's <asm/barrier.h>. On x86 / x86_64 TSO collapses both
 * smp_wmb and smp_rmb to compiler-only barriers; smp_mb requires MFENCE.
 * Keep these here (not in a global header) until we have a real arch barrier
 * shim -- they need to be visible to the compiler in this translation unit
 * to do anything useful.
 * ======================================================================== */

#define barrier()       asm volatile("" ::: "memory")
#define smp_wmb()       barrier()           /* StoreStore: free on x86 TSO */
#define smp_rmb()       barrier()           /* LoadLoad : free on x86 TSO */
#define smp_mb()        asm volatile("mfence" ::: "memory")

/* WRITE_ONCE / READ_ONCE: tell the compiler to emit a single, non-tearing
 * load or store and not to fold the access into surrounding code. Modeled
 * on Linux's <linux/compiler.h>. We use these for any field that is read
 * by one context and written by another. */
#define READ_ONCE(x)        (*(const volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v)    (*(volatile __typeof__(x) *)&(x) = (v))

/* ===========================================================================
 * Spinlock (IRQ-safe). Single-CPU correctness is trivial; on SMP this is a
 * test-and-test-and-set spinlock with PAUSE in the back-off path.
 *
 * The "irqsave" variants save and disable EFLAGS.IF before acquiring so the
 * lock can't deadlock against itself when an IRQ on the same CPU tries to
 * acquire while the local CPU already holds it.
 * ======================================================================== */

typedef struct { volatile uint32_t locked; } kb_spinlock_t;

/*
 * kb_local_irq_save - atomically read EFLAGS and disable interrupts.
 *
 * Returns the previous EFLAGS so the caller can restore the IF state via
 * kb_local_irq_restore() without trampling on flags the rest of the kernel
 * may rely on (DF, AC, etc.). Equivalent to Linux's local_irq_save() on i386.
 *
 * The pushfl/popl/cli sequence is not strictly atomic at the instruction
 * boundary but is atomic with respect to interrupt delivery on this CPU --
 * the cli takes effect before the next IRQ check.
 */
static inline uint32_t kb_local_irq_save(void)
{
    uint32_t flags;
    asm volatile("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

/*
 * kb_local_irq_restore - restore EFLAGS (re-enables interrupts iff the
 * caller's flags had IF set when they called kb_local_irq_save).
 */
static inline void kb_local_irq_restore(uint32_t flags)
{
    asm volatile("pushl %0; popfl" :: "r"(flags) : "memory", "cc");
}

/*
 * kb_spin_lock - acquire the spinlock, blocking with PAUSE until it is free.
 *
 * Implemented as a test-and-test-and-set: we first spin on a relaxed load
 * (cheap, stays in the local cache line as a Shared read), and only attempt
 * the atomic exchange when the lock looks free. This avoids hammering the
 * cache line with RMW operations under contention. Acquire ordering on the
 * successful exchange ensures all subsequent loads/stores in the critical
 * section see the previous holder's released stores.
 */
static inline void kb_spin_lock(kb_spinlock_t *l)
{
    while (__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE) != 0) {
        while (READ_ONCE(l->locked) != 0)
            asm volatile("pause");
    }
}

/*
 * kb_spin_unlock - release the spinlock with release ordering so all stores
 * inside the critical section are visible to the next acquirer.
 */
static inline void kb_spin_unlock(kb_spinlock_t *l)
{
    __atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
}

/*
 * kb_spin_lock_irqsave - kb_spin_lock + local IRQ disable, in that order.
 *
 * IRQs are disabled *before* the spin so the IRQ handler on the same CPU
 * can't fire while we're already holding the lock and try to take it again
 * (which would deadlock on UP and is a use-after-spin hazard on SMP).
 *
 * Returns EFLAGS as captured before disabling, for kb_spin_unlock_irqrestore.
 */
static inline uint32_t kb_spin_lock_irqsave(kb_spinlock_t *l)
{
    uint32_t flags = kb_local_irq_save();
    kb_spin_lock(l);
    return flags;
}

/*
 * kb_spin_unlock_irqrestore - mirror of kb_spin_lock_irqsave: release the
 * lock first, then restore the caller's previous IRQ-enable state.
 */
static inline void kb_spin_unlock_irqrestore(kb_spinlock_t *l, uint32_t flags)
{
    kb_spin_unlock(l);
    kb_local_irq_restore(flags);
}

/* Two locks. Splitting them lets the IRQ drain (kb_io_lock) run without
 * blocking task-side slot registration if the contention pattern ever
 * matters. For now both locks are held briefly and the split is just hygiene. */
static kb_spinlock_t kb_io_lock    = { 0 };  /* serialises controller drain */
static kb_spinlock_t kb_slots_lock = { 0 };  /* serialises slot table mutations */

/* ===========================================================================
 * PS/2 controller register layout
 * ======================================================================== */

#define PS2_DATA_PORT   0x60
#define PS2_STATUS_PORT 0x64

#define PS2_STAT_OBF    0x01    /* output buffer full -- byte ready in 0x60 */
#define PS2_STAT_IBF    0x02    /* input buffer full -- host write pending */
#define PS2_STAT_AUXB   0x20    /* byte is from the AUX channel (mouse) */

/* PS/2 keyboard commands & response bytes. */
#define PS2_KB_SET_LEDS 0xED
#define PS2_LED_SCROLL  0x01
#define PS2_LED_NUM     0x02
#define PS2_LED_CAPS    0x04

/* ===========================================================================
 * Internal keycodes (decoder output, translator input).
 *
 * Encoding:
 *   0x00..0x7F  -- raw set-1 make scancode (single byte, no e0 prefix)
 *   0x80..0xFF  -- "extended" key, encoded as KC_EXT(post_e0_byte_low_7bits)
 *                  i.e. the keycode value that would have appeared in the
 *                  set-1 make byte if the e0 prefix could be inlined.
 *
 * The make/break bit is *not* part of the keycode -- it travels alongside
 * as a separate boolean so callers don't have to re-strip it.
 * ======================================================================== */

typedef uint8_t kc_t;

#define KC_ESC          0x01
#define KC_BACKSPACE    0x0E
#define KC_TAB          0x0F
#define KC_ENTER        0x1C
#define KC_LCTRL        0x1D
#define KC_P            0x19   /* set-1 make code for 'P' (debug panic chord) */
#define KC_LSHIFT       0x2A
#define KC_RSHIFT       0x36
#define KC_LALT         0x38
#define KC_SPACE        0x39
#define KC_CAPSLOCK     0x3A
#define KC_F1           0x3B
#define KC_F2           0x3C
#define KC_F3           0x3D
#define KC_F4           0x3E
#define KC_F5           0x3F
#define KC_F6           0x40
#define KC_F7           0x41
#define KC_F8           0x42
#define KC_F9           0x43
#define KC_F10          0x44
#define KC_F11          0x57
#define KC_F12          0x58
#define KC_T            0x14
#define KC_C            0x2E

#define KC_EXT(b)       ((kc_t)((b) | 0x80))
#define KC_RCTRL        KC_EXT(0x1D)   /* e0 1d */
#define KC_RALT         KC_EXT(0x38)   /* e0 38 (AltGr) */
#define KC_KP_ENTER     KC_EXT(0x1C)
#define KC_KP_SLASH     KC_EXT(0x35)
#define KC_HOME         KC_EXT(0x47)
#define KC_END          KC_EXT(0x4F)
#define KC_PGUP         KC_EXT(0x49)
#define KC_PGDN         KC_EXT(0x51)
#define KC_INSERT       KC_EXT(0x52)
#define KC_DELETE       KC_EXT(0x53)
#define KC_ARROW_UP     KC_EXT(0x48)
#define KC_ARROW_DOWN   KC_EXT(0x50)
#define KC_ARROW_LEFT   KC_EXT(0x4B)
#define KC_ARROW_RIGHT  KC_EXT(0x4D)
#define KC_LSUPER       KC_EXT(0x5B)   /* e0 5b - left Windows/Super  */
#define KC_RSUPER       KC_EXT(0x5C)   /* e0 5c - right Windows/Super */
#define KC_MENU         KC_EXT(0x5D)   /* e0 5d - Menu/Application    */
#define KC_MUTE         KC_EXT(0x20)   /* the volume keys             */
#define KC_VOL_DOWN     KC_EXT(0x2E)
#define KC_VOL_UP       KC_EXT(0x30)

/* ===========================================================================
 * Set-1 -> ASCII translation tables (US QWERTY).
 *
 * Indexed by raw single-byte make code (the 0x00..0x58 subset). Anything
 * outside that range translates to 0 (drop). Capital letters and shifted
 * symbols come from the second table.
 * ======================================================================== */

static const unsigned char kc_ascii_lower[89] = {
    0,    0,   '1', '2', '3', '4', '5', '6',
    '7', '8',  '9', '0', '-', '=', '\b', '\t',
    'q', 'w',  'e', 'r', 't', 'y', 'u', 'i',
    'o', 'p',  '[', ']', '\n', 0,  'a', 's',
    'd', 'f',  'g', 'h', 'j', 'k', 'l', ';',
    '\'', '`', 0,  '\\','z', 'x', 'c', 'v',
    'b', 'n',  'm', ',', '.', '/', 0,   '*',
    0,   ' ',  0,   0,   0,   0,   0,   0,
    0,   0,    0,   0,   0,   0,   0,   '7',
    '8', '9',  '-', '4', '5', '6', '+', '1',
    '2', '3',  '0', '.', 0,   0,   0,   0,
    0
};

static const unsigned char kc_ascii_upper[89] = {
    0,    0,   '!', '@', '#', '$', '%', '^',
    '&', '*',  '(', ')', '_', '+', '\b', '\t',
    'Q', 'W',  'E', 'R', 'T', 'Y', 'U', 'I',
    'O', 'P',  '{', '}', '\n', 0,  'A', 'S',
    'D', 'F',  'G', 'H', 'J', 'K', 'L', ':',
    '"', '~',  0,   '|', 'Z', 'X', 'C', 'V',
    'B', 'N',  'M', '<', '>', '?', 0,   '*',
    0,   ' ',  0,   0,   0,   0,   0,   0,
    0,   0,    0,   0,   0,   0,   0,   '7',
    '8', '9',  '-', '4', '5', '6', '+', '1',
    '2', '3',  '0', '.', 0,   0,   0,   0,
    0
};

/* ===========================================================================
 * Ring buffers: SPSC, byte-wide, power-of-two size, 8-bit head/tail counters.
 *
 * Producer (IRQ): write data slot -> smp_wmb() -> publish new head.
 * Consumer (task): load head -> smp_rmb() -> read data slot -> advance tail.
 *
 * The buffer is "empty" when head == tail; "full" when (head - tail) ==
 * SIZE - 1. We keep one slot reserved so the empty/full states are
 * distinguishable. Counter wraparound is intentional and exact because the
 * sizes are powers of two: subtracting tail from head modulo 256 gives the
 * occupancy.
 *
 * On x86 a single-byte aligned store/load is atomic at the hardware level,
 * so head/tail observers never see torn values. The volatile qualifiers
 * defeat compiler hoisting in polling loops (e.g. keyboard_getchar's spin).
 * ======================================================================== */

#define KB_BUF_SIZE 256                  /* global fallback ring */
#define KB_BUF_MASK (KB_BUF_SIZE - 1)

static volatile uint8_t kb_buf[KB_BUF_SIZE];
static volatile uint8_t kb_buf_head = 0;
static volatile uint8_t kb_buf_tail = 0;

/*
 * buf_count_v - return the number of bytes currently queued in the global
 * fallback ring. Wraparound-safe because head and tail are uint8_t and the
 * buffer size is exactly 256: (head - tail) modulo 256 is the occupancy.
 */
static inline uint8_t buf_count_v(void)
{
    return (uint8_t)(READ_ONCE(kb_buf_head) - READ_ONCE(kb_buf_tail));
}

/*
 * buf_push - append c to the global fallback ring (SPSC, IRQ-side producer).
 *
 * Drops c silently if the ring is full -- losing input under sustained
 * overflow is preferable to blocking in IRQ context. The store-data,
 * smp_wmb(), publish-head sequence is the SPSC publication protocol that
 * pairs with buf_pop()'s load-head, smp_rmb(), read-data sequence.
 */
static void buf_push(unsigned char c)
{
    uint8_t head = kb_buf_head;
    uint8_t tail = READ_ONCE(kb_buf_tail);
    if ((uint8_t)(head - tail) >= KB_BUF_SIZE - 1) return;
    kb_buf[head & KB_BUF_MASK] = c;
    smp_wmb();                                                /* data before head */
    WRITE_ONCE(kb_buf_head, (uint8_t)(head + 1));
}

/*
 * buf_pop - remove and return the oldest byte in the global ring. Caller
 * must have established non-emptiness first (buf_count_v() != 0).
 *
 * The smp_rmb() between caller's head-observation and our data-read is what
 * stops the compiler from speculatively reading kb_buf[tail] before head is
 * proven greater than tail. The closing smp_wmb() before the tail bump is
 * symmetry hygiene -- on x86 it's a compiler-only fence.
 */
static unsigned char buf_pop(void)
{
    uint8_t tail = kb_buf_tail;
    smp_rmb();
    unsigned char c = kb_buf[tail & KB_BUF_MASK];
    smp_wmb();
    WRITE_ONCE(kb_buf_tail, (uint8_t)(tail + 1));
    return c;
}

/* One keyboard ring per task that reads input.  Must cover every
 * concurrent consumer: the 4 VT shells PLUS a ring-3 app on each VT
 * (maktop/vix/clock all call keyboard_getchar).  4 was only enough for
 * the bare shells, so launching an app on every VT starved the last one
 * of a slot and silently dropped its keystrokes.  Sized to MAX_TASKS. */
#define KB_TASK_SLOTS  8
#define KB_SLOT_BUF    64
#define KB_SLOT_MASK   (KB_SLOT_BUF - 1)

typedef struct {
    /* owner pointer published with __atomic semantics. NULL = slot is free
     * and may be claimed via CAS. */
    task_t * volatile owner;
    volatile uint8_t  buf[KB_SLOT_BUF];
    volatile uint8_t  head;
    volatile uint8_t  tail;
    volatile uint8_t  raw_mode;
    volatile uint8_t  scancode_mode;
} kb_slot_t;

static kb_slot_t kb_slots[KB_TASK_SLOTS];

/* The "focused" task receives all keyboard input. Pointer-sized so atomic
 * on x86; we use __atomic_{load,store}_n for explicit publication semantics. */
static task_t * volatile kb_focused = NULL;

/* SIGINT delivery on Ctrl+C is now via sig_send(kb_focused, SIGINT) -- see
 * the Ctrl+C handler below.  The previous kb_sigint global plus
 * keyboard_sigint_consume() shim is gone (slice 8 phase 3); consumers
 * that want to observe a SIGINT either install a handler / check
 * sig_pending themselves, or rely on the kernel's default-terminate
 * action via sig_deliver in schedule(). */

/*
 * slot_count_v - per-task ring occupancy. Same wraparound trick as
 * buf_count_v but on the 64-byte per-slot ring.
 */
static inline uint8_t slot_count_v(const kb_slot_t *s)
{
    return (uint8_t)(READ_ONCE(s->head) - READ_ONCE(s->tail));
}

/*
 * slot_empty_v - true iff the per-task ring is empty. Cheaper than
 * slot_count_v because it does not need a subtraction, just two loads.
 */
static inline int slot_empty_v(const kb_slot_t *s)
{
    return READ_ONCE(s->head) == READ_ONCE(s->tail);
}

/*
 * slot_push - push c into the per-task ring (SPSC, IRQ-side producer).
 *
 * Drops c if the ring is full. Same publication protocol as buf_push:
 * data store, smp_wmb(), head publish.
 */
static void slot_push(kb_slot_t *s, unsigned char c)
{
    uint8_t head = s->head;
    uint8_t tail = READ_ONCE(s->tail);
    if ((uint8_t)(head - tail) >= KB_SLOT_BUF - 1) return;
    s->buf[head & KB_SLOT_MASK] = c;
    smp_wmb();                                                /* data before head */
    WRITE_ONCE(s->head, (uint8_t)(head + 1));
}

/*
 * slot_pop - remove and return the oldest byte from the per-task ring.
 * Caller must have established non-emptiness first.
 */
static unsigned char slot_pop(kb_slot_t *s)
{
    uint8_t tail = s->tail;
    smp_rmb();                                                /* head before data */
    unsigned char c = s->buf[tail & KB_SLOT_MASK];
    smp_wmb();
    WRITE_ONCE(s->tail, (uint8_t)(tail + 1));
    return c;
}

/* ===========================================================================
 * Slot table: lock-free lookup, locked CAS-based mutation.
 *
 * Slots are never compacted -- once allocated, a task's slot index is stable
 * for the lifetime of that task. owner==NULL means the slot is free. The
 * IRQ-side scan ignores NULL owners. Task-side registration/release goes
 * through atomic CAS so two CPUs can race-claim a slot safely.
 * ======================================================================== */

/*
 * slot_lookup - find the slot index whose owner matches t, or -1 if t isn't
 * registered. Lock-free and safe from any context: owner pointers are
 * pointer-sized and aligned, so a single __atomic_load_n is atomic on x86,
 * and we never observe a torn pointer value.
 */
static int slot_lookup(task_t *t)
{
    for (int i = 0; i < KB_TASK_SLOTS; i++) {
        if (__atomic_load_n(&kb_slots[i].owner, __ATOMIC_ACQUIRE) == t)
            return i;
    }
    return -1;
}

/*
 * slot_register - register t into a free slot, or return its existing slot.
 * Returns the slot index, or -1 if the pool is exhausted.
 *
 * Fast path: a lock-free slot_lookup. If t is already registered we return
 * immediately without touching the lock.
 *
 * Slow path: take kb_slots_lock (irq-safe) and re-check under the lock --
 * a concurrent CPU may have raced us to register t. If still absent, scan
 * the table and CAS the first NULL owner from NULL to t. If we just claimed
 * the very first slot, install ourselves as the default keyboard focus so
 * that input has somewhere to go before vtty_register() runs.
 *
 * SMP-safe: even if two CPUs reach the slow path simultaneously, exactly
 * one CAS will succeed per free slot, and both will return a valid index
 * (or both will see "full" if the pool is exhausted).
 */
static int slot_register(task_t *t)
{
    if (!t) return -1;
    int existing = slot_lookup(t);
    if (existing >= 0) return existing;

    uint32_t flags = kb_spin_lock_irqsave(&kb_slots_lock);
    existing = slot_lookup(t);
    if (existing >= 0) {
        kb_spin_unlock_irqrestore(&kb_slots_lock, flags);
        return existing;
    }
    int idx = -1;
    for (int i = 0; i < KB_TASK_SLOTS; i++) {
        task_t *expected = NULL;
        if (__atomic_compare_exchange_n(&kb_slots[i].owner, &expected, t,
                                        /*weak=*/0,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            kb_slots[i].head = 0;
            kb_slots[i].tail = 0;
            kb_slots[i].raw_mode = 0;
            kb_slots[i].scancode_mode = 0;
            idx = i;
            break;
        }
    }
    if (idx >= 0 &&
        __atomic_load_n(&kb_focused, __ATOMIC_ACQUIRE) == NULL) {
        __atomic_store_n(&kb_focused, t, __ATOMIC_RELEASE);
    }
    kb_spin_unlock_irqrestore(&kb_slots_lock, flags);
    return idx;
}

/*
 * keyboard_release_task - free the slot bound to t and clear the focus if it
 * points at t. Called when a task exits or relinquishes its keyboard input
 * (e.g. shell after `exec` returns).
 *
 * Order matters: clear focus *before* freeing the slot, so the IRQ handler
 * (which loads kb_focused with acquire ordering) cannot route a byte to a
 * slot that has already been NULL'd out.
 *
 * Idempotent and NULL-safe.
 */
void keyboard_release_task(task_t *t)
{
    if (!t) return;
    uint32_t flags = kb_spin_lock_irqsave(&kb_slots_lock);

    task_t *expected = t;
    int was_focused =
        __atomic_compare_exchange_n(&kb_focused, &expected, (task_t *)NULL,
                                    /*weak=*/0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);

    for (int i = 0; i < KB_TASK_SLOTS; i++) {
        if (__atomic_load_n(&kb_slots[i].owner, __ATOMIC_ACQUIRE) == t) {
            kb_slots[i].head = 0;
            kb_slots[i].tail = 0;
            kb_slots[i].raw_mode = 0;
            kb_slots[i].scancode_mode = 0;
            __atomic_store_n(&kb_slots[i].owner, (task_t *)NULL,
                             __ATOMIC_RELEASE);
            break;
        }
    }
    kb_spin_unlock_irqrestore(&kb_slots_lock, flags);

    /* If the focused task died, force the keyboard back to cooked mode + clear
     * modifier state.  A ring-3 app (doom in scancode mode, kbtester in raw
     * mode) launched from EITHER the in-kernel shell OR userland sh.elf would
     * otherwise leave the mode/modifiers stuck, so every subsequent key in the
     * shell came out wrong.  This is the universal exit path (task_exit). */
    if (was_focused) {
        keyboard_set_scancode(0);
        keyboard_set_raw(0);
    }
}

/* ===========================================================================
 * Router
 * ======================================================================== */

/*
 * kb_route - deliver one cooked byte to the focused task, falling back to
 * the global ring if there is no focused task or no registered slot for it.
 *
 * Called from IRQ context only; it never mutates the slot table, never
 * blocks, and never recurses. The acquire load on kb_focused pairs with
 * the release stores in keyboard_set_focus() / slot_register(), so we
 * always see a fully-published owner pointer for
 * whatever task is currently focused.
 */
/* Test-mode flag (set by keyboard_test_begin, cleared by keyboard_test_end).
 * When non-zero, kb_route bypasses focus-based routing and pushes directly to
 * the global fallback ring so keyboard_test_drain() can read deterministically
 * without racing the live shell task's focus registration. */
extern volatile int kb_test_active;

static void kb_route(unsigned char c)
{
    if (__atomic_load_n(&kb_test_active, __ATOMIC_ACQUIRE)) {
        buf_push(c);
        return;
    }
    task_t *f = __atomic_load_n(&kb_focused, __ATOMIC_ACQUIRE);
    if (f) {
        for (int i = 0; i < KB_TASK_SLOTS; i++) {
            if (__atomic_load_n(&kb_slots[i].owner, __ATOMIC_ACQUIRE) == f) {
                slot_push(&kb_slots[i], c);
                return;
            }
        }
    }
    buf_push(c);
}

/* ===========================================================================
 * Decoder + modifier tracker
 *
 * State machine over raw set-1 bytes. Strict make/break separation: a break
 * (top bit set on the post-prefix byte) only updates modifier state and is
 * never fed to the translator. Auto-repeat is presented by the controller as
 * repeated *make* events, which is exactly what the shell wants for typematic
 * repeat -- we don't filter them.
 *
 * Lost-IRQ tolerance: the state machine is one-shot per prefix. An unexpected
 * 0xE0/0xE1 simply restarts the prefix; an unexpected non-prefix byte during
 * E1 advances or terminates the sequence. The decoder cannot livelock.
 * ======================================================================== */

typedef enum {
    DEC_NORMAL    = 0,
    DEC_AFTER_E0  = 1,
    DEC_AFTER_E1A = 2,
    DEC_AFTER_E1B = 3,
} dec_state_t;

static dec_state_t dec_state = DEC_NORMAL;

/* Modifier state lives at the decoder layer. We track left and right
 * sides separately so a "release-the-other-shift" sequence doesn't
 * accidentally clear a still-held shift. The compound mod_{shift,ctrl,alt}
 * fields are recomputed after every press/release. */
static int mod_shift   = 0;
static int mod_ctrl    = 0;
static int mod_alt     = 0;
static int mod_caps    = 0;
static int mod_lshift  = 0;
static int mod_rshift  = 0;
static int mod_lctrl   = 0;
static int mod_rctrl   = 0;
static int mod_lalt    = 0;
static int mod_ralt    = 0;

/* Typematic-repeat filter for modifier keys.
 *
 * PS/2 hardware repeats a held key's *make* code at ~30 Hz with no
 * intervening break.  For letter keys that's typematic auto-repeat (the
 * shell wants it), but for modifiers it's pathological:
 *
 *   - Caps Lock toggles mod_caps on every make, so holding the key
 *     ping-pongs the toggle 30x/sec.  Observed in kbtester PR #124.
 *   - In raw mode, every Shift/Ctrl/Alt/Super/Menu make re-emits a
 *     KEY_*_DOWN sentinel; held Shift floods kbtester's serial log
 *     at 30 Hz.
 *
 * Linux's drivers/input/keyboard/atkbd.c handles auto-repeat in the
 * input layer rather than the scancode decoder, but for our purposes
 * the simplest correct thing is to drop modifier makes that arrive
 * without an intervening break.  Indexed by kc so we naturally
 * distinguish LSHIFT (0x2A) from RSHIFT (0x36) etc. -- 256 bytes is
 * trivial.  Letter/symbol keys are left untouched so typematic repeat
 * still works for typed text.
 */
static uint8_t s_modkey_held[256] = { 0 };

/* ===========================================================================
 * LED sync
 *
 * The PS/2 keyboard owns its Caps/Num/Scroll Lock indicator LEDs; the host
 * must explicitly tell it which to light by writing 0xED followed by a bitmap
 * (bit 0 Scroll, bit 1 Num, bit 2 Caps).  The keyboard ACKs each byte with
 * 0xFA on the data port; that ACK arrives via the regular IRQ path and is
 * filtered out by decoder_feed's controller-response check, so kb_sync_leds
 * is fire-and-forget.
 *
 * We do not poll for the ACK synchronously: kb_sync_leds is reached from
 * apply_modifier which runs inside the IRQ handler with kb_io_lock held, so
 * spinning on PS2_STAT_OBF would block the very IRQ that's supposed to drain
 * it.  At boot (keyboard_init) we're outside IRQ context but tasking has not
 * started so there's no contention either way.
 *
 * Software-shadowed state lets the ktest harness verify that LED updates
 * fired with the expected bitmap without actually programming hardware.
 */
static int     s_caps_on   = 0;
static int     s_num_on    = 0;
static int     s_scroll_on = 0;
static volatile uint8_t s_leds_last_sent  = 0xFF;  /* sentinel: never sent */
static volatile uint32_t s_leds_send_count = 0;

/* kb_send_byte_polled - write b to the keyboard data port, waiting briefly
 * for the controller's input buffer to drain first.  Bounded poll so a
 * wedged controller can't livelock us. */
static void kb_send_byte_polled(uint8_t b)
{
    for (int i = 0; i < 1000; i++) {
        if (!(inb(PS2_STATUS_PORT) & PS2_STAT_IBF)) break;
        asm volatile("pause");
    }
    outb(PS2_DATA_PORT, b);
}

/* kb_sync_leds - compute the current LED bitmap and program the keyboard.
 * Test mode: just update the software shadow so ktest can observe the
 * effect without talking to the hardware. */
static void kb_sync_leds(void)
{
    uint8_t bitmap = (s_caps_on   ? PS2_LED_CAPS   : 0)
                   | (s_num_on    ? PS2_LED_NUM    : 0)
                   | (s_scroll_on ? PS2_LED_SCROLL : 0);
    s_leds_last_sent = bitmap;
    __atomic_add_fetch(&s_leds_send_count, 1, __ATOMIC_RELEASE);

    /* Serial log so iso-test can verify the LED update reached the wire,
     * even without visibility into the physical LED state. */
    Serial_WriteString("KB_LED: ");
    Serial_WriteHex((uint32_t)bitmap);  /* prints "0xNNNNNNNN" */
    Serial_WriteString("\n");

    if (__atomic_load_n(&kb_test_active, __ATOMIC_ACQUIRE))
        return;

    kb_send_byte_polled(PS2_KB_SET_LEDS);
    kb_send_byte_polled(bitmap);
}

/* Raw mode: see keyboard_set_raw().  When set, on_make delivers modifier
 * presses, F-keys, Caps, and Super as sentinel bytes; cooked shortcuts
 * (Alt+F1..F4 vtty switch) are suspended.  Ctrl+C
 * still fires so a raw-mode app can be exited the usual way.  The active
 * flags mirror the focused task's saved slot state so console switching
 * restores each owner without leaking modes across sessions. */
static volatile int kb_raw_mode = 0;

/* Scancode passthrough: when set, deliver_kc routes the raw set-1 single-byte
 * code (low7 of the keycode) with bit 0x80 = break, for BOTH make and break
 * events, bypassing all cooked/raw translation.  This is the make/break stream
 * a game (doom.elf) needs; cooked + sentinel raw modes only ever emit makes. */
static volatile int kb_scancode_mode = 0;

/* Ctrl-Alt-Del requested (set in IRQ, serviced in task context by
 * keyboard_getchar -> cad_menu).  Text/shell sessions only. */
static volatile int kb_cad_pending = 0;

static void kb_reset_mods(void);

static void kb_save_mode_for_task(task_t *t)
{
    int s = slot_lookup(t);
    if (s < 0) return;
    kb_slots[s].raw_mode =
        (uint8_t)(__atomic_load_n(&kb_raw_mode, __ATOMIC_ACQUIRE) ? 1 : 0);
    kb_slots[s].scancode_mode =
        (uint8_t)(__atomic_load_n(&kb_scancode_mode, __ATOMIC_ACQUIRE) ? 1 : 0);
}

static void kb_restore_mode_for_task(task_t *t)
{
    int raw = 0, sc = 0;
    int s = slot_lookup(t);
    if (s >= 0) {
        raw = READ_ONCE(kb_slots[s].raw_mode) ? 1 : 0;
        sc  = READ_ONCE(kb_slots[s].scancode_mode) ? 1 : 0;
    }
    __atomic_store_n(&kb_raw_mode, raw, __ATOMIC_SEQ_CST);
    __atomic_store_n(&kb_scancode_mode, sc, __ATOMIC_SEQ_CST);
    kb_reset_mods();
}

/* Clear all modifier state.  Scancode passthrough bypasses apply_modifier, so a
 * Shift/Ctrl held during a game (doom's run key) would otherwise stay "stuck"
 * after returning to cooked mode -- every subsequent key would come out shifted.
 * Reset on every raw/scancode mode change so cooked input starts clean. */
static void kb_reset_mods(void)
{
    mod_lshift = mod_rshift = mod_lctrl = mod_rctrl = mod_lalt = mod_ralt = 0;
    mod_shift  = mod_ctrl  = mod_alt = 0;
    for (unsigned i = 0; i < sizeof(s_modkey_held); i++) s_modkey_held[i] = 0;
}

void keyboard_set_scancode(int on)
{
    __atomic_store_n(&kb_scancode_mode, on ? 1 : 0, __ATOMIC_SEQ_CST);
    kb_save_mode_for_task(task_current());
    kb_reset_mods();
}

void keyboard_set_raw(int on)
{
    /* Memory ordering: a sequentially consistent store keeps the IRQ
     * handler from observing the flag before any other state the caller
     * wrote (the raw-mode contract doesn't actually require any other
     * shared state today, but the cost is one mfence and the future-
     * proofing is worth it). */
    __atomic_store_n(&kb_raw_mode, on ? 1 : 0, __ATOMIC_SEQ_CST);
    kb_save_mode_for_task(task_current());
    kb_reset_mods();
}

/*
 * translate_make - convert a keycode into the cooked byte that should be
 * routed to the focused task, taking current modifier state into account.
 * Returns 0 to mean "drop this event".
 *
 * Handles three classes of input:
 *
 *   1. Recognised extended keys (arrows, page keys, keypad enter/slash) become their
 *      KEY_* sentinel bytes or their plain ASCII equivalents.
 *   2. Other extended keys are dropped (we'll add Home/End/Del as the shell
 *      grows to use them).
 *   3. Single-byte make codes are looked up in the QWERTY ASCII table,
 *      with shift XOR caps governing letter case and shift alone governing
 *      symbol case. Ctrl + letter folds the result into the corresponding
 *      ASCII control code (Ctrl-A == 0x01, etc.).
 */
static unsigned char translate_make(kc_t kc)
{
    switch (kc) {
        case KC_ESC:         return 0x1B;
        case KC_ARROW_UP:    return (unsigned char)KEY_ARROW_UP;
        case KC_ARROW_DOWN:  return (unsigned char)KEY_ARROW_DOWN;
        case KC_ARROW_LEFT:  return (unsigned char)KEY_ARROW_LEFT;
        case KC_ARROW_RIGHT: return (unsigned char)KEY_ARROW_RIGHT;
        case KC_PGUP:        return (unsigned char)KEY_PAGE_UP;
        case KC_PGDN:        return (unsigned char)KEY_PAGE_DOWN;
        case KC_HOME:        return (unsigned char)KEY_HOME;
        case KC_END:         return (unsigned char)KEY_END;
        case KC_DELETE:      return (unsigned char)KEY_DELETE;
        case KC_KP_ENTER:    return '\n';
        case KC_KP_SLASH:    return '/';
        default: break;
    }
    if (kc & 0x80) return 0;

    if (kc >= sizeof(kc_ascii_lower)) return 0;

    unsigned char lower = kc_ascii_lower[kc];
    if (!lower) return 0;

    int is_letter = (lower >= 'a' && lower <= 'z');
    int upper     = is_letter ? (mod_shift ^ mod_caps) : mod_shift;
    unsigned char c = upper ? kc_ascii_upper[kc] : lower;
    if (!c) return 0;

    if (mod_ctrl && is_letter)
        return (unsigned char)(lower - 'a' + 1);

    return c;
}

/*
 * apply_modifier - update modifier-key state on a make or break event.
 *
 * Tracks left and right sides of shift/ctrl/alt independently so that
 * holding LSHIFT, pressing and releasing RSHIFT, and continuing to hold
 * LSHIFT does not accidentally clear shift state in the middle. The
 * compound mod_shift / mod_ctrl / mod_alt fields are recomputed each time.
 *
 * Caps Lock is a *toggle* on press (down==1) and is otherwise unaffected
 * by the release event -- this matches every PC keyboard since the AT.
 *
 * Non-modifier keys are silently ignored.
 */
static void apply_modifier(kc_t kc, int is_break)
{
    int down = !is_break;
    switch (kc) {
        case KC_LSHIFT:   mod_lshift = down; break;
        case KC_RSHIFT:   mod_rshift = down; break;
        case KC_LCTRL:    mod_lctrl  = down; break;
        case KC_RCTRL:    mod_rctrl  = down; break;
        case KC_LALT:     mod_lalt   = down; break;
        case KC_RALT:     mod_ralt   = down; break;
        case KC_CAPSLOCK:
            if (down) {
                mod_caps = !mod_caps;
                s_caps_on = mod_caps;
                kb_sync_leds();
            }
            break;
        default: return;
    }
    mod_shift = mod_lshift | mod_rshift;
    mod_ctrl  = mod_lctrl  | mod_rctrl;
    mod_alt   = mod_lalt   | mod_ralt;
}

/*
 * on_make - dispatch a single "make" (key-down) event.
 *
 * Order of precedence (Linux's drivers/tty/vt/keyboard.c does roughly the
 * same thing in a much more sophisticated way):
 *
 *   1. Modifier keys never produce output.
 *   2. Alt + F1..F4 switches the active virtual TTY.
 *   3. Ctrl-C raises the SIGINT flag and *also* delivers 0x03 to the
 *      focused task -- the shell readline observes the byte to abort the
 *      current input line, while shell_cmd_apps uses the flag to force-
 *      kill a child task during exec.
 *   6. Anything else is translated and routed.
 */
static void on_make(kc_t kc)
{
    int raw = __atomic_load_n(&kb_raw_mode, __ATOMIC_ACQUIRE);

    /* Modifier keys: silent in cooked mode, sentinel byte in raw mode.
     * The state itself is updated by apply_modifier irrespective of mode
     * so Ctrl+C / shift+letter / Alt+Fn semantics keep working. */
    switch (kc) {
        case KC_LSHIFT: case KC_RSHIFT:
            if (raw) kb_route((unsigned char)KEY_SHIFT_DOWN);
            return;
        case KC_LCTRL:  case KC_RCTRL:
            if (raw) kb_route((unsigned char)KEY_CTRL_DOWN);
            return;
        case KC_LALT:   case KC_RALT:
            if (raw) kb_route((unsigned char)KEY_ALT_DOWN);
            return;
        case KC_CAPSLOCK:
            if (raw) kb_route((unsigned char)KEY_CAPS_TOGGLE);
            return;
        case KC_LSUPER: case KC_RSUPER:
            if (raw) kb_route((unsigned char)KEY_SUPER_DOWN);
            return;
        case KC_MENU:
            if (raw) kb_route((unsigned char)KEY_MENU_DOWN);
            return;
        default: break;
    }

    /* Cooked-mode shortcuts: Alt+Fn TTY switch and Ctrl+Tab cycle.  Raw-mode
     * apps (kbtester) need every keystroke as data, so the global F5/F6 console
     * switch is handled earlier in deliver_kc(), before raw/scancode routing
     * chooses the active owner. */
    if (!raw) {
        if (mod_alt) {
            switch (kc) {
                case KC_F1: vtty_switch(0); return;
                case KC_F2: vtty_switch(1); return;
                case KC_F3: vtty_switch(2); return;
                case KC_F4: vtty_switch(3); return;
                case KC_T:  vtty_request_open(); return;
                default: break;
            }
        }
        /* Alt+Tab / Ctrl+Tab: cycle forward through live VT slots.
         * Alt+Shift+Tab / Ctrl+Shift+Tab: cycle backward.  (Ctrl+Tab kept as
         * an alias for Windows hosts where Alt+Tab is grabbed by the host WM.) */
        if ((mod_alt || mod_ctrl) && kc == KC_TAB) {
            int n = vtty_count();
            if (n > 1) {
                int cur  = vtty_active();
                int next = mod_shift ? (cur + n - 1) % n : (cur + 1) % n;
                vtty_switch(next);
            }
            return;
        }
    }

    /* Resolve the unshifted ASCII letter for the Ctrl-C shortcut below; this
     * avoids hardcoding scancode magic numbers.  Ctrl + any other letter is
     * folded to its 0x01..0x1A control byte by translate_make() and delivered
     * to the focused app -- e.g. Ctrl-A = "select all" in a GUI text field. */
    unsigned char letter = (kc < sizeof(kc_ascii_lower)) ? kc_ascii_lower[kc] : 0;

    /* Ctrl+C fires in BOTH modes - it's how a raw-mode app gets exited.
     * Deliver SIGINT to the focused task (Linux-style); the kernel's
     * default-terminate action in sig_deliver does the kill, the shell
     * keeps SIGINT ignored at startup so its own prompt isn't affected.
     * kb_route(0x03) is still issued so raw-mode apps that *want* to
     * handle Ctrl+C cooperatively (e.g. a future vix) can read the byte
     * before the kernel terminates them on the next schedule pass. */
    if (mod_ctrl && letter == 'c') {
        task_t *f = __atomic_load_n(&kb_focused, __ATOMIC_ACQUIRE);
        if (f && tty_console_isig(f))
            sig_send(f, SIGINT);
        kb_route(0x03);
        return;
    }

    /* F1..F12 sentinels.  Cooked mode reaches here only when Alt is not
     * held (Alt+F1..F4 was intercepted above); raw mode reaches here
     * unconditionally and the Alt sentinel was already routed. */
    switch (kc) {
        case KC_F1:  kb_route((unsigned char)KEY_F1);  return;
        case KC_F2:  kb_route((unsigned char)KEY_F2);  return;
        case KC_F3:  kb_route((unsigned char)KEY_F3);  return;
        case KC_F4:  kb_route((unsigned char)KEY_F4);  return;
        case KC_F5:  kb_route((unsigned char)KEY_F5);  return;
        case KC_F6:  kb_route((unsigned char)KEY_F6);  return;
        case KC_F7:  kb_route((unsigned char)KEY_F7);  return;
        case KC_F8:  kb_route((unsigned char)KEY_F8);  return;
        case KC_F9:  kb_route((unsigned char)KEY_F9);  return;
        case KC_F10: kb_route((unsigned char)KEY_F10); return;
        case KC_F11: kb_route((unsigned char)KEY_F11); return;
        case KC_F12: kb_route((unsigned char)KEY_F12); return;
        default: break;
    }

    unsigned char out = translate_make(kc);
    if (out) kb_route(out);
}

/*
 * is_modifier_kc - true iff kc names a modifier key whose typematic
 * auto-repeat should be filtered.  Letter/digit/symbol keys are NOT
 * included here: the shell relies on PS/2 typematic repeat for held
 * letters and we don't want to interfere with that.
 */
static int is_modifier_kc(kc_t kc)
{
    switch (kc) {
        case KC_LSHIFT: case KC_RSHIFT:
        case KC_LCTRL:  case KC_RCTRL:
        case KC_LALT:   case KC_RALT:
        case KC_CAPSLOCK:
        case KC_LSUPER: case KC_RSUPER:
        case KC_MENU:
            return 1;
        default:
            return 0;
    }
}

/*
 * deliver_kc - apply the modifier typematic-repeat filter, then update
 * modifier state and dispatch to on_make if this is a make event.
 *
 * For a modifier key: if s_modkey_held[kc] is already 1 on a make event,
 * the controller is re-firing the make at typematic rate -- drop the
 * event entirely (no toggle, no sentinel re-emission).  On break, clear
 * the held flag so the next genuine press can fire.
 *
 * For non-modifier keys: always propagate.  Held letter keys still get
 * their make repeated at ~30 Hz, which is exactly the shell's typematic
 * auto-repeat contract.
 */
static void deliver_kc(kc_t kc, int is_break)
{
    int is_mod = is_modifier_kc(kc);
    if (is_mod) {
        if (!is_break) {
            if (s_modkey_held[kc]) return;  /* drop typematic repeat */
            s_modkey_held[kc] = 1;
        } else {
            s_modkey_held[kc] = 0;
        }
    }
    apply_modifier(kc, is_break);

    /* Console switching is global: the chord is consumed before the active
     * owner sees it, including GUI sessions and raw/scancode terminal apps.
     * Accept both Alt+Fn and Ctrl+Alt+Fn so the older Makar shortcut and the
     * Linux-style VT chord land on the same owner-switch path. */
    if (!is_break && mod_alt) {
        switch (kc) {
            case KC_F5:
                vtty_switch_root_text();
                return;
            case KC_F6:
                vtty_switch_root_gui();
                return;
            default:
                break;
        }
    }

    /* Ctrl-Alt-Del is a firmware-level chord: detect it in BOTH cooked and
     * scancode mode (on_make is skipped in scancode mode, so it can't live
     * there) so a focused game -- doom in a window or fullscreen -- can still
     * raise the GUI power menu and the mash-twice hard reset.  Consumed here so
     * it never reaches the game.  In a text session it's serviced by
     * keyboard_getchar -> cad_menu; under the GUI the WM polls SYS_CAD_PENDING.
     * Escape hatch: a *second* CAD within ~1 s triggers an immediate 8042 CPU
     * reset -- safe from IRQ context, the classic "mash Ctrl-Alt-Del". */
    if (!is_break && mod_ctrl && mod_alt && kc == KC_DELETE) {
        static uint32_t last_cad = 0;
        uint32_t now = timer_get_ticks();
        if (last_cad && (now - last_cad) < TIMER_HZ)
            outb(0x64, 0xFE);                 /* pulse RESET line via the 8042 */
        last_cad = now;
        __atomic_store_n(&kb_cad_pending, 1, __ATOMIC_RELEASE);
        return;
    }

    /* Debug panic chord: Ctrl+Alt+Shift+P deliberately raises a kernel panic so
     * the panic path can be exercised on real hardware / hypervisors where
     * there's no QEMU monitor (the equivalent of Linux's Magic-SysRq 'c' crash
     * or Windows' keyboard-initiated crashdump).  Detected here in the decode
     * path so it fires from text, GUI and fullscreen-game (scancode) modes
     * alike.  Distinct from Ctrl-Alt-Del -- it requires Shift and uses 'P', so
     * the power-menu chord is untouched and this can't be hit by accident.
     * Fires immediately: we're halting regardless, so IRQ context is fine. */
    if (!is_break && mod_ctrl && mod_alt && mod_shift && kc == KC_P)
        KPANIC("debug panic chord (Ctrl+Alt+Shift+P)");

    /* The volume keys work whatever is running, and never reach it. */
    if (kc == KC_MUTE || kc == KC_VOL_DOWN || kc == KC_VOL_UP) {
        if (!is_break)
            sound_volume_key(kc == KC_MUTE ? 0 : kc == KC_VOL_UP ? 5 : -5);
        return;
    }

    /* Scancode passthrough: raw set-1 byte (low7 | 0x80-break) for make AND
     * break, no translation.  e0-extended keys collapse to their low7 (e.g.
     * arrow up -> 0x48), matching the soso/doom scancode convention. */
    if (__atomic_load_n(&kb_scancode_mode, __ATOMIC_ACQUIRE)) {
        kb_route((unsigned char)((kc & 0x7F) | (is_break ? 0x80 : 0)));
        return;
    }

    if (!is_break) on_make(kc);
}

/*
 * decoder_feed - feed one raw set-1 byte to the decoder state machine.
 *
 * Output is exactly one keycode event (via apply_modifier + on_make) or
 * zero events, depending on whether the byte completes a keycode or merely
 * advances a prefix sequence.
 *
 * State transitions:
 *
 *   any state   + 0xE0          -> DEC_AFTER_E0   (start/restart e0 prefix)
 *   any state   + 0xE1          -> DEC_AFTER_E1A  (start/restart Pause seq)
 *   DEC_NORMAL  + b              -> emit kc=(b&0x7F), break=(b>>7)
 *   DEC_AFTER_E0+ b              -> emit kc=KC_EXT(b&0x7F), break=(b>>7);
 *                                   except (b&0x7F)==KC_LSHIFT (PrintScreen
 *                                   "fake shift") which is dropped to keep
 *                                   real shift state honest.
 *   DEC_AFTER_E1A + b            -> DEC_AFTER_E1B  (consume first half)
 *   DEC_AFTER_E1B + b            -> DEC_NORMAL     (consume second half)
 *
 * Controller-internal status bytes that are never legitimate set-1
 * scancodes (0x00 buffer-error, 0xEE echo, 0xFA ack, 0xFE resend, 0xFF
 * buffer-overflow) reset the state machine to NORMAL without emitting
 * an event -- they only ever arrive as replies to controller commands.
 *
 * Note: 0xAA is deliberately NOT in this filter even though it's the
 * controller's BAT-pass byte, because 0xAA is also the legitimate break
 * scancode for LSHIFT (make 0x2A | 0x80). The BAT-pass byte is only
 * emitted at power-on/reset, before keyboard_init drains the buffer
 * and registers the IRQ handler, so it never reaches decoder_feed.
 * Filtering it unconditionally would silently swallow every LSHIFT
 * release -- this was a real bug surfaced by the new ktest harness.
 *
 * Once the kernel starts sending controller commands (LED sync, scan-
 * code-set selection) the right way to disambiguate replies from
 * scancodes is a per-command "expecting reply" window driven by the
 * command queue (Linux's i8042 layer does this); for now we have no
 * commands in flight so the simpler "never filter 0xAA" suffices.
 */
static void decoder_feed(uint8_t sc)
{
    switch (sc) {
        case 0x00: case 0xEE: case 0xFA: case 0xFE: case 0xFF:
            dec_state = DEC_NORMAL;
            return;
    }

    if (sc == 0xE0) { dec_state = DEC_AFTER_E0;  return; }
    if (sc == 0xE1) { dec_state = DEC_AFTER_E1A; return; }

    switch (dec_state) {

    case DEC_AFTER_E1A:
        dec_state = DEC_AFTER_E1B;
        return;

    case DEC_AFTER_E1B:
        dec_state = DEC_NORMAL;
        return;

    case DEC_AFTER_E0: {
        dec_state = DEC_NORMAL;
        int  is_break = (sc & 0x80) != 0;
        uint8_t low7  = sc & 0x7F;

        if (low7 == KC_LSHIFT) return;   /* PrintScreen fake-shift padding */

        deliver_kc(KC_EXT(low7), is_break);
        return;
    }

    case DEC_NORMAL:
    default: {
        int  is_break = (sc & 0x80) != 0;
        kc_t kc       = (kc_t)(sc & 0x7F);

        deliver_kc(kc, is_break);
        return;
    }
    }
}

/* ===========================================================================
 * Synthetic key injection -- deterministic in-guest test harness.
 *
 * Builds on keyboard_test_feed() (locked decoder_feed at the same entry the
 * IRQ uses).  Crucially we do NOT call keyboard_test_begin(), so kb_focused
 * is intact and the keys route to the focused task's ring -- i.e. they drive
 * the *live* shell, full decode path and all (modifiers, Alt+Fn / Ctrl+Tab
 * dispatch).  This is how automation types into the guest: keys land in the
 * ring atomically with no host input and no PS/2 timing, so there are no typing
 * races and it runs at full speed headless.
 * ======================================================================== */
void keyboard_inject_key(uint8_t kc, int shift, int ctrl, int alt)
{
    uint8_t k = kc & 0x7F;
    if (ctrl)  keyboard_test_feed(KC_LCTRL);
    if (alt)   keyboard_test_feed(KC_LALT);
    if (shift) keyboard_test_feed(KC_LSHIFT);
    keyboard_test_feed(k);                          /* make  */
    keyboard_test_feed((uint8_t)(k | 0x80));        /* break */
    if (shift) keyboard_test_feed((uint8_t)(KC_LSHIFT | 0x80));
    if (alt)   keyboard_test_feed((uint8_t)(KC_LALT  | 0x80));
    if (ctrl)  keyboard_test_feed((uint8_t)(KC_LCTRL | 0x80));
}

/* Printable char -> (keycode, needs-shift) by reversing the ASCII tables. */
static int char_to_kc(char c, uint8_t *kc, int *shift)
{
    for (unsigned i = 0; i < sizeof(kc_ascii_lower); i++)
        if (kc_ascii_lower[i] == (unsigned char)c) { *kc=(uint8_t)i; *shift=0; return 1; }
    for (unsigned i = 0; i < sizeof(kc_ascii_upper); i++)
        if (kc_ascii_upper[i] == (unsigned char)c) { *kc=(uint8_t)i; *shift=1; return 1; }
    return 0;
}

void keyboard_inject_text(const char *s)
{
    for (; *s; s++) {
        uint8_t kc; int shift;
        if (char_to_kc(*s, &kc, &shift))
            keyboard_inject_key(kc, shift, 0, 0);
    }
}

/* keyboard_test_driver -- in-guest scripted keyboard scenarios, spawned on a
 * normal boot when `kbtest` is on the cmdline.  Drives the live shell by
 * injecting keys and emits KBTEST markers to serial; the host asserts on the
 * shell output between markers (deterministic, no host input).  This is the
 * canonical harness for paths where the keystroke itself is under test. */
void keyboard_test_driver(void)
{
    while (!ktest_bg_done)
        task_yield();
    ksleep(80);                 /* let sh.elf reach its first prompt */

    Serial_WriteString("KBTEST: start\n");
    int pass = 1;

    /* 1: type a command -> shell runs it -> output reaches serial.  Proves
     *    inject -> decode -> ring -> shell -> exec -> serial end to end. */
    keyboard_inject_text("verbose on\n");   /* mirror shell output to serial */
    ksleep(80);
    keyboard_inject_text("echo KBINJECT_OK\n");
    ksleep(150);

    /* 1b: Ctrl-C force-kills a blocking child and the shell recovers.  Start
     *     `cat` (no args -> reads stdin, blocks), send Ctrl-C to kill it,
     *     then prove the prompt is alive by running another command.  The
     *     KBTEST_CTRLC_OK marker only reaches serial if the shell survived
     *     the Ctrl-C -- the host greps for it (covers the Ctrl-C-kills-child
     *     and Ctrl-C-recovers paths). */
    keyboard_inject_text("cat\n");
    ksleep(150);
    keyboard_inject_key(KC_C, 0, 1, 0);     /* Ctrl-C -> SIGINT / kill child */
    ksleep(150);
    keyboard_inject_text("echo KBTEST_CTRLC_OK\n");
    ksleep(150);

    /* 2: makmux + Alt-Tab / Alt-Shift-Tab VT cycling.  makmux is tmux-style:
     *    it opens exactly ONE shell (VT1) at startup, so prove the on-demand
     *    route first -- Alt+T (SYS_VT_OPEN_REQUEST) must grow a second tab --
     *    then assert cycling on in-kernel state (vtty_active).  No
     *    serial-scrape needed. */
    keyboard_inject_text("makmux\n");
    ksleep(400);                /* let makmux fork the first shell + take focus */
    if (vtty_count() == 1) {
        Serial_WriteString("KBTEST: makmux-default-1 PASS\n");
    } else {
        Serial_WriteString("KBTEST: makmux-default-1 FAIL\n");
        pass = 0;
    }
    keyboard_inject_key(KC_T, 0, 0, 1);     /* Alt+T -> open a second tab */
    ksleep(300);                /* makmux drains the open request + forks VT2 */
    if (vtty_count() > 1) {
        Serial_WriteString("KBTEST: alt-t-newtab PASS\n");
    } else {
        Serial_WriteString("KBTEST: alt-t-newtab FAIL\n");
        pass = 0;
    }
    if (vtty_count() > 1) {
        int a0 = vtty_active();
        keyboard_inject_key(KC_TAB, 0, 0, 1);   /* Alt+Tab       -> forward  */
        ksleep(40);
        int a1 = vtty_active();
        keyboard_inject_key(KC_TAB, 1, 0, 1);   /* Alt+Shift+Tab -> backward */
        ksleep(40);
        int a2 = vtty_active();
        if (a1 != a0 && a2 == a0) {
            Serial_WriteString("KBTEST: alt-tab PASS\n");
        } else {
            Serial_WriteString("KBTEST: alt-tab FAIL\n");
            pass = 0;
        }

        /* 3: Ctrl+Alt+F5 surfaces the root text console even while makmux
         *    owns the visible VT set; Alt+F1 returns to the first makmux VT
         *    so the rest of the test continues in the app-tab environment. */
        keyboard_inject_key(KC_F5, 0, 1, 1);   /* Ctrl+Alt+F5 -> mak.sh0 */
        ksleep(80);
        if (vtty_root_text_active()) {
            Serial_WriteString("KBTEST: root-f5 PASS\n");
        } else {
            Serial_WriteString("KBTEST: root-f5 FAIL\n");
            pass = 0;
        }
        keyboard_inject_key(KC_F1, 0, 0, 1);   /* Alt+F1 -> makmux VT 1 */
        ksleep(80);
        if (!vtty_root_text_active() && vtty_active() == 0) {
            Serial_WriteString("KBTEST: vt-f1 PASS\n");
        } else {
            Serial_WriteString("KBTEST: vt-f1 FAIL\n");
            pass = 0;
        }

        /* 4: app-tab routing.  Type a fullscreen app in a makmux VT shell ->
         *    it should open in its own named tab (not replace the shell). */
        keyboard_inject_text("maktop\n");
        ksleep(300);            /* sh.elf routes -> kernel queue -> makmux spawns */
        if (vtty_find_name("maktop") >= 0) {
            Serial_WriteString("KBTEST: app-tab PASS\n");
        } else {
            Serial_WriteString("KBTEST: app-tab FAIL\n");
            pass = 0;
        }

        /* 5: close every tab -> makmux exits -> focus + screen return to
         *    mak.sh0 (the root console).  Asserts vtty_count() drops to 0. */
        keyboard_inject_text("q");          /* quit maktop (q/Esc/F10) */
        ksleep(150);
        for (int e = 0; e < 5; e++) {       /* exit the open VT shells (VT1/VT2) */
            keyboard_inject_text("exit\n");
            ksleep(120);
        }
        ksleep(150);
        if (vtty_count() == 0) {
            Serial_WriteString("KBTEST: exit-restore PASS\n");
        } else {
            Serial_WriteString("KBTEST: exit-restore FAIL\n");
            pass = 0;
        }
    } else {
        Serial_WriteString("KBTEST: alt-tab FAIL (makmux spawned no VTs)\n");
        pass = 0;
    }

    Serial_WriteString(pass ? "KBTEST: ALL PASS\n" : "KBTEST: FAIL\n");
    Serial_WriteString("KBTEST: done\n");
    for (;;)
        task_yield();
}

/*
 * keyboard_irq_handler - IRQ1 service routine.
 *
 * Drains up to 16 bytes from the controller per IRQ. The status register is
 * checked first; if OBF is clear we stop early (the controller has nothing
 * left to give us). If AUXB is set the byte came from the mouse port -- we
 * still read it from PS2_DATA_PORT to ack it, but never feed it to the
 * decoder. The 16-byte cap prevents a runaway controller from livelocking
 * the kernel.
 *
 * SMP: kb_io_lock serialises the controller drain so a future second CPU
 * cannot interleave reads on 0x60 and produce a torn scancode stream. The
 * lock is irq-safe; on UP the spin path is never taken.
 */
/*
 * keyboard_feed_scancode - push one raw set-1 byte into the decoder.
 *
 * The public entry the i8042 controller router (i8042.c) calls for every
 * non-AUX byte it drains.  Holds kb_io_lock so the decoder state machine -- also
 * touched by the test-injection path (keyboard_test_feed) -- is mutated
 * atomically with respect to the rest of the keyboard pipeline.
 */
void keyboard_feed_scancode(uint8_t sc)
{
    uint32_t flags = kb_spin_lock_irqsave(&kb_io_lock);
    decoder_feed(sc);
    kb_spin_unlock_irqrestore(&kb_io_lock, flags);
}

/*
 * keyboard_irq_handler - IRQ1 service routine.
 *
 * IRQ1 (keyboard) and the mouse's IRQ12 both funnel into i8042_service(), the
 * shared controller router: it drains the 8042 output buffer and dispatches
 * each byte to the keyboard decoder or the mouse by its AUXB status bit, so a
 * byte is never left stuck in the buffer regardless of which line fired.
 */
static void keyboard_irq_handler(registers_t *regs)
{
    (void)regs;
    i8042_service();
}

/* ===========================================================================
 * Public API
 * ======================================================================== */

/*
 * keyboard_init - register the IRQ1 handler and drain any leftover bytes.
 *
 * Some controllers (or QEMU resets) leave a stray byte in the output buffer
 * before our handler is wired up; reading and discarding it ensures we
 * start with a clean slate and won't fire a spurious key on first IRQ.
 *
 * Boot-time LED state:
 *   The PS/2 keyboard owns its indicator LEDs and the host has no command
 *   to query their current state.  Conventionally the BIOS keeps the
 *   Caps/Num/Scroll Lock state in the BIOS Data Area byte 0x417 (a region
 *   that survives the transition to protected mode -- GRUB / Multiboot 2
 *   don't touch low memory below 0x500).  We probe that byte to seed
 *   mod_caps and friends, then send a single 0xED command so the LEDs
 *   reflect what we believe the state to be.
 *
 *   The BDA bits at 0x417 are:
 *     0x40 Caps Lock active, 0x20 Num Lock active, 0x10 Scroll Lock active
 *   (See IBM/Intel BIOS reference; same layout on every PC since the AT.)
 */
void keyboard_init(void)
{
    for (int i = 0; i < 16; i++) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if (!(status & PS2_STAT_OBF)) break;
        (void)inb(PS2_DATA_PORT);
    }

    /* Seed lock state from the BDA so we don't fight the BIOS on boot. */
    volatile uint8_t *bda_kb_flags = (uint8_t *)0x417;
    uint8_t flags  = *bda_kb_flags;
    mod_caps       = (flags & 0x40) ? 1 : 0;
    s_caps_on      = mod_caps;
    s_num_on       = (flags & 0x20) ? 1 : 0;
    s_scroll_on    = (flags & 0x10) ? 1 : 0;

    /* Hook the IRQ *before* sending the LED command.  Each 0xED/<bitmap>
     * byte we write causes the keyboard to reply with 0xFA (ACK).  If we
     * register the handler after, those ACK bytes land in the controller's
     * 1-byte OBF before anyone reads them, leaving the IRQ 1 line stuck
     * asserted with no edge to retrigger.  The PIC is edge-triggered
     * (pic0.elcr=0), so no future key press can wake the CPU until
     * something reads 0x60 and clears OBF -- which never happens because
     * the IRQ never fires.  Result: keyboard appears dead at boot.
     *
     * Registering first lets the handler drain each ACK as it arrives.
     * The post-sync drain loop is a belt-and-braces guard against the
     * very small window where an IRQ could land between handler
     * registration and our drain, leaving OBF still set with no edge. */
    register_interrupt_handler(IRQ1, keyboard_irq_handler);

    kb_sync_leds();

    /* Drain any ACK bytes (and any stray scancodes) that arrived during
     * LED sync; this guarantees OBF is clear by the time we return. */
    for (int i = 0; i < 16; i++) {
        uint8_t status = inb(PS2_STATUS_PORT);
        if (!(status & PS2_STAT_OBF)) break;
        (void)inb(PS2_DATA_PORT);
    }
}

/*
 * keyboard_set_focus - direct-assign keyboard focus to t (used by
 * vtty_switch and shell_cmd_apps for explicit focus transitions). Passing
 * NULL means "no focused task; route to the global ring".
 */
void keyboard_set_focus(task_t *t)
{
    __atomic_store_n(&kb_focused, t, __ATOMIC_RELEASE);
    kb_restore_mode_for_task(t);
}

/*
 * slot_for_current - resolve (and lazily register) the calling task's slot.
 * Returns -1 before tasking_init or if the slot pool is exhausted, in which
 * case the caller falls back to the global ring buffer.
 */
static int slot_for_current(void)
{
    task_t *me = task_current();
    if (!me) return -1;
    int s = slot_lookup(me);
    if (s >= 0) return s;
    return slot_register(me);
}

/*
 * keyboard_poll - non-blocking single-byte read. Returns 0 ('\0') if no
 * input is queued. Used by the shell at boot to drain stale input before
 * displaying the prompt, and by the exec wait loop to let SIGINT preempt
 * the busy-wait without blocking on input.
 */
unsigned char keyboard_poll(void)
{
    /* Mirror keyboard_getchar: apps using O_NONBLOCK stdin (maktop, clock)
     * never hit the blocking path, so without this drain a vtty_switch
     * deferred from IRQ never lands and the status bar / FB stay stale
     * until something else calls keyboard_getchar. */
    vtty_drain_pending();

    int s = slot_for_current();
    if (s >= 0) {
        kb_slot_t *slot = &kb_slots[s];
        if (slot_empty_v(slot)) return 0;
        return slot_pop(slot);
    }
    if (buf_count_v() == 0) return 0;
    return buf_pop();
}

int keyboard_has_input(void)
{
    vtty_drain_pending();
    int s = slot_for_current();
    return s >= 0 ? !slot_empty_v(&kb_slots[s]) : buf_count_v() != 0;
}

/*
 * keyboard_send_to - inject one byte directly into t's input ring.
 *
 * Used by vtty_switch to deliver KEY_FOCUS_GAIN to the newly-focused task,
 * and could be used for synthetic input in tests. Lazily registers t if
 * needed. Safe to call from task or IRQ context (slot_register and
 * slot_push are both irq-safe).
 */
void keyboard_send_to(task_t *t, unsigned char c)
{
    if (!t) return;
    int s = slot_register(t);
    if (s >= 0) slot_push(&kb_slots[s], c);
}

/*
 * keyboard_getchar - blocking single-byte read for the calling task.
 *
 * Cooperatively yields the CPU while waiting (task_yield) and emits a PAUSE
 * so we don't burn power in the spin. Returns the next cooked byte from the
 * task's slot ring, or from the global fallback ring if the task has no
 * registered slot (e.g. before tasking is up, or if the slot pool is full).
 */
/* ===========================================================================
 * Test hooks
 *
 * Used by the in-kernel ktest harness (ktest.c::test_keyboard) to drive the
 * decoder synchronously and read back routed bytes. Not exposed by any public
 * API caller; the entry points exist in keyboard.h so ktest.c can link.
 *
 * keyboard_test_begin saves and clears kb_focused so kb_route falls back to
 * the global fallback ring, then resets decoder + modifier state so each test
 * starts from a clean slate. keyboard_test_end restores focus.
 * ======================================================================== */

/* Set while a ktest is feeding scancodes; kb_route reads it via acquire load
 * and bypasses focus routing in favour of the global ring. Volatile + atomic
 * because the IRQ handler reads it from a context concurrent with the test. */
volatile int kb_test_active = 0;

void keyboard_test_reset(void)
{
    uint32_t flags = kb_spin_lock_irqsave(&kb_io_lock);
    dec_state = DEC_NORMAL;
    mod_shift = mod_ctrl = mod_alt = mod_caps = 0;
    mod_lshift = mod_rshift = 0;
    mod_lctrl  = mod_rctrl  = 0;
    mod_lalt   = mod_ralt   = 0;
    kb_buf_head = kb_buf_tail = 0;
    for (int i = 0; i < 256; i++) s_modkey_held[i] = 0;
    kb_spin_unlock_irqrestore(&kb_io_lock, flags);
}

/* keyboard_test_begin / _end set/clear kb_test_active with release/acquire
 * semantics so the IRQ-side load in kb_route observes the flip cleanly.
 *
 * We deliberately do NOT touch kb_focused: the live shell task may register
 * itself as focused while the test runs, and clobbering kb_focused on
 * test_end would strand the shell waiting on a ring that kb_route is no
 * longer delivering to. Routing the test's output to the global ring via
 * kb_test_active sidesteps this entirely. */
void keyboard_test_begin(void)
{
    keyboard_test_reset();
    __atomic_store_n(&kb_test_active, 1, __ATOMIC_RELEASE);
}

void keyboard_test_end(void)
{
    __atomic_store_n(&kb_test_active, 0, __ATOMIC_RELEASE);
    keyboard_test_reset();
}

void keyboard_test_feed(uint8_t sc)
{
    uint32_t flags = kb_spin_lock_irqsave(&kb_io_lock);
    decoder_feed(sc);
    kb_spin_unlock_irqrestore(&kb_io_lock, flags);
}

int keyboard_test_drain(unsigned char *out)
{
    if (buf_count_v() == 0) return 0;
    unsigned char c = buf_pop();
    if (out) *out = c;
    return 1;
}

uint8_t keyboard_test_leds(void)
{
    return s_leds_last_sent;
}

uint32_t keyboard_test_led_sends(void)
{
    return __atomic_load_n(&s_leds_send_count, __ATOMIC_ACQUIRE);
}

uint32_t keyboard_test_mod_state(void)
{
    uint32_t v = 0;
    v |= (mod_shift  ? 1u : 0) << 0;
    v |= (mod_ctrl   ? 1u : 0) << 1;
    v |= (mod_alt    ? 1u : 0) << 2;
    v |= (mod_caps   ? 1u : 0) << 3;
    v |= (mod_lshift ? 1u : 0) << 4;
    v |= (mod_rshift ? 1u : 0) << 5;
    v |= (mod_lctrl  ? 1u : 0) << 6;
    v |= (mod_rctrl  ? 1u : 0) << 7;
    v |= (mod_lalt   ? 1u : 0) << 8;
    v |= (mod_ralt   ? 1u : 0) << 9;
    return v;
}

/* Service a pending Ctrl-Alt-Del in the active root text session's context.
 * The flag is cleared *before* calling cad_menu so its own key reads don't
 * re-enter here.  Ctrl-Alt-Del sets the flag from the IRQ but pushes no key,
 * so this MUST be polled inside the blocking read loops below -- a shell
 * parked in keyboard_getchar waiting for input would otherwise never notice
 * (the entry check alone fired only if getchar was re-entered after a later
 * keypress).  No-op outside the root text session (e.g. under the GUI). */
static void kb_service_cad(void)
{
    if (__atomic_load_n(&kb_cad_pending, __ATOMIC_ACQUIRE) && vtty_root_text_active()) {
        __atomic_store_n(&kb_cad_pending, 0, __ATOMIC_RELEASE);
        cad_menu();
    }
}

/* Atomically test-and-clear the pending Ctrl-Alt-Del flag.  The GUI display
 * server polls this each frame (via SYS_CAD_PENDING) to open its power menu --
 * the text path (kb_service_cad) only fires when a root text session is active,
 * so under the GUI the flag is the WM's to consume.  Returns 1 if it was set. */
int kb_take_cad_pending(void)
{
    return __atomic_exchange_n(&kb_cad_pending, 0, __ATOMIC_ACQ_REL) ? 1 : 0;
}

void keyboard_idle(void)
{
    vesa_tty_caret_blink_tick(timer_get_ticks());
    vtty_drain_pending();
    kb_service_cad();
}

unsigned char keyboard_getchar(void)
{
    /* Apply any pending vtty_switch repaint deferred from IRQ context.
     * Cheap when nothing is pending; the cost only lands here, in task
     * context, so the keyboard IRQ stays short. */
    vtty_drain_pending();
    kb_service_cad();

    int s = slot_for_current();
    if (s >= 0) {
        kb_slot_t *slot = &kb_slots[s];
        while (slot_empty_v(slot)) {
            vesa_tty_caret_blink_tick(timer_get_ticks());
            task_yield();
            vtty_drain_pending();
            kb_service_cad();
            asm volatile("pause");
        }
        return slot_pop(slot);
    }
    while (buf_count_v() == 0) {
        vesa_tty_caret_blink_tick(timer_get_ticks());
        task_yield();
        vtty_drain_pending();
        kb_service_cad();
        asm volatile("pause");
    }
    return buf_pop();
}
