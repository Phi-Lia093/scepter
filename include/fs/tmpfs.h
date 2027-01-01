#ifndef FS_TMPFS_H
#define FS_TMPFS_H
#include "fs/fs.h"

/* =========================================================================
 * tmpfs - an in-memory filesystem.
 *
 * Files and directories live entirely in kernel memory (slab/buddy pages).
 * There is no backing block device; content is lost on unmount/reboot.
 * Registers the "tmpfs" filesystem type; init(1) mounts it at /tmp.
 * ========================================================================= */

/** Register the tmpfs filesystem driver (called at boot). */
void tmpfs_init(void);

/* initramfs support: create an empty ramfs root, return the tmpfs ops table,
 * and populate nodes (all backed by tmpfs). */
int tmpfs_create_root(void **root_out);
fs_ops_t *tmpfs_public_ops(void);
int ramfs_mkdir_p(void *fs_private, const char *path);
int ramfs_add_file(void *fs_private, const char *path, const void *data,
                   size_t size, uint32_t mode);
int ramfs_add_dir(void *fs_private, const char *path);
int ramfs_add_symlink(void *fs_private, const char *path,
                      const char *target, size_t size);
int tmpfs_unmount_public(void *fs_private);

#endif /* FS_TMPFS_H */
