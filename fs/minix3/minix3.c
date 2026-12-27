/* ============================================================================
 * Minix v3 Filesystem Driver - VFS Integration
 * ============================================================================ */

#include "fs/minix3.h"
#include "fs/fs.h"
#include "driver/block/block.h"
#include "driver/char/rtc.h"
#include "mm/slab.h"
#include "lib/printk.h"
#include "lib/string.h"

/* Forward declarations (helpers are defined later in this file) */
static int parse_parent_and_name(const char *path, char *parent, char *name);
static int lookup_directory_by_path(minix3_fs_info_t *fs, const char *path,
                                    uint32_t *ino_out,
                                    struct minix3_inode *inode_out);

/* ============================================================================
 * VFS Callback: open
 * ============================================================================ */

static int minix3_vfs_open(void *fs_private, const char *path, int flags,
                           uint32_t mode, void **file_private)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path || !file_private) return -1;
    
    /* Allocate file info structure */
    minix3_file_info_t *file = (minix3_file_info_t *)kalloc(sizeof(minix3_file_info_t));
    if (!file) {
        printk("[minix3] Failed to allocate file info\n");
        return -1;
    }
    
    file->fs = fs;
    file->offset = 0;
    file->dir_pos = 0;
    file->dirty = 0;
    
    /* Parse path - for now we only support simple paths from root */
    const char *filename = path;
    if (filename[0] == '/') filename++;  /* Skip leading slash */
    
    /* Handle root directory specially */
    if (filename[0] == '\0' || strcmp(filename, ".") == 0) {
        file->inode_num = MINIX3_ROOT_INO;
        if (minix3_read_inode(fs, MINIX3_ROOT_INO, &file->inode) < 0) {
            kfree(file);
            return -1;
        }
        *file_private = file;
        return 0;
    }
    
    /* Navigate path components */
    struct minix3_inode dir_inode;
    uint32_t current_ino = MINIX3_ROOT_INO;
    
    if (minix3_read_inode(fs, current_ino, &dir_inode) < 0) {
        kfree(file);
        return -1;
    }
    
    /* Parse path by '/' separators */
    char path_copy[256];
    strncpy(path_copy, filename, sizeof(path_copy) - 1);
    path_copy[sizeof(path_copy) - 1] = '\0';
    
    char *token = path_copy;
    char *next = token;
    
    while (*token) {
        /* Find next '/' or end of string */
        while (*next && *next != '/') next++;
        
        int is_last = (*next == '\0');
        *next = '\0';  /* Temporarily terminate */
        
        /* Skip empty components */
        if (token[0] == '\0') {
            if (!is_last) {
                token = next + 1;
                next = token;
            }
            continue;
        }
        
        /* Lookup component in current directory */
        uint32_t next_ino;
        if (minix3_lookup(fs, &dir_inode, token, &next_ino) < 0) {
            /* Component not found */
            if (is_last && (flags & O_CREAT)) {
                /* Create new file.  The mode comes from open(path, flags,
                 * mode); the umask is applied by the syscall layer. */
                uint16_t perm = (mode & 0777) ? (mode & 0777) : 0644;
                uint16_t mode_bits = MINIX3_S_IFREG | perm;
                
                /* Allocate new inode */
                if (minix3_alloc_inode(fs, mode_bits, &next_ino) < 0) {
                    printk("[minix3] Failed to allocate inode\n");
                    kfree(file);
                    return -1;
                }
                
                /* Add directory entry */
                if (minix3_add_dirent(fs, &dir_inode, token, next_ino) < 0) {
                    printk("[minix3] Failed to add directory entry\n");
                    minix3_free_inode(fs, next_ino);
                    kfree(file);
                    return -1;
                }
                
                /* Write back parent directory inode (size may have changed) */
                if (minix3_write_inode(fs, current_ino, &dir_inode) < 0) {
                    printk("[minix3] Failed to write parent directory inode\n");
                }
                
                /* Sync bitmaps */
                minix3_sync_bitmaps(fs);
                
                /* Now read the newly created file's inode (use different variable) */
                struct minix3_inode new_file_inode;
                if (minix3_read_inode(fs, next_ino, &new_file_inode) < 0) {
                    kfree(file);
                    return -1;
                }
                
                /* Set up file handle with new file */
                file->inode_num = next_ino;
                file->inode = new_file_inode;
                *file_private = file;
                return 0;  /* File created and opened successfully */
            } else {
                /* File not found and O_CREAT not set */
                kfree(file);
                return -1;
            }
        }
        
        current_ino = next_ino;
        
        /* Read the inode for next iteration (or final result) */
        if (minix3_read_inode(fs, current_ino, &dir_inode) < 0) {
            kfree(file);
            return -1;
        }
        
        /* If not last component, must be a directory */
        if (!is_last && !MINIX3_ISDIR(dir_inode.i_mode)) {
            kfree(file);
            return -1;  /* Not a directory */
        }
        
        if (is_last) break;
        
        token = next + 1;
        next = token;
    }
    
    /* Found the target inode */
    file->inode_num = current_ino;
    file->inode = dir_inode;
    
    /* Handle O_TRUNC flag - truncate file to 0 if opened for writing */
    if ((flags & O_TRUNC) && MINIX3_ISREG(file->inode.i_mode)) {
        if (minix3_truncate_file(fs, &file->inode, 0) < 0) {
            kfree(file);
            return -1;
        }
        file->dirty = 1;  /* Mark inode as dirty */
    }
    
    /* Handle O_APPEND - start every write at the end of the file */
    if (flags & O_APPEND)
        file->offset = file->inode.i_size;
    
    *file_private = file;
    return 0;
}

/* ============================================================================
 * VFS Callback: close
 * ============================================================================ */

static int minix3_vfs_close(void *file_private)
{
    if (!file_private) return -1;
    
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    
    /* Write back dirty inode if needed */
    if (file->dirty) {
        if (minix3_write_inode(file->fs, file->inode_num, &file->inode) < 0) {
            printk("[minix3] Failed to write back inode on close\n");
        }
        
        /* Sync bitmaps if dirty */
        if (minix3_sync_bitmaps(file->fs) < 0) {
            printk("[minix3] Failed to sync bitmaps on close\n");
        }
    }
    
    kfree(file);
    return 0;
}

/* ============================================================================
 * VFS Callback: read
 * ============================================================================ */

