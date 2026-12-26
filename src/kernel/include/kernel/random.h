#ifndef _KERNEL_RANDOM_H
#define _KERNEL_RANDOM_H

#include <stdint.h>

/*
 * random.h - the kernel's cryptographic random source.  Backs getrandom(2),
 * /dev/random, /dev/urandom, AT_RANDOM, password salts and TCP/DNS numbers.
 */

/* Seed the generator.  Call once the timer runs and before anything draws. */
void random_init(void);

/* Mix an event (scancode, packet, IRQ number) and the moment it happened into
 * the entropy pool.  Cheap and safe from IRQ context. */
void random_stir(uint32_t value);

void     random_bytes(void *buf, uint32_t len);
uint32_t random_u32(void);

#endif
