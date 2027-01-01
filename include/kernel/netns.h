#ifndef KERNEL_NETNS_H
#define KERNEL_NETNS_H
#include <stdint.h>
uint32_t net_ns_root_id(void);
uint32_t net_ns_create(uint32_t parent_ns);
uint32_t net_active_ns(void);
#endif