static int minix3_vfs_read(void *file_private, void *buf, size_t count)
{
    if (!file_private || !buf) return -1;
    
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    
    /* Only regular files can be read */
    if (!MINIX3_ISREG(file->inode.i_mode)) {
        return -1;
    }
    
    /* Read from file at current offset */
    int bytes_read = minix3_read_file(file->fs, &file->inode, 
                                      file->offset, (uint8_t *)buf, count);
    
    if (bytes_read > 0) {
        file->offset += bytes_read;
    }
    
    return bytes_read;
}

/* ============================================================================
 * VFS Callback: write
 * ============================================================================ */

static int minix3_vfs_write(void *file_private, const void *buf, size_t count)
{
    if (!file_private || !buf) return -1;
    
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    
    /* Only regular files can be written */
    if (!MINIX3_ISREG(file->inode.i_mode)) {
        return -1;
    }
    
    /* Write to file at current offset */
    int bytes_written = minix3_write_file(file->fs, &file->inode,
                                          file->offset, (const uint8_t *)buf, count);
    
    if (bytes_written > 0) {
        file->offset += bytes_written;
        file->dirty = 1;  /* Mark inode as dirty */
    }
    
    return bytes_written;
}

/* ============================================================================
 * VFS Callback: seek
 * ============================================================================ */

static int minix3_vfs_seek(void *file_private, int64_t offset, int whence,
                           int64_t *new_offset)
{
    if (!file_private || !new_offset) return -1;
    
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    
    int64_t target;
    
    switch (whence) {
    case SEEK_SET:
        target = offset;
        break;
    case SEEK_CUR:
        target = (int64_t)file->offset + offset;
        break;
    case SEEK_END:
        target = (int64_t)file->inode.i_size + offset;
        break;
    default:
        return -1;
    }
    
    if (target < 0) return -1;
    
    /* Directory fds use dir_pos (entry index) for rewinddir/seekdir. */
    if (MINIX3_ISDIR(file->inode.i_mode)) {
        file->dir_pos = (uint32_t)target;
        *new_offset = file->dir_pos;
        return 0;
    }

    file->offset = (uint32_t)target;
    *new_offset = target;
    return 0;
}

/* ============================================================================
 * VFS Callback: truncate
 * ============================================================================ */

static int minix3_vfs_truncate(void *file_private, uint32_t length)
{
    if (!file_private) return -1;
    
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    
    /* Truncate the file */
    if (minix3_truncate_file(file->fs, &file->inode, length) < 0) {
        return -1;
    }
    
    /* Mark inode as dirty */
    file->dirty = 1;
    
    /* Adjust offset if it's beyond new size */
    if (file->offset > length) {
        file->offset = length;
    }
    
    return 0;
}

/* ============================================================================
 * VFS Callback: readdir
 * ============================================================================ */

static int minix3_vfs_readdir(void *file_private, dirent_t *dirent)
{
    if (!file_private || !dirent) return -1;
    
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    
    /* Must be a directory */
    if (!MINIX3_ISDIR(file->inode.i_mode)) {
        return -1;
    }
    
    uint32_t dir_size = file->inode.i_size;
    uint32_t entries_per_block = file->fs->block_size / MINIX3_DIRENT_SIZE;
    uint32_t total_entries = dir_size / MINIX3_DIRENT_SIZE;

    /* Iterative scan: sparse blocks and deleted entries are SKIPPED in a
     * loop (NOT via recursion). A recursive version allocated a 4 KB
     * stack buffer per skipped entry, which overflowed the kernel stack
     * (and corrupted the task_struct) on directories full of deleted
     * entries (e.g. after many rm/rmdir operations). */
    for (;;) {
        /* Check if we've read all entries */
        if (file->dir_pos >= total_entries) {
            return 0;  /* End of directory */
        }
        
        /* Calculate which block and entry index */
        uint32_t block_num = file->dir_pos / entries_per_block;
        uint32_t entry_in_block = file->dir_pos % entries_per_block;
        
        /* Map block to zone */
        uint32_t zone;
        if (minix3_bmap(file->fs, &file->inode, block_num, &zone) < 0) {
            return -1;
        }
        
        if (zone == 0) {
            /* Sparse block - skip */
            file->dir_pos++;
            continue;
        }
        
        /* Read the block */
        uint8_t buf[4096];
        uint32_t sector = zone * (file->fs->block_size / 512);
        int sectors = file->fs->block_size / 512;
        
        if (bread(file->fs->device_id, file->fs->partition_id, buf, sector, sectors) < 0) {
            return -1;
        }
        
        /* Extract the directory entry */
        struct minix3_dirent *entry = 
            (struct minix3_dirent *)(buf + entry_in_block * MINIX3_DIRENT_SIZE);
        
        /* Skip deleted entries */
        if (entry->inode == 0) {
            file->dir_pos++;
            continue;
        }
        
        /* Fill dirent structure */
        strncpy(dirent->name, entry->name, sizeof(dirent->name) - 1);
        dirent->name[sizeof(dirent->name) - 1] = '\0';
        dirent->inode = entry->inode;
        
        /* Determine type by reading inode */
        struct minix3_inode entry_inode;
        if (minix3_read_inode(file->fs, entry->inode, &entry_inode) == 0) {
            if (MINIX3_ISDIR(entry_inode.i_mode)) {
                dirent->type = DT_DIR;
        } else if (MINIX3_ISREG(entry_inode.i_mode)) {
            dirent->type = DT_REG;
        } else if (MINIX3_ISCHR(entry_inode.i_mode)) {
            dirent->type = DT_CHRDEV;
        } else if (MINIX3_ISBLK(entry_inode.i_mode)) {
            dirent->type = DT_BLKDEV;
        } else if (MINIX3_ISLNK(entry_inode.i_mode)) {
            dirent->type = DT_SYMLINK;
        } else {
            dirent->type = DT_UNKNOWN;
        }
    } else {
        dirent->type = DT_UNKNOWN;
    }
    
    file->dir_pos++;
    return 1;  /* Entry returned */
    }
}

/* ============================================================================
 * VFS Callback: unlink (delete file)
 * ============================================================================ */

