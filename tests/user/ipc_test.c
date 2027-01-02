#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#ifndef MSG_COPY
#define MSG_COPY 040000
#endif
#ifndef SHM_REMAP
#define SHM_REMAP 040000
#endif
#ifndef SHM_EXEC
#define SHM_EXEC 0100000
#endif
#ifndef SHM_LOCK
#define SHM_LOCK 11
#define SHM_UNLOCK 12
#define SHM_STAT 13
#define SHM_INFO 14
#define SHM_STAT_ANY 15
#define SHM_LOCKED 02000
#define SHM_DEST 01000
#endif
union semun { int val; struct semid_ds *buf; unsigned short *array; };
struct msgbuf_x { long mtype; char mtext[64]; };
static int total, fails;
static void check(const char *n, int ok) { total++; if(!ok) fails++; printf("IPC %-40s %s\n", n, ok ? "ok" : "FAIL"); }
static uint64_t now_ms(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000; }

static void test_msg(void)
{
    key_t k = 0x51a00001;
    int q = msgget(k, IPC_CREAT | 0600);
    check("msgget create", q >= 0);
    struct msgbuf_x m;
    m.mtype = 2; strcpy(m.mtext, "first");
    int r1 = msgsnd(q, &m, 5, 0);
    m.mtype = 1; strcpy(m.mtext, "second");
    int r2 = msgsnd(q, &m, 6, 0);
    m.mtype = 3; strcpy(m.mtext, "third");
    int r3 = msgsnd(q, &m, 5, 0);
    struct msgbuf_x r; memset(&r, 0, sizeof(r));
    ssize_t a = msgrcv(q, &r, sizeof(r.mtext), 0, 0);
    check("msgsnd/msgrcv FIFO + type", r1==0 && r2==0 && r3==0 && a==5 && r.mtype==2 && !strcmp(r.mtext,"first"));
    /* positive type */
    a = msgrcv(q, &r, sizeof(r.mtext), 3, 0);
    check("msgrcv positive type", a==5 && r.mtype==3 && !strcmp(r.mtext,"third"));
    /* negative type: lowest <= abs */
    m.mtype = 5; strcpy(m.mtext, "five"); msgsnd(q,&m,4,0);
    m.mtype = 1; strcpy(m.mtext, "one"); msgsnd(q,&m,3,0);
    a = msgrcv(q, &r, sizeof(r.mtext), -4, 0);
    check("msgrcv negative picks lowest", a==6 && r.mtype==1 && !strcmp(r.mtext,"second"));
    /* E2BIG / MSG_NOERROR */
    errno=0; a = msgrcv(q, &r, 2, 0, IPC_NOWAIT);
    int e2 = errno;
    a = msgrcv(q, &r, 2, 0, MSG_NOERROR|IPC_NOWAIT);
    check("MSG_NOERROR truncation vs E2BIG", e2==E2BIG && a==2 && !strncmp(r.mtext,"fi",2));
    /* MSG_EXCEPT */
    m.mtype = 7; strcpy(m.mtext,"seven"); msgsnd(q,&m,5,0);
    m.mtype = 8; strcpy(m.mtext,"eight"); msgsnd(q,&m,5,0);
    errno=0; a = msgrcv(q, &r, sizeof(r.mtext), 8, MSG_EXCEPT|IPC_NOWAIT);
    check("MSG_EXCEPT", a==3 && r.mtype==1 && !strncmp(r.mtext,"one",3));
    /* MSG_COPY nth without removing */
    m.mtype = 9; strcpy(m.mtext,"nine"); msgsnd(q,&m,4,0);
    a = msgrcv(q, &r, sizeof(r.mtext), 0, MSG_COPY|IPC_NOWAIT);
    ssize_t b = msgrcv(q, &r, sizeof(r.mtext), 1, MSG_COPY|IPC_NOWAIT);
    ssize_t c = msgrcv(q, &r, sizeof(r.mtext), 2, MSG_COPY|IPC_NOWAIT);
    ssize_t d = msgrcv(q, &r, sizeof(r.mtext), 9, MSG_COPY|IPC_NOWAIT);
    int de = errno;
    check("MSG_COPY ordinal no removal", a==5 && b==5 && c==4 && d==-1 && de==ENOMSG);
    struct msqid_ds ds; memset(&ds,0,sizeof(ds));
    int st = msgctl(q, IPC_STAT, &ds);
    check("msg IPC_STAT qnum/cbytes", st==0 && ds.msg_qnum>=2 && ds.msg_cbytes>=9 && ds.msg_perm.mode==0600);
    int idx = 0; /* find our queue index via MSG_STAT scan */
    int found = -1;
    for (int i=0;i<32;i++){ struct msqid_ds t; memset(&t,0,sizeof(t)); int x=msgctl(i, MSG_STAT, &t); if(x==q){found=i;break;} }
    check("MSG_STAT index returns id", found>=0);
    struct msginfo mi; memset(&mi,0,sizeof(mi));
    long inf = msgctl(0, MSG_INFO, (struct msqid_ds *)&mi);
    check("MSG_INFO", inf>=0 && mi.msgmax==8192);
    /* MSGMAX EINVAL */
    char big[9000]; memset(big,0,sizeof(big)); *(long*)big=1;
    errno=0; ssize_t bs = msgsnd(q, big, 8193, IPC_NOWAIT);
    check("MSGMAX limit", bs==-1 && errno==EINVAL);
    /* NOWAIT empty -> ENOMSG */
    msgctl(q, IPC_RMID, NULL);
    int q2 = msgget(0x51a00002, IPC_CREAT|0600);
    errno=0; ssize_t em = msgrcv(q2, &r, sizeof(r.mtext), 0, IPC_NOWAIT);
    check("empty msgrcv ENOMSG", em==-1 && errno==ENOMSG);
    /* blocking send when full then receive wakes */
    int q3 = msgget(0x51a00003, IPC_CREAT|0600);
    struct msqid_ds full; msgctl(q3, IPC_STAT, &full);
    pid_t p = fork();
    if (p == 0) {
        struct msgbuf_x sm; sm.mtype=1;
        for(int i=0;i<3;i++){ memset(sm.mtext,'a'+i,5); if(msgsnd(q3,&sm,5,0)<0)_exit(3); }
        _exit(0);
    }
    usleep(20000);
    msgrcv(q3,&r,sizeof(r.mtext),0,0);
    usleep(20000);
    msgrcv(q3,&r,sizeof(r.mtext),0,0);
    msgrcv(q3,&r,sizeof(r.mtext),0,0);
    int wst=0; waitpid(p,&wst,0);
    check("blocking msgsnd wakes on receive", WIFEXITED(wst) && WEXITSTATUS(wst)==0);
    msgctl(q3, IPC_RMID, NULL);
    msgctl(q2, IPC_RMID, NULL);
}

