/* microhash.elf - userspace microhash-ng utility (vendor/microhash-ng).
 *
 * Usage:
 *   microhash [string ...]    hash each argument as a UTF-8 string
 *   microhash                 read from stdin, hash the entire input
 *
 * Output: "<16-hex-hash>  <input>" (sha-sum compatible format)
 */
#include "syscall.h"

#include <microhash_ng.h>

typedef unsigned long long u64;
typedef unsigned char  u8;
typedef unsigned long  usize;

/* ---------- output helpers ---------- */

static void write_str(const char *s)
{
    usize n = 0; while (s[n]) n++;
    sys_write(1, s, n);
}

static void write_hex16(u64 h)
{
    static const char hex[] = "0123456789abcdef";
    char buf[17];
    for (int i = 0; i < 16; i++) buf[i] = hex[(h >> (60 - i*4)) & 0xFu];
    buf[16] = '\0';
    write_str(buf);
}

/* ---------- stdin reader ---------- */

static u8 s_buf[65536];
static usize s_buf_len;

static void read_stdin(void)
{
    s_buf_len = 0;
    long n;
    while (s_buf_len < sizeof(s_buf) &&
           (n = sys_read(0, (char *)s_buf + s_buf_len,
                         sizeof(s_buf) - s_buf_len)) > 0)
        s_buf_len += (usize)n;
}

/* ---------- main ---------- */

int main(int argc, char **argv)
{
    if (argc < 2) {
        /* stdin mode */
        read_stdin();
        write_hex16(microhash_ng(s_buf, s_buf_len));
        write_str("  -\n");
    } else {
        for (int i = 1; i < argc; i++) {
            usize len = 0; while (argv[i][len]) len++;
            write_hex16(microhash_ng((u8 *)argv[i], len));
            write_str("  ");
            write_str(argv[i]);
            write_str("\n");
        }
    }
    return 0;
}
