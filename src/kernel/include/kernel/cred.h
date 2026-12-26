#ifndef _KERNEL_CRED_H
#define _KERNEL_CRED_H

#include <stdint.h>

struct registers;
struct task;

/* The first user in /etc/shadow after root.  The rest follow in file order. */
#define CRED_FIRST_UID 1000u

/* 1 if the calling task may read (or, with `write`, change) the file at the
 * absolute path `abs`.  Always 1 for root. */
int cred_may_access(const char *abs, int write);

/* 0, or a negative errno if the calling task may not make this system call. */
int cred_check_syscall(const struct registers *regs);

/* 1 if the calling task may send `t` a signal. */
int cred_may_signal(const struct task *t);

/* The uid shown as owner of the file at `abs`. */
uint32_t cred_owner(const char *abs);

/* Note the name behind the calling task's new effective uid. */
void cred_set_euid(uint32_t euid);

#endif /* _KERNEL_CRED_H */
