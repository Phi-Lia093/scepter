/* Lightweight cgroup hierarchy + cgroupfs and cgroup namespace identity. */
#ifndef KERNEL_CGROUP_H
#define KERNEL_CGROUP_H

#include <stdint.h>

struct task_struct;

void cgroup_init(void);
uint32_t cgroup_root_id(void);
uint32_t cgroup_ns_root_id(void);
uint32_t cgroup_ns_create(uint32_t parent_ns, uint32_t root_cg);
uint32_t cgroup_ns_root(uint32_t cgns_id);
int cgroup_mem_charge(struct task_struct *t);
void cgroup_mem_uncharge(struct task_struct *t);
int cgroup_task_frozen(struct task_struct *t);
int cgroup_task_cpus_allowed(struct task_struct *t);
int cgroup_task_mems_allowed(struct task_struct *t);
uint32_t cgroup_task_cpu_shares(struct task_struct *t);
int cgroup_device_check(char type, int major, int minor, int perm);
int cgroup_fd_to_id(int fd, uint32_t *id);

#endif
