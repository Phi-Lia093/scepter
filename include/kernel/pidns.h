/* PID namespace bookkeeping for task PID translation. */
#ifndef KERNEL_PIDNS_H
#define KERNEL_PIDNS_H

#include <stdint.h>

struct task_struct;

uint32_t pidns_root_id(void);
uint32_t pidns_create(uint32_t parent_ns);
int pidns_is_ancestor(uint32_t anc_ns, uint32_t ns);
void pidns_init_task(struct task_struct *t);
void pidns_init_child(struct task_struct *child, struct task_struct *parent,
                      uint32_t clone_flags);
void pidns_init_child_tids(struct task_struct *child, struct task_struct *parent,
                           uint32_t clone_flags, const uint32_t *tids,
                           int ntids);
uint32_t pidns_nr_in(struct task_struct *t, uint32_t ns);
uint32_t pidns_tgid_in(struct task_struct *t, uint32_t ns);
struct task_struct *pidns_find_tgid(uint32_t ns, int pid);
struct task_struct *pidns_find_tid(uint32_t ns, int tid);
uint32_t pidns_own_ns(struct task_struct *t);
int pidns_is_dead(uint32_t ns);
void pidns_mark_dead(uint32_t ns);
void pidns_kill_all(uint32_t ns, struct task_struct *except);

#endif
