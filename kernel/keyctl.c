/* Minimal Linux key management ABI: in-memory user keys and keyctl subset. */
#include "kernel/keyctl.h"
#include "kernel/sched.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#define MAX_KEYS 32
#define KEY_PAYLOAD 64
typedef struct keyrec { int used,id,revoked; char type[16],desc[32]; size_t len; unsigned char payload[KEY_PAYLOAD]; } keyrec_t;
static keyrec_t keys[MAX_KEYS];
static int next_key_id = 1;
static long copy_str(const char *u, char *out, size_t n){ if(!u)return -EFAULT; for(size_t i=0;i<n;i++){ if(copy_from_user(out+i,u+i,1)<0)return -EFAULT; if(!out[i])return 0;} out[n-1]=0; return -ENAMETOOLONG; }
static keyrec_t *find_key(int id){for(int i=0;i<MAX_KEYS;i++)if(keys[i].used&&keys[i].id==id)return &keys[i];return NULL;}
static keyrec_t *find_key_desc(const char *type,const char *desc){for(int i=0;i<MAX_KEYS;i++)if(keys[i].used&&!strcmp(keys[i].type,type)&&!strcmp(keys[i].desc,desc))return &keys[i];return NULL;}
long sys_add_key(const char *utype,const char *udesc,const void *upayload,size_t plen,int ringid){
    (void)ringid; char typ[16],desc[32]; long r=copy_str(utype,typ,sizeof(typ)); if(r<0)return r; r=copy_str(udesc,desc,sizeof(desc)); if(r<0)return r;
    if(plen>KEY_PAYLOAD)return -EINVAL; if(plen&&!upayload)return -EFAULT;
    keyrec_t *k=find_key_desc(typ,desc); if(!k){for(int i=0;i<MAX_KEYS;i++)if(!keys[i].used){k=&keys[i];break;}}
    if(!k)return -ENOMEM; if(!k->used){memset(k,0,sizeof(*k));k->used=1;k->id=next_key_id++;strncpy(k->type,typ,15);strncpy(k->desc,desc,31);}
    k->len=plen; if(plen&&copy_from_user(k->payload,upayload,plen)<0)return -EFAULT; k->revoked=0; return k->id;
}
long sys_request_key(const char *utype,const char *udesc,const char *ucallout,int ringid){
    (void)ucallout;(void)ringid; char typ[16],desc[32]; long r=copy_str(utype,typ,sizeof(typ)); if(r<0)return r; r=copy_str(udesc,desc,sizeof(desc)); if(r<0)return r;
    keyrec_t *k=find_key_desc(typ,desc); if(!k)return -ENOKEY; return k->id;
}
long sys_keyctl(int cmd,unsigned long a2,unsigned long a3,unsigned long a4,unsigned long a5){
    (void)a4;(void)a5;
    if(cmd==0)return 1; /* default keyring id */
    if(cmd==1)return 1; /* join session keyring */
    keyrec_t *k=find_key((int)a2); if(!k)return -ENOKEY;
    if(cmd==2){ if(a3>KEY_PAYLOAD)return -EINVAL; if(a3&&copy_from_user(k->payload,(void*)a3,(size_t)a3)<0)return -EFAULT; k->len=(size_t)a3; return 0; }
    if(cmd==3){ k->revoked=1; return 0; }
    if(cmd==4||cmd==5||cmd==8||cmd==9||cmd==12||cmd==13||cmd==14||cmd==17)return 0;
    if(cmd==6){ char s[80]; size_t n=0; size_t t=strlen(k->type), d=strlen(k->desc); memcpy(s+n,k->type,t); n+=t; s[n++]=';'; memcpy(s+n,k->desc,d); n+=d; s[n++]=';'; const char *st=k->revoked?"revoked":"instantiated"; size_t sl=strlen(st); memcpy(s+n,st,sl); n+=sl; if((unsigned long)a3<(unsigned long)n)return -ERANGE; if(copy_to_user((void*)a3,s,n)<0)return -EFAULT; return (long)n; }
    if(cmd==7)return 0;
    if(cmd==10){ /* SEARCH: a3 type, a4 desc, a5 ring id */ return sys_request_key((const char*)a3,(const char*)a4,NULL,0); }
    if(cmd==11){ if(k->revoked)return -EKEYREVOKED; size_t n=k->len; if(a3&&n>a4)n=a4; if(a3&&n&&copy_to_user((void*)a3,k->payload,n)<0)return -EFAULT; return (long)n; }
    return -ENOSYS;
}