static int minix3_vfs_unlink(void *fs_private, const char *path)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path) return -1;
    
    /* Resolve the parent directory from the path (supports subdirectories) */
    char parent_path[256];
    char name[MINIX3_NAME_LEN];
    parse_parent_and_name(path, parent_path, name);
    
    uint32_t parent_ino;
    struct minix3_inode parent_inode;
    if (lookup_directory_by_path(fs, parent_path, &parent_ino, &parent_inode) < 0) {
        printk("[minix3] unlink: parent directory not found\n");
        return -1;
    }
    
    /* Lookup the file */
    uint32_t file_ino;
    if (minix3_lookup(fs, &parent_inode, name, &file_ino) < 0) {
        return -1;  /* File not found */
    }
    
    /* Read file inode */
    struct minix3_inode file_inode;
    if (minix3_read_inode(fs, file_ino, &file_inode) < 0) {
        return -1;
    }
    
    /* Check it's a regular file, not a directory */
    if (MINIX3_ISDIR(file_inode.i_mode)) {
        printk("[minix3] Cannot unlink directory (use rmdir)\n");
        return -1;
    }
    
    /* Decrement link count */
    file_inode.i_nlinks--;
    
    /* If no more links, free the file */
    if (file_inode.i_nlinks == 0) {
        /* Regular files and symlinks own data blocks; device nodes store
         * their device number in i_zone[0] and must NOT be truncated. */
        if (MINIX3_ISREG(file_inode.i_mode) || MINIX3_ISLNK(file_inode.i_mode)) {
            /* Truncate to 0 to free all blocks */
            if (minix3_truncate_file(fs, &file_inode, 0) < 0) {
                return -1;
            }
        }
        
        /* Free the inode */
        if (minix3_free_inode(fs, file_ino) < 0) {
            return -1;
        }
    } else {
        /* Still has links, just write back updated inode */
        if (minix3_write_inode(fs, file_ino, &file_inode) < 0) {
            return -1;
        }
    }
    
    /* Remove directory entry */
    if (minix3_remove_dirent(fs, &parent_inode, name) < 0) {
        return -1;
    }
    
    /* Write back parent directory */
    if (minix3_write_inode(fs, parent_ino, &parent_inode) < 0) {
        return -1;
    }
    
    /* Sync bitmaps */
    minix3_sync_bitmaps(fs);
    
    return 0;
}

/* ============================================================================
 * VFS Callback: mkdir (create directory)
 * ============================================================================ */

static int minix3_vfs_mkdir(void *fs_private, const char *path, uint32_t mode)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path) return -1;
    
    /* Resolve the parent directory from the path (supports subdirectories).
     * The old code stripped one leading '/' and used the whole remainder as
     * a name in the ROOT directory, so 'mkdir /d1/s' created a root entry
     * literally named "d1/s" (garbage). */
    char parent_path[256];
    char name[MINIX3_NAME_LEN];
    parse_parent_and_name(path, parent_path, name);
    
    /* Reject invalid names */
    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        strchr(name, '/') != NULL) {
        printk("[minix3] mkdir: invalid name '%s'\n", name);
        return -1;
    }
    
    /* Look up the parent directory */
    uint32_t parent_ino;
    struct minix3_inode parent_inode;
    if (lookup_directory_by_path(fs, parent_path, &parent_ino, &parent_inode) < 0) {
        printk("[minix3] mkdir: parent directory not found\n");
        return -1;
    }
    if (!MINIX3_ISDIR(parent_inode.i_mode)) {
        printk("[minix3] mkdir: parent is not a directory\n");
        return -1;
    }
    
    /* Check if directory already exists */
    uint32_t existing_ino;
    if (minix3_lookup(fs, &parent_inode, name, &existing_ino) == 0) {
        printk("[minix3] Directory already exists\n");
        return -1;
    }
    
    /* Allocate inode for new directory */
    uint32_t new_ino;
    uint16_t dir_mode = MINIX3_S_IFDIR | (mode & 0777);
    if (minix3_alloc_inode(fs, dir_mode, &new_ino) < 0) {
        return -1;
    }
    
    /* Read the new directory inode */
    struct minix3_inode dir_inode;
    if (minix3_read_inode(fs, new_ino, &dir_inode) < 0) {
        minix3_free_inode(fs, new_ino);
        return -1;
    }
    
    /* Allocate first block for directory */
    uint32_t zone;
    if (minix3_alloc_zone(fs, &zone) < 0) {
        minix3_free_inode(fs, new_ino);
        return -1;
    }
    
    dir_inode.i_zone[0] = zone;
    dir_inode.i_size = fs->block_size;
    dir_inode.i_nlinks = 2;  /* "." and parent's ".." */
    
    /* Create directory entries "." and ".." */
    uint8_t buf[4096];
    memset(buf, 0, fs->block_size);
    
    struct minix3_dirent *entries = (struct minix3_dirent *)buf;
    
    /* Entry 0: "." (self) */
    entries[0].inode = new_ino;
    strncpy(entries[0].name, ".", MINIX3_NAME_LEN);
    
    /* Entry 1: ".." (parent) */
    entries[1].inode = parent_ino;
    strncpy(entries[1].name, "..", MINIX3_NAME_LEN);
    
    /* Write directory block */
    uint32_t sector = zone * (fs->block_size / 512);
    int sectors = fs->block_size / 512;
    if (bwrite(fs->device_id, fs->partition_id, buf, sector, sectors) < 0) {
        minix3_free_zone(fs, zone);
        minix3_free_inode(fs, new_ino);
        return -1;
    }
    
    /* Write directory inode */
    if (minix3_write_inode(fs, new_ino, &dir_inode) < 0) {
        minix3_free_zone(fs, zone);
        minix3_free_inode(fs, new_ino);
        return -1;
    }
    
    /* Add entry to parent directory */
    if (minix3_add_dirent(fs, &parent_inode, name, new_ino) < 0) {
        minix3_free_zone(fs, zone);
        minix3_free_inode(fs, new_ino);
        return -1;
    }
    
    /* Increment parent link count (for ".." in subdirectory) */
    parent_inode.i_nlinks++;
    
    /* Write back parent */
    if (minix3_write_inode(fs, parent_ino, &parent_inode) < 0) {
        return -1;
    }
    
    /* Sync bitmaps */
    minix3_sync_bitmaps(fs);
    
    return 0;
}

/* ============================================================================
 * VFS Callback: rmdir (remove directory)
 * ============================================================================ */

