#ifndef _KERNEL_TMPFS_H
#define _KERNEL_TMPFS_H

/*
 * tmpfs.h - in-RAM writable /tmp directory.
 *
 * /tmp is a scratch ramdisk for programs that need a writable filesystem
 * without first having to mkfs+mount a real disk.  Records are heap-backed,
 * created on first write, and a write replaces the whole file.  There is no
 * fixed table; the kernel heap is the limit, with a per-file guard to keep one
 * write from consuming all RAM.
 *
 * Paths passed in are tmpfs-relative and always start with '/': "/" is the
 * mount itself.  A file or directory can only be made in a directory that
 * exists.
 */

#include <kernel/types.h>
#include <kernel/fat32.h>   /* fat32_complete_cb_t */

#define TMPFS_MOUNT      "/tmp"
#define TMPFS_MOUNT_LEN  4

/* Every op takes a namespace id `ns` so several independent tmpfs instances
 * can be mounted at once -- the canonical /tmp is ns 0, and a read-only live
 * root adds writable home overlays (/root, /home/user) as separate namespaces.
 * Entries in different namespaces never alias even when their relative paths
 * match. */

/* Read a tmpfs file into a caller buffer.  Returns 0 on success and
 * stores the byte count in *out_sz; returns -1 if the file does not
 * exist. */
long tmpfs_read(int ns, const char *path, void *buf, uint32_t bufsz, uint32_t *out_sz);

/* Replace the contents of a tmpfs file (creating it on first write).
 * Returns the byte count written, or -1 on bad path / oversize write /
 * OOM.  Unlike logfs_write this overwrites - there is no ring. */
long tmpfs_write(int ns, const char *path, const void *buf, uint32_t len);

/* 1 if the path is an existing file, else 0. */
int  tmpfs_file_exists(int ns, const char *path);

/* 1 if the path is an existing directory, else 0. */
int  tmpfs_is_dir(int ns, const char *path);

/* List a directory to the terminal. */
int  tmpfs_ls(int ns, const char *path);

/* The entries of a directory that start with `prefix`; -1 if it is not one. */
int  tmpfs_complete(int ns, const char *dir, const char *prefix,
                    fat32_complete_cb_t cb, void *ctx);

/* The size of a file, or -1 if there is none. */
long tmpfs_size(int ns, const char *path);

/* Remove a file, or an empty directory.  0 on success, else -1. */
int  tmpfs_delete(int ns, const char *path);
int  tmpfs_rmdir(int ns, const char *path);

/* Rename a file, replacing any file already there, or a directory with all that
 * is in it.  0 on success, else -1. */
int  tmpfs_rename(int ns, const char *from, const char *to);

/* 0 on success, -1 if the path exists or its parent does not. */
int  tmpfs_mkdir(int ns, const char *path);

#endif /* _KERNEL_TMPFS_H */
