/*
 * tmpfs.c - synthetic, writable in-RAM directories.  See kernel/tmpfs.h.
 *
 * One list of records, each a file or a directory under its whole path, so a
 * directory's contents are the names that start with its own.  Records and
 * payload buffers are allocated from the kernel heap on demand; later writes
 * overwrite the buffer wholesale (no ring, unlike logfs).
 *
 * Multi-instance: each record carries a namespace id `ns` so several tmpfs
 * mounts can coexist without aliasing.  /tmp is ns 0; a read-only live root
 * adds writable home overlays (/root, /home/user) as separate namespaces, so
 * `/root/.mxrc` and `/tmp/.mxrc` never collide even though their relative
 * paths are identical.
 */

#include <kernel/tmpfs.h>
#include <kernel/tty.h>
#include <kernel/heap.h>
#include <string.h>
#include <stddef.h>

#define TMPFS_NAME_MAX    256   /* the whole path below the mount */
#define TMPFS_FILE_MAX    (16u * 1024u * 1024u)

typedef struct tmpfile {
    int      ns;               /* namespace (mount instance) this entry lives in */
    int      is_dir;
    char     name[TMPFS_NAME_MAX];
    char    *buf;
    uint32_t cap;
    uint32_t len;
    struct tmpfile *next;
} tmpfile_t;

static tmpfile_t *s_files;

/* A record's name is the path without its leading '/'.  NULL for "/" or a
 * malformed path. */
static const char *leaf_name(const char *path)
{
    if (!path || path[0] != '/' || path[1] == '\0') return NULL;
    return path + 1;
}

/* Find an existing file or directory by (namespace, name). */
static tmpfile_t *find(int ns, const char *name)
{
    for (tmpfile_t *f = s_files; f; f = f->next)
        if (f->ns == ns && strcmp(f->name, name) == 0) return f;
    return NULL;
}

/* The part of f's name below directory `dir` ("" is the mount root), or NULL if
 * it is not directly inside. */
static const char *child_of(const tmpfile_t *f, const char *dir)
{
    size_t n = strlen(dir);
    const char *leaf = f->name;
    if (n) {
        if (strncmp(leaf, dir, n) != 0 || leaf[n] != '/') return NULL;
        leaf += n + 1;
    }
    return strchr(leaf, '/') ? NULL : leaf;
}

static int is_dir(int ns, const char *name)
{
    if (!name[0]) return 1;
    tmpfile_t *f = find(ns, name);
    return f && f->is_dir;
}

/* 1 if the directory that `name` would go into exists. */
static int parent_exists(int ns, const char *name)
{
    char dir[TMPFS_NAME_MAX];
    size_t end = 0;
    for (size_t i = 0; name[i] && i < sizeof(dir); i++) {
        dir[i] = name[i];
        if (name[i] == '/') end = i;
    }
    dir[end] = '\0';
    return is_dir(ns, dir);
}

/* Find or lazily create a heap-backed file record by (ns, bare name).
 * Returns NULL if the name is too long, there is no such directory, or the
 * heap allocation fails. */
static tmpfile_t *find_or_create(int ns, const char *name)
{
    tmpfile_t *f = find(ns, name);
    if (f) return f;
    if (strlen(name) >= TMPFS_NAME_MAX || !parent_exists(ns, name)) return NULL;

    f = (tmpfile_t *)kmalloc(sizeof(tmpfile_t));
    if (!f) return NULL;
    f->ns = ns;
    f->is_dir = 0;
    strncpy(f->name, name, TMPFS_NAME_MAX - 1);
    f->name[TMPFS_NAME_MAX - 1] = '\0';
    f->buf  = NULL;
    f->cap  = 0;
    f->len  = 0;
    f->next = s_files;
    s_files = f;
    return f;
}

/* -------------------------------------------------------------------------
 * Public VFS-facing API (paths are tmpfs-relative, leading '/').
 * ---------------------------------------------------------------------- */

long tmpfs_read(int ns, const char *path, void *buf, uint32_t bufsz, uint32_t *out_sz)
{
    const char *name = leaf_name(path);
    tmpfile_t  *f    = name ? find(ns, name) : NULL;
    if (!f || f->is_dir) { if (out_sz) *out_sz = 0; return -1; }

    uint32_t n = (f->len < bufsz) ? f->len : bufsz;
    if (buf && n > 0)
        memcpy(buf, f->buf, n);
    if (out_sz) *out_sz = n;
    return 0;
}