static int minix3_vfs_rmdir(void *fs_private, const char *path)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path) return -1;
    
    /* Resolve the parent directory from the path (supports subdirectories) */
    char parent_path[256];
    char name[MINIX3_NAME_LEN];
    parse_parent_and_name(path, parent_path, name);
    
    uint32_t parent_ino;
    struct minix3_inode parent_inode;
    if (lookup_directory_by_path(fs, parent_path, &parent_ino, &parent_inode) < 0) {
        printk("[minix3] rmdir: parent directory not found\n");
        return -1;
    }
    
    /* Lookup directory */
    uint32_t dir_ino;
    if (minix3_lookup(fs, &parent_inode, name, &dir_ino) < 0) {
        return -1;
    }
    
    /* Read directory inode */
    struct minix3_inode dir_inode;
    if (minix3_read_inode(fs, dir_ino, &dir_inode) < 0) {
        return -1;
    }
    
    /* Check it's a directory */
    if (!MINIX3_ISDIR(dir_inode.i_mode)) {
        printk("[minix3] Not a directory\n");
        return -1;
    }
    
    /* Check if empty (only "." and ".." should be present) */
    uint32_t num_blocks = (dir_inode.i_size + fs->block_size - 1) / fs->block_size;
    int entries_per_block = fs->block_size / MINIX3_DIRENT_SIZE;
    
    for (uint32_t block = 0; block < num_blocks; block++) {
        uint32_t zone;
        if (minix3_bmap(fs, &dir_inode, block, &zone) < 0) continue;
        if (zone == 0) continue;
        
        uint8_t buf[4096];
        uint32_t sector = zone * (fs->block_size / 512);
        int sectors = fs->block_size / 512;
        
        if (bread(fs->device_id, fs->partition_id, buf, sector, sectors) < 0) {
            return -1;
        }
        
        struct minix3_dirent *entries = (struct minix3_dirent *)buf;
        for (int i = 0; i < entries_per_block; i++) {
            if (entries[i].inode == 0) continue;
            
            /* Skip "." and ".." */
            if (strcmp(entries[i].name, ".") == 0 || 
                strcmp(entries[i].name, "..") == 0) {
                continue;
            }
            
            /* Found a non-empty entry */
            printk("[minix3] Directory not empty\n");
            return -1;
        }
    }
    
    /* Directory is empty, free all blocks */
    for (uint32_t i = 0; i < MINIX3_DIRECT_ZONES && dir_inode.i_zone[i] != 0; i++) {
        minix3_free_zone(fs, dir_inode.i_zone[i]);
    }
    
    /* Free inode */
    minix3_free_inode(fs, dir_ino);
    
    /* Remove from parent directory */
    minix3_remove_dirent(fs, &parent_inode, name);
    
    /* Decrement parent link count */
    parent_inode.i_nlinks--;
    
    /* Write back parent */
    minix3_write_inode(fs, parent_ino, &parent_inode);
    
    /* Sync bitmaps */
    minix3_sync_bitmaps(fs);
    
    return 0;
}

/* ============================================================================
 * Helper: Parse path into parent directory path and filename
 * ============================================================================ */

static int parse_parent_and_name(const char *path, char *parent, char *name)
{
    /* Skip leading slash */
    const char *p = path;
    if (*p == '/') p++;
    
    /* Find last slash */
    const char *last_slash = NULL;
    for (const char *s = p; *s; s++) {
        if (*s == '/') last_slash = s;
    }
    
    if (last_slash == NULL) {
        /* No slash - file in root directory */
        parent[0] = '\0';  /* Empty = root */
        strncpy(name, p, MINIX3_NAME_LEN);
        name[MINIX3_NAME_LEN - 1] = '\0';
    } else {
        /* Has slash - extract parent and name */
        int parent_len = last_slash - p;
        if (parent_len >= 255) parent_len = 254;
        memcpy(parent, p, parent_len);
        parent[parent_len] = '\0';
        
        strncpy(name, last_slash + 1, MINIX3_NAME_LEN);
        name[MINIX3_NAME_LEN - 1] = '\0';
    }
    
    return 0;
}

/* ============================================================================
 * Helper: Lookup directory inode by path
 * ============================================================================ */

static int lookup_directory_by_path(minix3_fs_info_t *fs, const char *path, 
                                     uint32_t *ino_out, struct minix3_inode *inode_out)
{
    /* Empty path or "/" means root */
    if (path[0] == '\0' || (path[0] == '/' && path[1] == '\0')) {
        *ino_out = MINIX3_ROOT_INO;
        return minix3_read_inode(fs, MINIX3_ROOT_INO, inode_out);
    }
    
    /* Start from root */
    uint32_t current_ino = MINIX3_ROOT_INO;
    struct minix3_inode current_inode;
    
    if (minix3_read_inode(fs, current_ino, &current_inode) < 0) {
        return -1;
    }
    
    /* Parse path components */
    char path_copy[256];
    const char *p = path;
    if (*p == '/') p++;
    
    strncpy(path_copy, p, sizeof(path_copy) - 1);
    path_copy[sizeof(path_copy) - 1] = '\0';
    
    char *token = path_copy;
    char *next = token;
    
    while (*token) {
        /* Find next '/' */
        while (*next && *next != '/') next++;
        
        int is_last = (*next == '\0');
        *next = '\0';
        
        if (token[0] == '\0') {
            if (!is_last) {
                token = next + 1;
                next = token;
            }
            continue;
        }
        
        /* Lookup component */
        uint32_t next_ino;
        if (minix3_lookup(fs, &current_inode, token, &next_ino) < 0) {
            return -1;  /* Component not found */
        }
        
        current_ino = next_ino;
        if (minix3_read_inode(fs, current_ino, &current_inode) < 0) {
            return -1;
        }
        
        /* Must be directory if not last component */
        if (!is_last && !MINIX3_ISDIR(current_inode.i_mode)) {
            return -1;
        }
        
        if (is_last) break;
        
        token = next + 1;
        next = token;
    }
    
    /* Check final component is a directory */
    if (!MINIX3_ISDIR(current_inode.i_mode)) {
        return -1;
    }
    
    *ino_out = current_ino;
    *inode_out = current_inode;
    return 0;
}

/* ============================================================================
 * Helper: Update ".." entry in a directory
 * ============================================================================ */