static void test_sem(void)
{
    key_t k = 0x52a00001;
    int s = semget(k, 2, IPC_CREAT | 0600);
    check("semget", s >= 0);
    union semun u; u.val = 5;
    int sv = semctl(s, 0, SETVAL, u);
    check("SETVAL", sv == 0 && semctl(s, 0, GETVAL) == 5);
    u.array = (unsigned short[]){ 2, 3 };
    int sa = semctl(s, 0, SETALL, u);
    unsigned short ga[2] = {0,0};
    union semun u2; u2.array = ga;
    check("GETALL/SETALL ushort", sa==0 && semctl(s,0,GETALL,u2)==0 && ga[0]==2 && ga[1]==3);
    /* semop positive */
    struct sembuf inc = {0, 1, 0};
    struct sembuf n = {0, -2, 0};
    int so1 = semop(s, &inc, 1);
    int so2 = semop(s, &n, 1);
    check("semop positive/negative", so1==0 && so2==0 && semctl(s,0,GETVAL)==1);
    check("GETPID after semop", semctl(s,0,GETPID)==getpid());
    /* zero-op blocks until value 0 */
    struct sembuf z = {1, -3, 0};
    int rz = semop(s,&z,1); /* value 0 */
    check("semop to zero", rz==0 && semctl(s,1,GETVAL)==0);
    /* zero op when zero succeeds */
    struct sembuf z0 = {1,0,0};
    check("semop zero op at zero", semop(s,&z0,1)==0);
    /* zero-op waiting + GETZCNT, timeout */
    u.val = 1; semctl(s,1,SETVAL,u);
    pid_t p = fork();
    if (p == 0) {
        struct sembuf zw = {1,0,0};
        int r = semop(s,&zw,1);
        _exit(r==0 ? 0 : 3);
    }
    usleep(30000);
    int zc = semctl(s,1,GETZCNT);
    u.val = 0; semctl(s,1,SETVAL,u);
    int st=0; waitpid(p,&st,0);
    check("zero-op blocks + GETZCNT", zc>=1 && WIFEXITED(st) && WEXITSTATUS(st)==0);
    /* negative-op blocking + GETNCNT + timeout */
    u.val = 0; semctl(s,0,SETVAL,u);
    pid_t p2 = fork();
    if (p2 == 0) {
        struct sembuf neg = {0,-1,0};
        struct timespec ts = {0, 50000000};
        errno = 0;
        int r = semtimedop(s,&neg,1,&ts);
        _exit(r==-1 && errno==EAGAIN ? 0 : 4);
    }
    usleep(20000);
    int nc = semctl(s,0,GETNCNT);
    int wst2=0; waitpid(p2,&wst2,0);
    check("semtimedop EAGAIN + GETNCNT", nc>=1 && WIFEXITED(wst2) && WEXITSTATUS(wst2)==0);
    /* SEM_UNDO: value increment undone on exit */
    u.val = 10; semctl(s,0,SETVAL,u);
    pid_t p3 = fork();
    if (p3 == 0) {
        struct sembuf inc = {0, 3, SEM_UNDO};
        if (semop(s,&inc,1)!=0) _exit(5);
        _exit(0);
    }
    int wst3=0; waitpid(p3,&wst3,0);
    check("SEM_UNDO applied on exit", semctl(s,0,GETVAL)==10);
    /* SEMVMX & permissions */
    u.val = 32767; semctl(s,1,SETVAL,u);
    struct sembuf over = {1,1,0};
    errno=0; int ov = semop(s,&over,1);
    check("SEMVMX ERANGE", ov==-1 && errno==ERANGE);
    struct semid_ds sd; memset(&sd,0,sizeof(sd));
    int gs = semctl(s,0,IPC_STAT,(union semun){.buf=&sd});
    check("sem IPC_STAT nsems/mode", gs==0 && sd.sem_nsems==2 && sd.sem_perm.mode==0600);
    struct seminfo si; memset(&si,0,sizeof(si));
    long inf = semctl(0,0,IPC_INFO,(union semun){.buf=(struct semid_ds*)&si});
    check("SEM_INFO/IPC_INFO", inf>=0 && si.semvmx==32767);
    semctl(s,0,IPC_RMID);
    pid_t p4 = fork();
    if (p4 == 0) {
        usleep(30000);
        u.val=0;
        _exit(0);
    }
    semctl(s,0,SETVAL,u);
    int st4=0; waitpid(p4,&st4,0);
    check("sem IPC_RMID", semctl(s,0,GETVAL)==-1);
}

