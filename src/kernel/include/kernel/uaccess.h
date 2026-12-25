#ifndef _KERNEL_UACCESS_H
#define _KERNEL_UACCESS_H

#include <stdint.h>

struct registers;

/*
 * uaccess.h - validation of pointers passed in from ring 3.
 *
 * Syscall handlers dereference user pointers directly (the caller's page
 * directory is loaded).  An unchecked pointer would let a program read or
 * overwrite the kernel, or panic it with an unmapped address, so every pointer
 * argument is checked before its handler runs.
 */

/* True if the current task may read (or, with `write`, modify) all of
 * [addr, addr+len).  Reserved-but-untouched brk/mmap pages count: the fault
 * handler fills them in on access. */
int uaccess_ok(uint32_t addr, uint32_t len, int write);

/* True if `addr` is a readable NUL-terminated string of bounded length. */
int uaccess_str_ok(uint32_t addr);

/* Check every pointer argument of the syscall in `regs` against the table in
 * uaccess.c.  Returns 0, or -EFAULT.  A new syscall that takes a pointer needs
 * an entry there. */
int uaccess_check_syscall(const struct registers *regs);

#endif
