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
int sys_semctl(int id, int semnum, int cmd, unsigned long arg);
int sys_shmget(int key, size_t size, int flag);
struct task_struct;
void sysvipc_sem_exit(struct task_struct *task);
#endif
