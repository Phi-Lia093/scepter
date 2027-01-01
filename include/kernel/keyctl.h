#ifndef KERNEL_KEYCTL_H
#define KERNEL_KEYCTL_H
#include <stdint.h>
#include <stddef.h>
long sys_add_key(const char *type, const char *desc, const void *payload, size_t plen, int ringid);
long sys_request_key(const char *type, const char *desc, const char *callout, int ringid);
long sys_keyctl(int cmd, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5);
#endif
