/* crypt() for Makar's /etc/shadow ("$mhng$<salt>$<hash>", docs/kernel/auth.md),
 * linked into sshd in place of musl's.  Must agree with shadow_verify() in the
 * kernel's auth/shadow.c. */

#include <string.h>
#include <crypt.h>
#include "microhash_ng.h"

#define TAG      "$mhng$"
#define TAG_LEN  6
#define HEX_LEN  16
#define PASS_MAX 256

char *crypt(const char *password, const char *setting)
{
    static char out[TAG_LEN + HEX_LEN + 1 + HEX_LEN + 1];
    unsigned char buf[HEX_LEN + PASS_MAX];
    size_t len = strlen(password);

    if (strncmp(setting, TAG, TAG_LEN) != 0 || strlen(setting) < TAG_LEN + HEX_LEN + 1 ||
        setting[TAG_LEN + HEX_LEN] != '$')
        return NULL;                            /* a locked account, or an old hash */

    if (len > PASS_MAX)
        len = PASS_MAX;
    memcpy(buf, setting + TAG_LEN, HEX_LEN);
    memcpy(buf + HEX_LEN, password, len);
    unsigned long long h = microhash_ng(buf, HEX_LEN + len);
    explicit_bzero(buf, sizeof(buf));

    memcpy(out, setting, TAG_LEN + HEX_LEN + 1);
    for (int i = 0; i < HEX_LEN; i++)
        out[TAG_LEN + HEX_LEN + 1 + i] = "0123456789abcdef"[(h >> (60 - 4 * i)) & 15];
    out[sizeof(out) - 1] = '\0';
    return out;
}
