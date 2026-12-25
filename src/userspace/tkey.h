#ifndef _TKEY_H
#define _TKEY_H

/*
 * tkey.h -- wait for one key from the terminal: a byte or a KEY_* value, or -1
 * once the terminal has closed.
 */
#include "syscall.h"

static int tkey_get(void)
{
    int c = sys_getkey();
    return c < 0 ? -1 : c;
}

#endif /* _TKEY_H */
