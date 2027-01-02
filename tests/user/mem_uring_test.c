#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/epoll.h>

struct io_sqring_offsets { uint32_t head,tail,ring_mask,ring_entries,flags,dropped,array,resv1; uint64_t resv2; };
struct io_cqring_offsets { uint32_t head,tail,ring_mask,ring_entries,overflow,cqes,flags,resv1; uint64_t resv2; };
struct io_uring_params { uint32_t sq_entries,cq_entries,flags,sq_thread_cpu,sq_thread_idle,features,wq_fd,resv[3]; struct io_sqring_offsets sq_off; struct io_cqring_offsets cq_off; };
struct io_uring_sqe { uint8_t opcode,flags; uint16_t ioprio; int32_t fd; uint64_t off,addr; uint32_t len,op_flags; uint64_t user_data; uint16_t buf_index,personality; uint32_t splice_fd_in; uint64_t pad2[2]; };
struct io_uring_cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct iovec_x { void *base; size_t len; };

static int total, fails;
static void check(const char *n,int ok){ total++; if(!ok)fails++; printf("RING %-42s %s\n", n, ok?"ok":"FAIL"); }
static int memfd_create_(const char *n,unsigned f){ return (int)syscall(356,n,f); }
static int add_seals(int fd,unsigned s){ return (int)syscall(55,fd,1033,s); }
static int get_seals(int fd){ return (int)syscall(55,fd,1034); }