long tmpfs_write(int ns, const char *path, const void *buf, uint32_t len)
{
    const char *name = leaf_name(path);
    if (!name) return -1;
    tmpfile_t *f = find_or_create(ns, name);
    if (!f || f->is_dir) return -1;
    if (len > TMPFS_FILE_MAX) return -1;       /* refuse oversized write */
    if (len > f->cap) {
        char *newbuf = (char *)krealloc(f->buf, len);
        if (!newbuf) return -1;
        f->buf = newbuf;
        f->cap = len;
    }
    if (len > 0 && buf)
        memcpy(f->buf, buf, len);
    f->len = len;
    return (long)len;
}

int tmpfs_file_exists(int ns, const char *path)
{
    const char *name = leaf_name(path);
    tmpfile_t  *f    = name ? find(ns, name) : NULL;
    return f && !f->is_dir;
}

int tmpfs_is_dir(int ns, const char *path)
{
    const char *name = leaf_name(path);
    return is_dir(ns, name ? name : "");
}

int tmpfs_ls(int ns, const char *path)
{
    const char *dir = leaf_name(path);
    if (!dir) dir = "";
    if (!is_dir(ns, dir)) {
        t_writestring("ls: ");
        t_writestring(path);
        t_writestring(find(ns, dir) ? ": Not a directory\n" : ": No such entry\n");
        return -1;
    }
    for (tmpfile_t *f = s_files; f; f = f->next) {
        const char *leaf = f->ns == ns ? child_of(f, dir) : NULL;
        if (!leaf) continue;
        t_writestring(leaf);
        if (f->is_dir) t_putchar('/');
        t_putchar('\n');
    }
    return 0;
}

int tmpfs_complete(int ns, const char *dir, const char *prefix,
                   fat32_complete_cb_t cb, void *ctx)
{
    const char *name = leaf_name(dir);
    if (!name) name = "";
    if (!cb || !is_dir(ns, name)) return -1;
    size_t plen = prefix ? strlen(prefix) : 0;
    for (tmpfile_t *f = s_files; f; f = f->next) {
        const char *leaf = f->ns == ns ? child_of(f, name) : NULL;
        if (leaf && (plen == 0 || strncmp(leaf, prefix, plen) == 0))
            cb(leaf, f->is_dir, ctx);
    }
    return 0;
}

long tmpfs_size(int ns, const char *path)
{
    const char *name = leaf_name(path);
    tmpfile_t  *f    = name ? find(ns, name) : NULL;
    if (!f || f->is_dir) return -1;
    return (long)f->len;
}

int tmpfs_mkdir(int ns, const char *path)
{
    const char *name = leaf_name(path);
    if (!name || find(ns, name)) return -1;
    tmpfile_t *f = find_or_create(ns, name);
    if (!f) return -1;
    f->is_dir = 1;
    return 0;
}

static int remove_entry(int ns, const char *path, int dir)
{
    const char *name = leaf_name(path);
    if (!name) return -1;
    tmpfile_t **link = &s_files;
    while (*link && !((*link)->ns == ns && strcmp((*link)->name, name) == 0))
        link = &(*link)->next;
    tmpfile_t *f = *link;
    if (!f || f->is_dir != dir) return -1;
    if (dir)
        for (tmpfile_t *c = s_files; c; c = c->next)
            if (c->ns == ns && child_of(c, name)) return -1;    /* not empty */
    *link = f->next;
    kfree(f->buf);
    kfree(f);
    return 0;
}

int tmpfs_delete(int ns, const char *path) { return remove_entry(ns, path, 0); }
int tmpfs_rmdir(int ns, const char *path)  { return remove_entry(ns, path, 1); }

int tmpfs_rename(int ns, const char *from, const char *to)
{
    const char *old = leaf_name(from), *new = leaf_name(to);
    tmpfile_t  *f   = old ? find(ns, old) : NULL;
    if (!f || !new || !parent_exists(ns, new)) return -1;
    if (strcmp(old, new) == 0) return 0;

    size_t olen = strlen(old), nlen = strlen(new);
    if (nlen >= TMPFS_NAME_MAX) return -1;
    if (f->is_dir) {
        if (strncmp(new, old, olen) == 0 && new[olen] == '/') return -1;    /* into itself */
        for (tmpfile_t *c = s_files; c; c = c->next)
            if (c->ns == ns && strncmp(c->name, old, olen) == 0 && c->name[olen] == '/' &&
                strlen(c->name) - olen + nlen >= TMPFS_NAME_MAX) return -1;
    }
    if (find(ns, new) && (f->is_dir || remove_entry(ns, to, 0) != 0)) return -1;

    if (f->is_dir)
        for (tmpfile_t *c = s_files; c; c = c->next)
            if (c->ns == ns && strncmp(c->name, old, olen) == 0 && c->name[olen] == '/') {
                memmove(c->name + nlen, c->name + olen, strlen(c->name + olen) + 1);
                memcpy(c->name, new, nlen);
            }
    memcpy(f->name, new, nlen + 1);
    return 0;
}
