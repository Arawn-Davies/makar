/* shadow.c - /etc/shadow password database: salted microhash-ng storage.
 *
 * File format (one entry per line):
 *   username:$mhng$<16-hex-salt>$<16-hex-hash>:::::::
 *
 * Salt: PIT ticks + RTC unix time, hashed and hex-encoded.
 * Hash: microhash-ng(salt_hex[16] ++ password), hex-encoded 16 chars.
 *
 * Entries tagged $mh$ (original microhash) are rejected, not migrated: that
 * hash ignored bytes 16-31 of each block, so with the 16-char salt in front
 * every password of 11 chars or fewer produced the same digest.
 *
 * microhash-ng fixes that but is still fast and non-cryptographic, so a leaked
 * shadow file is cheap to brute-force.  See docs/kernel/auth.md.
 *
 * First-boot: if /etc/shadow is missing, shadow_verify("root","") succeeds
 * (no-auth mode) so the login screen stays accessible before any password
 * has been set.  shadow_set_password creates the file on a writable rootfs.
 */

#include <kernel/auth.h>
#include <kernel/heap.h>
#include <kernel/vfs.h>
#include <kernel/random.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

#define SHADOW_PATH  "/etc/shadow"
#define SHADOW_MAX   4096       /* max file size we'll read/write */
#define SHADOW_TAG   "$mhng$"
#define SHADOW_TAG_LEN 6
#define PASSWORD_MAX 256        /* bytes hashed; the prompts cap input below this */

/* A salt is 8 random bytes as 16 hex digits. */
static void generate_salt(char salt_hex[17])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t b[8];
    random_bytes(b, sizeof(b));
    for (int i = 0; i < 8; i++) {
        salt_hex[i * 2]     = hex[b[i] >> 4];
        salt_hex[i * 2 + 1] = hex[b[i] & 15];
    }
    salt_hex[16] = '\0';
}

/* -------------------------------------------------------------------------
 * Hash: microhash-ng(salt_hex[16] ++ password)
 * -------------------------------------------------------------------------*/
static void compute_hash(const char salt_hex[16], const char *password,
                         char hash_hex[17])
{
    /* Concatenate salt hex string + password bytes into one buffer */
    size_t plen = strlen(password);
    if (plen > PASSWORD_MAX) plen = PASSWORD_MAX;
    uint8_t buf[16 + PASSWORD_MAX];
    for (int i = 0; i < 16; i++) buf[i] = (uint8_t)salt_hex[i];
    for (size_t i = 0; i < plen; i++) buf[16 + i] = (uint8_t)password[i];
    microhash_ng_hex16(buf, 16 + plen, hash_hex);
}

/* -------------------------------------------------------------------------
 * Read /etc/shadow and find the entry for `username'.
 * Returns 1 if found, 0 if not found, -1 on I/O error.
 * On success, fills salt[17] and stored_hash[17].
 * -------------------------------------------------------------------------*/