static int update_dotdot(minix3_fs_info_t *fs, uint32_t dir_ino, uint32_t new_parent_ino)
{
    struct minix3_inode dir_inode;
    if (minix3_read_inode(fs, dir_ino, &dir_inode) < 0) {
        return -1;
    }
    
    /* Read first block (where ".." should be) */
    uint32_t zone;
    if (minix3_bmap(fs, &dir_inode, 0, &zone) < 0 || zone == 0) {
        return -1;
    }
    
    uint8_t buf[4096];
    uint32_t sector = zone * (fs->block_size / 512);
    int sectors = fs->block_size / 512;
    
    if (bread(fs->device_id, fs->partition_id, buf, sector, sectors) < 0) {
        return -1;
    }
    
    struct minix3_dirent *entries = (struct minix3_dirent *)buf;
    
    /* ".." should be at index 1 */
    if (entries[1].inode != 0 && strcmp(entries[1].name, "..") == 0) {
        entries[1].inode = new_parent_ino;
        
        /* Write back */
        if (bwrite(fs->device_id, fs->partition_id, buf, sector, sectors) < 0) {
            return -1;
        }
        return 0;
    }
    
    /* ".." not found where expected */
    return -1;
}

/* ============================================================================
 * VFS Callback: rename (move/rename file or directory)
 * ============================================================================ */

static int minix3_vfs_rename(void *fs_private, const char *old_path, const char *new_path)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !old_path || !new_path) return -1;
    
    /* Parse both paths */
    char old_parent_path[256];
    char old_name[MINIX3_NAME_LEN];
    char new_parent_path[256];
    char new_name[MINIX3_NAME_LEN];
    
    parse_parent_and_name(old_path, old_parent_path, old_name);
    parse_parent_and_name(new_path, new_parent_path, new_name);
    
    /* Lookup parent directories */
    uint32_t old_parent_ino, new_parent_ino;
    struct minix3_inode old_parent_inode, new_parent_inode;
    
    if (lookup_directory_by_path(fs, old_parent_path, &old_parent_ino, &old_parent_inode) < 0) {
        printk("[minix3] Source parent directory not found\n");
        return -1;
    }
    
    if (lookup_directory_by_path(fs, new_parent_path, &new_parent_ino, &new_parent_inode) < 0) {
        printk("[minix3] Destination parent directory not found\n");
        return -1;
    }
    
    /* Lookup source file/directory */
    uint32_t target_ino;
    if (minix3_lookup(fs, &old_parent_inode, old_name, &target_ino) < 0) {
        printk("[minix3] Source not found\n");
        return -1;
    }
    
    /* Read target inode */
    struct minix3_inode target_inode;
    if (minix3_read_inode(fs, target_ino, &target_inode) < 0) {
        return -1;
    }
    
    /* Check if destination exists - handle replacement */
    uint32_t existing_ino;
    if (minix3_lookup(fs, &new_parent_inode, new_name, &existing_ino) == 0) {
        struct minix3_inode existing_inode;
        if (minix3_read_inode(fs, existing_ino, &existing_inode) < 0) {
            return -1;
        }
        
        if (MINIX3_ISDIR(existing_inode.i_mode)) {
            /* Check directory is empty */
            uint32_t num_blocks = (existing_inode.i_size + fs->block_size - 1) / fs->block_size;
            int entries_per_block = fs->block_size / MINIX3_DIRENT_SIZE;
            
            for (uint32_t block = 0; block < num_blocks; block++) {
                uint32_t zone;
                if (minix3_bmap(fs, &existing_inode, block, &zone) < 0) continue;
                if (zone == 0) continue;
                
                uint8_t buf[4096];
                uint32_t sector = zone * (fs->block_size / 512);
                int sectors = fs->block_size / 512;
                
                if (bread(fs->device_id, fs->partition_id, buf, sector, sectors) < 0) {
                    return -1;
                }
                
                struct minix3_dirent *entries = (struct minix3_dirent *)buf;
                for (int i = 0; i < entries_per_block; i++) {
                    if (entries[i].inode == 0) continue;
                    if (strcmp(entries[i].name, ".") == 0 || strcmp(entries[i].name, "..") == 0) continue;
                    
                    printk("[minix3] Cannot replace non-empty directory\n");
                    return -1;
                }
            }
            
            /* Free empty directory */
            for (uint32_t i = 0; i < MINIX3_DIRECT_ZONES && existing_inode.i_zone[i] != 0; i++) {
                minix3_free_zone(fs, existing_inode.i_zone[i]);
            }
            minix3_free_inode(fs, existing_ino);
        } else {
            /* Free regular file */
            minix3_truncate_file(fs, &existing_inode, 0);
            minix3_free_inode(fs, existing_ino);
        }
        
        /* Remove from destination parent */
        minix3_remove_dirent(fs, &new_parent_inode, new_name);
    }
    
    /* Add to destination directory - may increase new_parent_inode.i_size */
    if (minix3_add_dirent(fs, &new_parent_inode, new_name, target_ino) < 0) {
        printk("[minix3] Failed to add to destination directory\n");
        return -1;
    }
    
    /* Remove from source directory - updates old_parent_inode.i_mtime */
    if (minix3_remove_dirent(fs, &old_parent_inode, old_name) < 0) {
        printk("[minix3] Failed to remove from source directory\n");
        return -1;
    }
    
    /* If moving directory between different parents, update ".." and link counts */
    if (MINIX3_ISDIR(target_inode.i_mode) && old_parent_ino != new_parent_ino) {
        if (update_dotdot(fs, target_ino, new_parent_ino) < 0) {
            printk("[minix3] Failed to update .. link\n");
        }
        
        /* Adjust link counts */
        old_parent_inode.i_nlinks--;  /* Lost a subdirectory */
        new_parent_inode.i_nlinks++;  /* Gained a subdirectory */
    }
    
    /* Write back both parent inodes with updated sizes */
    if (minix3_write_inode(fs, old_parent_ino, &old_parent_inode) < 0) {
        printk("[minix3] Failed to write source parent\n");
        return -1;
    }
    
    if (minix3_write_inode(fs, new_parent_ino, &new_parent_inode) < 0) {
        printk("[minix3] Failed to write destination parent\n");
        return -1;
    }
    
    /* Update target ctime */
    target_inode.i_ctime = rtc_get_unix_time();
    minix3_write_inode(fs, target_ino, &target_inode);
    
    /* Sync */
    minix3_sync_bitmaps(fs);
    
    return 0;
}

/* ============================================================================
 * VFS Callback: stat
 * ============================================================================ */

