#ifndef _KERNEL_SYSCALL_LINUX_H
#define _KERNEL_SYSCALL_LINUX_H

#include <stdint.h>
#include <kernel/isr.h>

/* Handle a call syscall.c doesn't know.  Returns the result, a negative errno,
 * or -ENOSYS. */
long syscall_linux(registers_t *regs);

/* The socket calls (syscall_socket.c), likewise. */
long syscall_socket(const registers_t *regs);

/* Run another syscall for the same task, leaving `regs` alone.  Not for calls
 * that change the register frame (execve, sigreturn, fork). */
long syscall_again(const registers_t *regs, uint32_t nr, uint32_t a, uint32_t b, uint32_t c);

#endif
