#ifndef KERNEL_SYSCTL_H
#define KERNEL_SYSCTL_H

#include <stddef.h>

int sysctl_is_dir(const char *path);
int sysctl_exists(const char *path);
int sysctl_mode(const char *path);
int sysctl_read(const char *path, char *buf, int cap);
int sysctl_write(const char *path, const char *buf, int len);
int sysctl_readdir(const char *dir, int index, char *name, int *is_dir);
int sys_sysctl_legacy(void *args);

#endif