static int shadow_find(const char *username, char salt[17], char stored[17])
{
    static char fbuf[SHADOW_MAX];
    uint32_t sz = 0;

    if (vfs_read_system_file(SHADOW_PATH, fbuf, sizeof(fbuf) - 1, &sz) != 0)
        return -1;
    fbuf[sz] = '\0';

    size_t ulen = strlen(username);
    char *line = fbuf;
    while (*line) {
        char *end = line;
        while (*end && *end != '\n') end++;
        char saved = *end;
        *end = '\0';

        /* Match: "username:$mhng$<salt16>$<hash16>:::::::..." */
        if (strncmp(line, username, ulen) == 0 && line[ulen] == ':') {
            char *p = line + ulen + 1;
            if (strncmp(p, SHADOW_TAG, SHADOW_TAG_LEN) == 0) {
                p += SHADOW_TAG_LEN;
                for (int i = 0; i < 16; i++) salt[i] = p[i];
                salt[16] = '\0';
                p += 16;
                if (*p == '$') {
                    p++;
                    for (int i = 0; i < 16; i++) stored[i] = p[i];
                    stored[16] = '\0';
                    *end = saved;
                    return 1;
                }
            }
        }

        *end = saved;
        line = (*end == '\n') ? end + 1 : end;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------*/

int shadow_user_exists(const char *username)
{
    char salt[17], stored[17];
    return shadow_find(username, salt, stored) == 1 ? 1 : 0;
}

/* Letters, digits and "_.-", not starting with a dot or dash: the name becomes a
 * directory in /home and a field in /etc/passwd. */
static int name_ok(const char *s, size_t n)
{
    if (n == 0 || n > SHADOW_NAME_MAX || s[0] == '.' || s[0] == '-')
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
            return 0;
    }
    return 1;
}

int shadow_user_at(int index, char name[SHADOW_NAME_MAX + 1])
{
    int found = 0;
    uint32_t sz = 0;
    char *buf = (char *)kmalloc(SHADOW_MAX);
    if (!buf || vfs_read_system_file(SHADOW_PATH, buf, SHADOW_MAX - 1, &sz) != 0) {
        kfree(buf);
        return 0;
    }
    buf[sz] = '\0';
    for (char *line = buf; *line && !found; ) {
        size_t n = 0;
        while (line[n] && line[n] != ':' && line[n] != '\n') n++;
        if (line[n] == ':' && name_ok(line, n) &&
            !(n == 4 && strncmp(line, "root", 4) == 0) && index-- == 0) {
            memcpy(name, line, n);
            name[n] = '\0';
            found = 1;
        }
        while (*line && *line != '\n') line++;
        if (*line) line++;
    }
    kfree(buf);
    return found;
}

int shadow_verify(const char *username, const char *password)
{
    char salt[17], stored[17];
    int rc = shadow_find(username, salt, stored);

    if (rc < 0) {
        /* No shadow file: first-boot / no-auth mode.  Only accept root
         * with an empty password so the system stays locked on real use. */
        if (strcmp(username, "root") == 0 && password[0] == '\0')
            return 0;
        return -1;
    }
    if (rc == 0)
        return -1;   /* user not found */

    char computed[17];
    compute_hash(salt, password, computed);
    return (strncmp(computed, stored, 16) == 0) ? 0 : -1;
}

size_t shadow_format_entry(const char *username, const char *password,
                           char out[SHADOW_ENTRY_MAX])
{
    size_t ulen = strlen(username);
    if (ulen == 0 || ulen > 64) return 0;

    char salt[17], hash[17];
    generate_salt(salt);
    compute_hash(salt, password, hash);

    size_t pos = 0;
    for (size_t i = 0; i < ulen; i++) out[pos++] = username[i];
    out[pos++] = ':';
    for (const char *t = SHADOW_TAG; *t; t++) out[pos++] = *t;
    for (int i = 0; i < 16; i++) out[pos++] = salt[i];
    out[pos++] = '$';
    for (int i = 0; i < 16; i++) out[pos++] = hash[i];
    /* Remaining fields are empty (passwd/shadow compat padding) */
    for (const char *t = ":::::::\n"; *t; t++) out[pos++] = *t;
    out[pos] = '\0';
    return pos;
}

size_t shadow_put_entry(const char *file, const char *username, const char *entry,
                        char *out, size_t outsz)
{
    size_t ulen = strlen(username), elen = strlen(entry), o = 0;
    int placed = 0;

    for (const char *line = file; *line; ) {
        const char *end = line;
        while (*end && *end != '\n') end++;
        size_t len = (size_t)(end - line);
        if (strncmp(line, username, ulen) == 0 && line[ulen] == ':') {
            line = entry;
            len  = placed ? 0 : elen;
            placed = 1;
        } else {
            len += *end == '\n';
        }
        if (o + len >= outsz)
            return 0;                   /* rather than drop somebody's entry */
        memcpy(out + o, line, len);
        o += len;
        line = *end ? end + 1 : end;
    }
    if (!placed) {
        if (o + elen + 1 >= outsz)
            return 0;
        if (o && out[o - 1] != '\n')
            out[o++] = '\n';
        memcpy(out + o, entry, elen);
        o += elen;
    }
    out[o] = '\0';
    return o;
}

int shadow_set_password(const char *username, const char *password)
{
    char entry[SHADOW_ENTRY_MAX];
    size_t pos = shadow_format_entry(username, password, entry);
    if (pos == 0) return -1;

    /* Read existing file, put the new entry in, write it back. */
    static char fbuf[SHADOW_MAX];
    uint32_t sz = 0;
    int exists = (vfs_read_system_file(SHADOW_PATH, fbuf, sizeof(fbuf) - 1, &sz) == 0);
    if (exists) fbuf[sz] = '\0'; else { fbuf[0] = '\0'; sz = 0; }

    static char outbuf[SHADOW_MAX];
    size_t outpos = shadow_put_entry(fbuf, username, entry, outbuf, sizeof(outbuf));
    if (!outpos) return -1;
    return vfs_write_file(SHADOW_PATH, outbuf, (uint32_t)outpos);
}
