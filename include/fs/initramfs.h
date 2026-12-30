#ifndef FS_INITRAMFS_H
#define FS_INITRAMFS_H

/* Register the "initramfs" filesystem type (gzip-compressed newc cpio). */
void initramfs_init(void);

/* Populate a tmpfs root from the boot-protocol initramfs blob.  Returns 0 on
 * success; *fs_private receives the ramfs root. */
int initramfs_populate(void **fs_private);

#endif /* FS_INITRAMFS_H */
