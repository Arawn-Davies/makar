/*
 * random.c - cryptographic random numbers.  See kernel/random.h.
 *
 * The generator is BearSSL's HMAC-DRBG (NIST SP 800-90A, SHA-256).  Interrupts
 * collect timestamps in a pool; every draw first folds in whatever has arrived.
 * The boot seed takes RDSEED/RDRAND where the CPU has them, plus timing jitter,
 * which is all an older CPU can offer.
 */
#include <kernel/random.h>
#include <kernel/rtc.h>
#include <kernel/serial.h>
#include <kernel/task.h>
#include <kernel/timer.h>
#include <string.h>
#include <bearssl.h>

#define POOL_WORDS     64u
#define JITTER_SAMPLES 4096u
#define DRAW_CHUNK     256u     /* bytes generated per unpreemptible stretch */

static volatile uint32_t s_pool[POOL_WORDS];
static volatile uint32_t s_stirs;
static uint32_t s_folded;
static br_hmac_drbg_context s_drbg;
static int s_ready, s_has_tsc, s_has_rdrand, s_has_rdseed;

static void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                             : "0"(leaf), "2"(0));
}

static uint32_t tsc_low(void)
{
    uint32_t lo, hi;
    if (!s_has_tsc)
        return timer_get_ticks();
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return lo;
}

/* One word from RDSEED or RDRAND (given as bytes: older assemblers lack them).
 * Returns 0 if the unit had nothing ready. */
static int hw_word(uint32_t *out)
{
    uint8_t ok = 0;
    uint32_t v = 0;
    for (int i = 0; i < 16 && !ok; i++) {
        if (s_has_rdseed)
            __asm__ volatile(".byte 0x0f, 0xc7, 0xf8; setc %1" : "=a"(v), "=q"(ok) :: "cc");
        else
            __asm__ volatile(".byte 0x0f, 0xc7, 0xf0; setc %1" : "=a"(v), "=q"(ok) :: "cc");
    }
    *out = v;
    return ok;
}

void random_stir(uint32_t value)
{
    uint32_t i = s_stirs++ % POOL_WORDS;
    uint32_t w = s_pool[i];
    s_pool[i] = ((w << 7) | (w >> 25)) ^ tsc_low() ^ (value * 0x9E3779B1u);
}

void random_init(void)
{
    static uint32_t samples[JITTER_SAMPLES];
    static volatile uint8_t walk[8192];
    uint32_t a, b, c, d, max;

    cpuid(0, &max, &b, &c, &d);
    cpuid(1, &a, &b, &c, &d);
    s_has_tsc    = (d >> 4) & 1;
    s_has_rdrand = (c >> 30) & 1;
    if (max >= 7) {
        cpuid(7, &a, &b, &c, &d);
        s_has_rdseed = (b >> 18) & 1;
    }

    br_hmac_drbg_init(&s_drbg, &br_sha256_vtable, "makar", 5);

    /* How long a walk through memory takes varies with cache, interrupt and
     * bus timing, or with the host's scheduling under a hypervisor. */
    uint32_t idx = 0;
    for (uint32_t i = 0; i < JITTER_SAMPLES; i++) {
        for (int k = 0; k < 16; k++) {
            idx = (idx * 1103515245u + 12345u + walk[idx]) % sizeof(walk);
            walk[idx]++;
        }
        samples[i] = tsc_low();
    }
    br_hmac_drbg_update(&s_drbg, samples, sizeof(samples));

    uint32_t extra[20];
    memset(extra, 0, sizeof(extra));
    rtc_unix_time(&extra[0]);
    extra[1] = timer_get_ticks();
    int hw = 0;
    if (s_has_rdrand || s_has_rdseed)
        for (int i = 2; i < 18; i++)
            hw += hw_word(&extra[i]);
    br_hmac_drbg_update(&s_drbg, extra, sizeof(extra));
    memset(samples, 0, sizeof(samples));
    memset(extra, 0, sizeof(extra));
    s_ready = 1;

    Serial_WriteString("[random] seeded from ");
    Serial_WriteString(hw == 16 ? (s_has_rdseed ? "RDSEED, " : "RDRAND, ") : "");
    Serial_WriteString("timing jitter\n");
}

void random_bytes(void *buf, uint32_t len)
{
    uint8_t *p = (uint8_t *)buf;
    if (!s_ready)
        random_init();
    while (len) {
        uint32_t n = len < DRAW_CHUNK ? len : DRAW_CHUNK;
        uint8_t  tmp[DRAW_CHUNK];

        preempt_disable();
        uint32_t stirs = s_stirs;
        if (stirs != s_folded) {
            uint32_t snap[POOL_WORDS + 1];
            for (uint32_t i = 0; i < POOL_WORDS; i++) snap[i] = s_pool[i];
            snap[POOL_WORDS] = tsc_low();
            br_hmac_drbg_update(&s_drbg, snap, sizeof(snap));
            s_folded = stirs;
        }
        br_hmac_drbg_generate(&s_drbg, tmp, n);
        preempt_enable();

        memcpy(p, tmp, n);      /* may fault in a user page; not under the lock */
        memset(tmp, 0, sizeof(tmp));
        p += n;
        len -= n;
    }
}

uint32_t random_u32(void)
{
    uint32_t v;
    random_bytes(&v, sizeof(v));
    return v;
}