static int minix3_vfs_stat(void *fs_private, const char *path, stat_t *st)
{
    if (!fs_private || !path || !st) return -1;
    
    /* Open the file to get its inode */
    void *file_private = NULL;
    if (minix3_vfs_open(fs_private, path, O_RDONLY, 0, &file_private) < 0) {
        return -1;
    }
    
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    
    /* Fill stat structure */
    st->size = file->inode.i_size;
    st->inode = file->inode_num;
    st->ctime = file->inode.i_ctime;
    st->atime = file->inode.i_atime;
    st->mtime = file->inode.i_mtime;
    st->mode = file->inode.i_mode;
    st->uid = file->inode.i_uid;
    st->gid = file->inode.i_gid;
    
    /* Determine type */
    if (MINIX3_ISDIR(file->inode.i_mode)) {
        st->type = DT_DIR;
    } else if (MINIX3_ISREG(file->inode.i_mode)) {
        st->type = DT_REG;
    } else if (MINIX3_ISCHR(file->inode.i_mode)) {
        st->type = DT_CHRDEV;
    } else if (MINIX3_ISBLK(file->inode.i_mode)) {
        st->type = DT_BLKDEV;
    } else if (MINIX3_ISLNK(file->inode.i_mode)) {
        st->type = DT_SYMLINK;
    } else {
        st->type = DT_UNKNOWN;
    }
    
    minix3_vfs_close(file_private);
    return 0;
}

/* Fill a stat_t from an inode. Shared by minix3_vfs_stat and fstat. */
static void minix3_fill_stat(const struct minix3_inode *inode, uint32_t ino,
                             stat_t *st)
{
    st->size  = inode->i_size;
    st->inode = ino;
    st->ctime = inode->i_ctime;
    st->atime = inode->i_atime;
    st->mtime = inode->i_mtime;
    st->mode  = inode->i_mode;

    if (MINIX3_ISDIR(inode->i_mode)) {
        st->type = DT_DIR;
    } else if (MINIX3_ISREG(inode->i_mode)) {
        st->type = DT_REG;
    } else if (MINIX3_ISCHR(inode->i_mode)) {
        st->type = DT_CHRDEV;
    } else if (MINIX3_ISBLK(inode->i_mode)) {
        st->type = DT_BLKDEV;
    } else if (MINIX3_ISLNK(inode->i_mode)) {
        st->type = DT_SYMLINK;
    } else if (MINIX3_ISFIFO(inode->i_mode)) {
        st->type = DT_FIFO;
    } else {
        st->type = DT_UNKNOWN;
    }
}

/**
 * fstat - Get file metadata from an already-open file.
 */
static int minix3_vfs_fstat(void *file_private, stat_t *st)
{
    if (!file_private || !st) return -1;
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    minix3_fill_stat(&file->inode, file->inode_num, st);
    return 0;
}

/* ============================================================================
 * Filesystem Operations Table
 * ============================================================================ */

/* ============================================================================
 * VFS Callbacks: links / metadata (Phase B)
 * ============================================================================ */

/**
 * minix3_vfs_link - Hard-link old_path to new_path (same filesystem).
 */
static int minix3_vfs_link(void *fs_private, const char *old_path,
                           const char *new_path)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !old_path || !new_path) return -1;

    /* Resolve the source inode via a normal (non-following) open. */
    void *file_private = NULL;
    if (minix3_vfs_open(fs, old_path, O_RDONLY, 0, &file_private) < 0)
        return -1;
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;

    /* POSIX: hard links to directories are not permitted. */
    if (MINIX3_ISDIR(file->inode.i_mode)) {
        minix3_vfs_close(file_private);
        return -1;
    }

    uint32_t ino = file->inode_num;

    /* Resolve the target parent directory. */
    char parent_path[256];
    char name[MINIX3_NAME_LEN];
    parse_parent_and_name(new_path, parent_path, name);
    if (name[0] == '\0' || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0 || strchr(name, '/') != NULL) {
        minix3_vfs_close(file_private);
        return -1;
    }

    uint32_t parent_ino;
    struct minix3_inode parent_inode;
    if (lookup_directory_by_path(fs, parent_path, &parent_ino,
                                 &parent_inode) < 0) {
        minix3_vfs_close(file_private);
        return -1;
    }

    /* Target must not already exist. */
    uint32_t existing;
    if (minix3_lookup(fs, &parent_inode, name, &existing) == 0) {
        minix3_vfs_close(file_private);
        return -1;
    }

    /* Add the directory entry pointing at the source inode. */
    if (minix3_add_dirent(fs, &parent_inode, name, ino) < 0) {
        minix3_vfs_close(file_private);
        return -1;
    }

    /* Bump the link count on the source inode and write it back. */
    file->inode.i_nlinks++;
    if (minix3_write_inode(fs, ino, &file->inode) < 0) {
        minix3_vfs_close(file_private);
        return -1;
    }

    minix3_vfs_close(file_private);

    /* Write back the parent directory. */
    if (minix3_write_inode(fs, parent_ino, &parent_inode) < 0)
        return -1;

    minix3_sync_bitmaps(fs);
    return 0;
}

/**
 * minix3_vfs_symlink - Create new_path as a symbolic link to target.
 */
static int minix3_vfs_symlink(void *fs_private, const char *target,
                              const char *new_path)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !target || !new_path) return -1;

    char parent_path[256];
    char name[MINIX3_NAME_LEN];
    parse_parent_and_name(new_path, parent_path, name);
    if (name[0] == '\0' || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0 || strchr(name, '/') != NULL)
        return -1;

    uint32_t parent_ino;
    struct minix3_inode parent_inode;
    if (lookup_directory_by_path(fs, parent_path, &parent_ino,
                                 &parent_inode) < 0)
        return -1;

    uint32_t existing;
    if (minix3_lookup(fs, &parent_inode, name, &existing) == 0)
        return -1;

    size_t tlen = strlen(target);
    if (tlen > 512)
        return -1;

    /* Allocate a symlink inode. */
    uint32_t ino;
    if (minix3_alloc_inode(fs, MINIX3_S_IFLNK | 0777, &ino) < 0)
        return -1;

    struct minix3_inode inode;
    if (minix3_read_inode(fs, ino, &inode) < 0) {
        minix3_free_inode(fs, ino);
        return -1;
    }

    /* Store the target string in the inode's data blocks.  The write path
     * is bounded by i_size, so set it first. */
    inode.i_size = tlen;
    int n = minix3_write_file(fs, &inode, 0, (const uint8_t *)target, tlen);
    if (n < 0 || (uint32_t)n != tlen) {
        minix3_truncate_file(fs, &inode, 0);
        minix3_free_inode(fs, ino);
        return -1;
    }
    if (minix3_write_inode(fs, ino, &inode) < 0) {
        minix3_free_inode(fs, ino);
        return -1;
    }

    if (minix3_add_dirent(fs, &parent_inode, name, ino) < 0) {
        minix3_remove_dirent(fs, &parent_inode, name);
        minix3_free_inode(fs, ino);
        return -1;
    }

    if (minix3_write_inode(fs, parent_ino, &parent_inode) < 0)
        return -1;

    minix3_sync_bitmaps(fs);
    return 0;
}

