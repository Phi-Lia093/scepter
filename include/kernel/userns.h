#ifndef KERNEL_USERNS_H
#define KERNEL_USERNS_H
#include <stdint.h>
struct task_struct;
uint32_t userns_root_id(void);
uint32_t userns_create(uint32_t parent_ns, uint32_t uid, uint32_t gid);
uint32_t userns_uid_out(uint32_t ns, uint32_t kuid);
uint32_t userns_gid_out(uint32_t ns, uint32_t kgid);
uint32_t userns_uid_in(uint32_t ns, uint32_t uid);
uint32_t userns_gid_in(uint32_t ns, uint32_t gid);
int userns_map_format(uint32_t ns, int is_gid, char *buf, int cap);
int userns_map_write(uint32_t ns, int is_gid, const char *buf, int len);
void userns_grant_new_ns_caps(struct task_struct *t);
int userns_setgroups_allowed(uint32_t ns);
int userns_setgroups_set(uint32_t ns, int allow);
#endif

struct task_struct;
int userns_is_ancestor(uint32_t ancestor, uint32_t ns);
int userns_root_capable(struct task_struct *t, int cap);
int userns_ns_capable(struct task_struct *t, uint32_t ns, int cap);