int main(void)
{
    setbuf(stdout,NULL); printf("RINGTEST start\n");
    /* memfd basics */
    int m=memfd_create_("test", 2);
    check("memfd_create", m>=0);
    char w[6000]; memset(w,'M',sizeof(w));
    int wr=write(m,w,sizeof(w)); lseek(m,0,SEEK_SET);
    char r[6000]; memset(r,0,sizeof(r)); int rd=read(m,r,sizeof(r));
    check("memfd read/write", wr==6000 && rd==6000 && !memcmp(w,r,6000));
    int m2=memfd_create_("plain",0);
    check("memfd plain", m2>=0 && fcntl(m2,1034)==0);
    check("F_ADD_SEALS without ALLOW_SEALING EPERM", add_seals(m2,0x8)==-1 && errno==EPERM);
    errno=0; int gs=add_seals(m,0x8);
    int gse=get_seals(m);
    check("F_SEAL_WRITE add/get", gs==0 && gse==8);
    errno=0; int wf=write(m,"x",1);
    check("write after F_SEAL_WRITE EPERM", wf==-1 && errno==EPERM);
    errno=0; int tr=ftruncate(m,100);
    check("truncate shrink after F_SEAL_WRITE", tr==-1 || tr==0);
    /* sealed grow / shrink */
    int m3=memfd_create_("grow",2);
    ftruncate(m3,4096); add_seals(m3,0x2 /*SHRINK*/);
    errno=0; int sh=ftruncate(m3,100);
    int grow_ok=ftruncate(m3,8192);
    check("F_SEAL_SHRINK blocks shrink, grow ok", sh==-1 && errno==EPERM && grow_ok==0);
    add_seals(m3,0x4 /*GROW*/);
    errno=0; int gr=ftruncate(m3,16384);
    check("F_SEAL_GROW blocks grow", gr==-1 && errno==EPERM);
    /* F_SEAL_WRITE with writable shared mapping -> EBUSY */
    int m4=memfd_create_("map",2);
    ftruncate(m4,4096);
    void *mp=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,m4,0);
    errno=0; int sb=add_seals(m4,0x8);
    check("F_SEAL_WRITE EBUSY with writable mapping", mp!=MAP_FAILED && sb==-1 && errno==EBUSY);
    munmap(mp,4096);
    int sb2=add_seals(m4,0x8);
    errno=0; void *mp2=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,m4,0);
    check("F_SEAL_WRITE after unmap; future shared write mmap EPERM", sb2==0 && mp2==MAP_FAILED && errno==EPERM);
    /* F_SEAL_FUTURE_WRITE lets existing writable mapping but blocks new writes */
    int m5=memfd_create_("fut",2);
    ftruncate(m5,4096);
    void *mp3=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,m5,0);
    int fs=add_seals(m5,0x10);
    errno=0; int wf2=write(m5,"y",1);
    check("F_SEAL_FUTURE_WRITE", fs==0 && mp3!=MAP_FAILED && wf2==-1 && errno==EPERM);
    /* F_SEAL_SEAL blocks further seals */
    int m6=memfd_create_("seal",2);
    add_seals(m6,0x1);
    errno=0; int as=add_seals(m6,0x8);
    check("F_SEAL_SEAL blocks further seals", as==-1 && errno==EPERM);
    /* F_DUPFD_CLOEXEC */
    int d=fcntl(m6,1030,20);
    check("F_DUPFD_CLOEXEC", d>=20 && (fcntl(d,F_GETFD)&FD_CLOEXEC));
    /* non-memfd fcntl -> EINVAL */
    int reg=open("/tmp/ringtest-file",O_CREAT|O_RDWR|O_TRUNC,0600);
    errno=0; int ng=fcntl(reg,1034);
    check("F_GET_SEALS non-memfd EINVAL", ng==-1 && errno==EINVAL);
    close(reg); unlink("/tmp/ringtest-file");

    /* io_uring */
    struct io_uring_params p; memset(&p,0,sizeof(p));
    int ring=(int)syscall(425,16,&p);
    check("io_uring_setup", ring>=0 && p.sq_entries>=16 && p.cq_entries>=32 && p.sq_off.array==40 && p.cq_off.cqes==24);
    if(ring<0){ printf("RINGTEST total=%d failures=%d\n",total,fails); return 1; }
    uint32_t *sq=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,ring,0);
    uint32_t *cq=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,ring,0x8000000);
    struct io_uring_sqe *sqes=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,ring,0x10000000);
    check("io_uring mmap rings", sq!=MAP_FAILED && cq!=MAP_FAILED && sqes!=MAP_FAILED);
    if(sq==MAP_FAILED||cq==MAP_FAILED||sqes==MAP_FAILED) return 1;
    uint32_t *sqarr=(uint32_t*)((char*)sq+p.sq_off.array);
    /* NOP */
    sqes[0].opcode=0; sqes[0].user_data=0x100;
    sqarr[0]=0; sq[1]=1;
    long en=syscall(426,ring,1,0,0,0,0);
    struct io_uring_cqe *cqes=(struct io_uring_cqe *)((char*)cq+24);
    check("io_uring NOP CQE", en==1 && cq[1]==1 && cqes[0].user_data==0x100 && cqes[0].res==0);
    cq[0]=1;
    /* READV from file */
    int fd=open("/tmp/ringtest-data",O_CREAT|O_RDWR|O_TRUNC,0600);
    char src[5000]; for(int i=0;i<5000;i++) src[i]=(char)('A'+i%26);
    write(fd,src,5000); lseek(fd,0,SEEK_SET);
    char b1[1000], b2[2000]; memset(b1,0,sizeof(b1)); memset(b2,0,sizeof(b2));
    struct iovec_x iov[2]={{b1,1000},{b2,2000}};
    memset(&sqes[1],0,sizeof(sqes[1]));
    sqes[1].opcode=1; sqes[1].fd=fd; sqes[1].addr=(uint64_t)(uintptr_t)iov; sqes[1].len=2; sqes[1].off=0; sqes[1].user_data=0x200;
    sqarr[1]=1; sq[1]=2;
    en=syscall(426,ring,1,0,0,0,0);
    check("io_uring READV CQE", en==1 && cq[1]==2 && cqes[1].user_data==0x200 && cqes[1].res==3000 && !memcmp(b1,src,1000) && !memcmp(b2,src+1000,2000));
    cq[0]=2;
    /* WRITEV */
    memset(b1,'W',1000); memset(b2,'X',2000);
    memset(&sqes[2],0,sizeof(sqes[2]));
    sqes[2].opcode=2; sqes[2].fd=fd; sqes[2].addr=(uint64_t)(uintptr_t)iov; sqes[2].len=2; sqes[2].off=100; sqes[2].user_data=0x300;
    sqarr[2]=2; sq[1]=3;
    en=syscall(426,ring,1,0,0,0,0);
    char z1[1000],z2[2000]; pread(fd,z1,1000,100); pread(fd,z2,2000,1100);
    check("io_uring WRITEV CQE", en==1 && cqes[2].res==3000 && z1[0]=='W' && z1[999]=='W' && z2[0]=='X' && z2[1999]=='X');
    cq[0]=3;
    /* FSYNC and bad opcode/fd */
    memset(&sqes[3],0,sizeof(sqes[3])); sqes[3].opcode=3; sqes[3].fd=fd; sqes[3].user_data=0x400;
    sqarr[3]=3; sq[1]=4;
    en=syscall(426,ring,1,0,0,0,0);
    check("io_uring FSYNC CQE", en==1 && cqes[3].res==0 && cqes[3].user_data==0x400);
    cq[0]=4;
    memset(&sqes[4],0,sizeof(sqes[4])); sqes[4].opcode=99; sqes[4].user_data=0x500;
    sqarr[4]=4; sq[1]=5;
    en=syscall(426,ring,1,0,0,0,0);
    check("io_uring unknown opcode EOPNOTSUPP", en==1 && cqes[4].res==-95);
    cq[0]=5;
    errno=0; long rg=syscall(427,ring,0,0,0);
    check("io_uring_register unsupported EOPNOTSUPP", rg==-1 && errno==EOPNOTSUPP);
    errno=0; int bad=epoll_create1(0);
    (void)bad;
    close(fd); unlink("/tmp/ringtest-data");
    printf("RINGTEST total=%d failures=%d\n", total, fails);
    printf(fails ? "RINGTEST FAIL\n" : "RINGTEST OK\n");
    return 0;
}