/**
 * minix3_vfs_readlink - Read the target of a symbolic link.
 */
static int minix3_vfs_readlink(void *fs_private, const char *path,
                               char *buf, size_t bufsize)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path || !buf || bufsize == 0) return -1;

    void *file_private = NULL;
    if (minix3_vfs_open(fs, path, O_RDONLY, 0, &file_private) < 0)
        return -1;
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;

    if (!MINIX3_ISLNK(file->inode.i_mode)) {
        minix3_vfs_close(file_private);
        return -1;
    }

    uint32_t len = file->inode.i_size;
    if (len >= bufsize)
        len = bufsize - 1;

    if (minix3_read_file(fs, &file->inode, 0, (uint8_t *)buf, len) < 0) {
        minix3_vfs_close(file_private);
        return -1;
    }
    buf[len] = '\0';

    minix3_vfs_close(file_private);
    return (int)len;
}

/**
 * minix3_vfs_chmod - Change permission bits of a path.
 */
static int minix3_vfs_chmod(void *fs_private, const char *path, uint32_t mode)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path) return -1;

    void *file_private = NULL;
    if (minix3_vfs_open(fs, path, O_RDONLY, 0, &file_private) < 0)
        return -1;
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;

    /* Keep the file-type bits, replace the permission bits. */
    file->inode.i_mode = (file->inode.i_mode & 0xF000) | (mode & 0x0FFF);
    file->dirty = 1;
    if (minix3_write_inode(fs, file->inode_num, &file->inode) < 0) {
        minix3_vfs_close(file_private);
        return -1;
    }

    minix3_vfs_close(file_private);
    return 0;
}

/**
 * minix3_vfs_fchmod - Change permission bits of an open file.
 */
static int minix3_vfs_fchmod(void *file_private, uint32_t mode)
{
    if (!file_private) return -1;
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;

    file->inode.i_mode = (file->inode.i_mode & 0xF000) | (mode & 0x0FFF);
    file->dirty = 1;
    return minix3_write_inode(file->fs, file->inode_num, &file->inode);
}

/**
 * minix3_vfs_mknod - Create a character/block device node.
 */
static int minix3_vfs_mknod(void *fs_private, const char *path,
                            uint32_t mode, uint32_t dev)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path) return -1;

    uint32_t type = mode & 0xF000;
    if (type != MINIX3_S_IFCHR && type != MINIX3_S_IFBLK &&
        type != MINIX3_S_IFIFO)
        return -1;   /* only device nodes + FIFOs via mknod */

    char parent_path[256];
    char name[MINIX3_NAME_LEN];
    parse_parent_and_name(path, parent_path, name);
    if (name[0] == '\0' || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0 || strchr(name, '/') != NULL)
        return -1;

    uint32_t parent_ino;
    struct minix3_inode parent_inode;
    if (lookup_directory_by_path(fs, parent_path, &parent_ino,
                                 &parent_inode) < 0)
        return -1;

    uint32_t existing;
    if (minix3_lookup(fs, &parent_inode, name, &existing) == 0)
        return -1;

    uint32_t ino;
    if (minix3_alloc_inode(fs, type | (mode & 0777), &ino) < 0)
        return -1;

    struct minix3_inode inode;
    if (minix3_read_inode(fs, ino, &inode) < 0) {
        minix3_free_inode(fs, ino);
        return -1;
    }

    /* Store the device number in zone[0] (a common minix convention).
     * FIFOs have no device number. */
    inode.i_zone[0] = (type == MINIX3_S_IFIFO) ? 0 : dev;
    if (minix3_write_inode(fs, ino, &inode) < 0) {
        minix3_free_inode(fs, ino);
        return -1;
    }

    if (minix3_add_dirent(fs, &parent_inode, name, ino) < 0) {
        minix3_free_inode(fs, ino);
        return -1;
    }

    if (minix3_write_inode(fs, parent_ino, &parent_inode) < 0)
        return -1;

    minix3_sync_bitmaps(fs);
    return 0;
}

/**
 * minix3_vfs_utime - Set access + modification times of a path.
 */
static int minix3_vfs_utime(void *fs_private, const char *path,
                            uint64_t atime, uint64_t mtime)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path) return -1;

    void *file_private = NULL;
    if (minix3_vfs_open(fs, path, O_RDONLY, 0, &file_private) < 0)
        return -1;
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;

    file->inode.i_atime = atime;
    file->inode.i_mtime = mtime;
    file->dirty = 1;
    if (minix3_write_inode(fs, file->inode_num, &file->inode) < 0) {
        minix3_vfs_close(file_private);
        return -1;
    }

    minix3_vfs_close(file_private);
    return 0;
}

/* ---- chown / fchown ---- */

static int minix3_vfs_chown(void *fs_private, const char *path, int uid, int gid)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !path) return -1;

    void *file_private = NULL;
    if (minix3_vfs_open(fs, path, O_RDONLY, 0, &file_private) < 0)
        return -1;
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;

    if (uid >= 0) file->inode.i_uid = (uint16_t)uid;
    if (gid >= 0) file->inode.i_gid = (uint16_t)gid;
    file->dirty = 1;
    if (minix3_write_inode(fs, file->inode_num, &file->inode) < 0) {
        minix3_vfs_close(file_private);
        return -1;
    }
    minix3_vfs_close(file_private);
    return 0;
}

static int minix3_vfs_fchown(void *file_private, int uid, int gid)
{
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    if (!file) return -1;

    if (uid >= 0) file->inode.i_uid = (uint16_t)uid;
    if (gid >= 0) file->inode.i_gid = (uint16_t)gid;
    file->dirty = 1;
    return minix3_write_inode(file->fs, file->inode_num, &file->inode);
}

/* ---- statfs ---- */