static void test_shm(void)
{
    key_t k = 0x53a00001;
    int id = shmget(k, 100, IPC_CREAT | 0600);
    check("shmget non-page size", id >= 0);
    struct shmid_ds ds; memset(&ds,0,sizeof(ds));
    int st = shmctl(id, IPC_STAT, &ds);
    check("shm IPC_STAT exact segsz", st==0 && ds.shm_segsz==100);
    char *p = shmat(id, NULL, 0);
    check("shmat", p != (void*)-1 && p != NULL);
    if (p && p != MAP_FAILED) { strcpy(p, "hello"); }
    /* second attach at fixed address with SHM_REMAP */
    uint32_t target = 0x50000000;
    char *r = shmat(id, (void*)(uintptr_t)target, SHM_REMAP);
    check("SHM_REMAP at fixed address", r == (char*)(uintptr_t)target && !strcmp(r,"hello"));
    /* existing mapping overlap without REMAP -> EINVAL */
    void *bad = shmat(id, (void*)(uintptr_t)target, 0);
    check("shmat overlap without REMAP fails", bad == (void*)-1 && errno==EINVAL);
    errno=0; void *z = shmat(id, NULL, SHM_REMAP);
    check("SHM_REMAP addr0 EINVAL", z==(void*)-1 && errno==EINVAL);
    /* SHM_LOCK / UNLOCK */
    int lk = shmctl(id, SHM_LOCK, NULL);
    struct shmid_ds lds; memset(&lds,0,sizeof(lds)); shmctl(id, IPC_STAT, &lds);
    int ul = shmctl(id, SHM_UNLOCK, NULL);
    check("SHM_LOCK/SHM_UNLOCK + mode", lk==0 && (lds.shm_perm.mode & SHM_LOCKED) && ul==0);
    /* fork shares writes */
    if (p) p[0] = 'A';
    pid_t pid = fork();
    if (pid == 0) { p[1] = 'B'; _exit(0); }
    int wst=0; waitpid(pid,&wst,0);
    check("shm shared across fork", p[1]=='B');
    /* shmdt and RMID while attached keeps name gone; new key creates new seg */
    int d1 = shmdt(r);
    int d2 = shmdt(p);
    int rm = shmctl(id, IPC_RMID, NULL);
    check("shmdt + IPC_RMID", d1==0 && d2==0 && rm==0);
    int id2 = shmget(k, 100, IPC_CREAT|0600);
    check("RMID allows key reuse", id2 >= 0 && id2 != id);
    shmctl(id2, IPC_RMID, NULL);
    /* direct syscall ABI: shmat returns address */
    int did = (int)syscall(395, 0x53a00002, 4096, IPC_CREAT|0600);
    char *da = (char*)syscall(397, did, 0, 0);
    int dd = (int)syscall(398, da);
    int dr = (int)syscall(396, did, IPC_RMID, NULL);
    check("direct shmget/shmat/shmdt/shmctl", did>=0 && (intptr_t)da > 0x1000 && dd==0 && dr==0);
    struct shm_info shi; memset(&shi,0,sizeof(shi));
    long si = shmctl(0, SHM_INFO, (struct shmid_ds*)&shi);
    check("SHM_INFO", si >= 0);
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("IPCTEST start\n");
    test_msg();
    test_sem();
    test_shm();
    printf("IPCTEST total=%d failures=%d\n", total, fails);
    printf(fails ? "IPCTEST FAIL\n" : "IPCTEST OK\n");
    return 0;
}
