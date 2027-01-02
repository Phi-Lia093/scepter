#ifndef KERNEL_SYSVIPC_H
#define KERNEL_SYSVIPC_H
#include <stdint.h>
#include <stddef.h>
int sys_ipc_call(int call, int first, int second, int third, void *ptr, long fifth);
int sys_msgget(int key, int flag);
int sys_msgsnd(int id, const void *msgp, size_t msgsz, int flag);
int sys_msgrcv(int id, void *msgp, size_t msgsz, long msgtyp, int flag);
int sys_msgctl(int id, int cmd, void *buf);
int sys_semget(int key, int nsems, int flag);
int sys_semop(int id, void *sops, unsigned nsops);
int sys_semtimedop_time64(int id, void *sops, unsigned nsops, void *timeout64);
int sys_semtimedop_legacy(int id, void *sops, unsigned nsops, void *timeout);
int sys_semctl(int id, int semnum, int cmd, unsigned long arg);
int sys_shmget(int key, size_t size, int flag);
int sys_shmat(int id, uint32_t addr, int flags, uint32_t *out_addr);
int sys_shmdt(uint32_t addr);
int sys_shmctl(int id, int cmd, void *buf);
void sysvipc_shm_fork(int id);
struct task_struct;
void sysvipc_shm_release_task(struct task_struct *task);
void sysvipc_sem_exit(struct task_struct *task);
#endif