static int minix3_vfs_statfs(void *fs_private, fs_statfs_t *st)
{
    minix3_fs_info_t *fs = (minix3_fs_info_t *)fs_private;
    if (!fs || !st) return -1;

    memset(st, 0, sizeof(*st));
    st->f_type    = fs->sb.s_magic;
    st->f_bsize   = fs->block_size;
    st->f_frsize  = fs->block_size;
    st->f_blocks  = fs->sb.s_zones;
    st->f_files   = fs->sb.s_ninodes;
    st->f_namelen = MINIX3_NAME_LEN;
    st->f_fsid    = (uint32_t)((fs->device_id << 16) | fs->partition_id);

    /* Count free bits (bit = 1 means in use). */
    uint32_t free_inodes = 0;
    for (uint32_t i = 0; i < fs->sb.s_ninodes; i++) {
        uint32_t byte = i / 8, bit = i % 8;
        if (!(fs->inode_bitmap[byte] & (1 << bit)))
            free_inodes++;
    }
    uint32_t free_zones = 0;
    for (uint32_t i = 0; i < fs->sb.s_zones; i++) {
        uint32_t byte = i / 8, bit = i % 8;
        if (!(fs->zone_bitmap[byte] & (1 << bit)))
            free_zones++;
    }
    st->f_ffree  = free_inodes;
    st->f_bfree  = free_zones;
    st->f_bavail = free_zones;
    return 0;
}

/* ---- getpath (for fchdir) ---- */

static int minix3_vfs_getpath(void *file_private, char *buf, size_t bufsize)
{
    minix3_file_info_t *file = (minix3_file_info_t *)file_private;
    if (!file || !buf) return -1;
    minix3_fs_info_t *fs = file->fs;
    uint32_t ino = file->inode_num;

    if (ino == MINIX3_ROOT_INO) {
        if (bufsize < 2) return -1;
        strcpy(buf, "/");
        return 0;
    }

    /* Walk up: find a directory containing an entry with inode == ino. */
    char rev[256];
    int revlen = 0;

    while (ino != MINIX3_ROOT_INO) {
        uint32_t parent_ino = 0;
        char child_name[MINIX3_NAME_LEN + 1];
        child_name[0] = 0;

        for (uint32_t d = 1; d <= fs->sb.s_ninodes; d++) {
            if (d == ino) continue;
            struct minix3_inode di;
            if (minix3_read_inode(fs, d, &di) < 0) continue;
            if (!MINIX3_ISDIR(di.i_mode)) continue;

            uint32_t nblocks = (di.i_size + fs->block_size - 1) / fs->block_size;
            int eppb = fs->block_size / MINIX3_DIRENT_SIZE;
            uint8_t blk[4096];

            for (uint32_t b = 0; b < nblocks; b++) {
                uint32_t zone;
                if (minix3_bmap(fs, &di, b, &zone) < 0) break;
                if (zone == 0) continue;

                uint32_t sector = zone * (fs->block_size / 512);
                if (bread(fs->device_id, fs->partition_id, blk, sector,
                          fs->block_size / 512) < 0) break;

                for (int i = 0; i < eppb; i++) {
                    struct minix3_dirent *e =
                        (struct minix3_dirent *)(blk + i * MINIX3_DIRENT_SIZE);
                    if (e->inode == ino) {
                        parent_ino = d;
                        strncpy(child_name, e->name, MINIX3_NAME_LEN);
                        child_name[MINIX3_NAME_LEN] = 0;
                        goto found;
                    }
                }
            }
        }
        if (!parent_ino)
            return -1;   /* orphaned entry */
found:
        {
            size_t nlen = strlen(child_name);
            if (nlen == 0 || revlen + nlen + 1 >= (int)sizeof(rev))
                return -1;
            memmove(rev + nlen + 1, rev, (size_t)revlen);
            rev[0] = '/';
            memcpy(rev + 1, child_name, nlen);
            revlen += (int)nlen + 1;
        }
        ino = parent_ino;
    }

    if (revlen == 0) {
        strcpy(buf, "/");
        return 0;
    }
    if ((size_t)revlen + 1 > bufsize)
        return -1;
    memcpy(buf, rev, (size_t)revlen + 1);
    return 0;
}

static int minix3_probe(int dev_id, int part_id, fs_volume_info_t *info)
{
    uint8_t buf[2048];
    struct minix3_super_block sb;

    if (!info)
        return -1;
    if (bread(dev_id, part_id, buf, 2, 4) < 0)
        return -1;
    memcpy(&sb, buf, sizeof(sb));
    if (sb.s_magic != MINIX3_SUPER_MAGIC &&
        sb.s_magic != MINIX3_SUPER_MAGIC2)
        return -1;
    info->label[0] = '\0';
    info->uuid[0] = '\0';
    info->has_uuid = 0;
    return 0;
}

static fs_ops_t minix3_ops = {
    .mount    = minix3_mount,
    .unmount  = minix3_unmount,
    .open     = minix3_vfs_open,
    .close    = minix3_vfs_close,
    .read     = minix3_vfs_read,
    .write    = minix3_vfs_write,
    .seek     = minix3_vfs_seek,
    .truncate = minix3_vfs_truncate,
    .readdir  = minix3_vfs_readdir,
    .mkdir    = minix3_vfs_mkdir,
    .rmdir    = minix3_vfs_rmdir,
    .unlink   = minix3_vfs_unlink,
    .rename   = minix3_vfs_rename,
    .stat     = minix3_vfs_stat,
    .fstat    = minix3_vfs_fstat,
    .link     = minix3_vfs_link,
    .symlink  = minix3_vfs_symlink,
    .readlink = minix3_vfs_readlink,
    .chmod    = minix3_vfs_chmod,
    .fchmod   = minix3_vfs_fchmod,
    .mknod    = minix3_vfs_mknod,
    .utime    = minix3_vfs_utime,
    .chown    = minix3_vfs_chown,
    .fchown   = minix3_vfs_fchown,
    .statfs   = minix3_vfs_statfs,
    .getpath  = minix3_vfs_getpath,
    .probe    = minix3_probe,
};

/* ============================================================================
 * Initialization
 * ============================================================================ */

void minix3_init(void)
{
    if (register_filesystem("minix3", &minix3_ops) < 0) {
        printk("[minix3] Failed to register filesystem\n");
        return;
    }
    
    printk("[minix3] Minix v3 filesystem driver registered\n");
}