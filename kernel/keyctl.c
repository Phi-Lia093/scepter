/* Minimal Linux key management ABI: in-memory user keys and keyctl subset. */
#include "kernel/keyctl.h"
#include "kernel/sched.h"
#include "uaccess.h"
#include "errno.h"
#include "lib/string.h"
#include "mm/slab.h"
#include "timer.h"
#define MAX_KEYS 32
#define KEY_PAYLOAD 64
typedef struct keyrec { int used,id,revoked,negated; uint32_t uid,gid,perm,expiry; char type[16],desc[32]; size_t len; unsigned char payload[KEY_PAYLOAD]; } keyrec_t;
static keyrec_t keys[MAX_KEYS];
static int next_key_id = 1;
static long copy_str(const char *u, char *out, size_t n){ if(!u)return -EFAULT; for(size_t i=0;i<n;i++){ if(copy_from_user(out+i,u+i,1)<0)return -EFAULT; if(!out[i])return 0;} out[n-1]=0; return -ENAMETOOLONG; }
static keyrec_t *find_key(int id){for(int i=0;i<MAX_KEYS;i++)if(keys[i].used&&keys[i].id==id)return &keys[i];return NULL;}
static keyrec_t *find_key_desc(const char *type,const char *desc){for(int i=0;i<MAX_KEYS;i++)if(keys[i].used&&!strcmp(keys[i].type,type)&&!strcmp(keys[i].desc,desc))return &keys[i];return NULL;}
static long key_state_error(keyrec_t *k){
    if(!k)return -ENOKEY;
    if(k->revoked)return -EKEYREVOKED;
    if(k->expiry && (int32_t)(timer_get_ticks()-k->expiry)>=0)return -EKEYEXPIRED;
    if(k->negated)return -ENOKEY;
    return 0;
}
long sys_add_key(const char *utype,const char *udesc,const void *upayload,size_t plen,int ringid){
    (void)ringid; char typ[16],desc[32]; long r=copy_str(utype,typ,sizeof(typ)); if(r<0)return r; r=copy_str(udesc,desc,sizeof(desc)); if(r<0)return r;
    if(plen>KEY_PAYLOAD)return -EINVAL; if(plen&&!upayload)return -EFAULT;
    keyrec_t *k=find_key_desc(typ,desc); if(!k){for(int i=0;i<MAX_KEYS;i++)if(!keys[i].used){k=&keys[i];break;}}
    if(!k)return -ENOMEM; if(!k->used){memset(k,0,sizeof(*k));k->used=1;k->id=next_key_id++;k->uid=current->uid;k->gid=current->gid;k->perm=0x3f3f0000u;strncpy(k->type,typ,15);strncpy(k->desc,desc,31);}
    k->len=plen; if(plen&&copy_from_user(k->payload,upayload,plen)<0)return -EFAULT; k->revoked=0; return k->id;
}
long sys_request_key(const char *utype,const char *udesc,const char *ucallout,int ringid){
    (void)ucallout;(void)ringid; char typ[16],desc[32]; long r=copy_str(utype,typ,sizeof(typ)); if(r<0)return r; r=copy_str(udesc,desc,sizeof(desc)); if(r<0)return r;
    keyrec_t *k=find_key_desc(typ,desc); long ke=key_state_error(k); if(ke<0)return ke; return k->id;
}
long sys_keyctl(int cmd,unsigned long a2,unsigned long a3,unsigned long a4,unsigned long a5){
    (void)a4;(void)a5;
    if(cmd==0)return 1; /* default keyring id */
    if(cmd==1)return 1; /* join session keyring */
    if(cmd==14||cmd==18)return 0; /* reqkey keyring/session-to-parent: accepted */
    if(cmd==16)return -EINVAL;    /* ASSUME_AUTHORITY unsupported */
    if(cmd==10)return sys_request_key((const char*)a3,(const char*)a4,NULL,0); /* SEARCH */
    keyrec_t *k=find_key((int)a2); long ke=key_state_error(k);
    if(cmd==6){ /* DESCRIBE */
        if(!k)return -ENOKEY;
        char s[96]; size_t n=0; size_t t=strlen(k->type), d=strlen(k->desc);
        memcpy(s+n,k->type,t); n+=t; s[n++]=';'; memcpy(s+n,k->desc,d); n+=d; s[n++]=';';
        const char *st = k->revoked?"revoked":(k->expiry && (int32_t)(timer_get_ticks()-k->expiry)>=0)?"expired":k->negated?"negative":"instantiated";
        size_t sl=strlen(st); memcpy(s+n,st,sl); n+=sl;
        if((unsigned long)a3<(unsigned long)n)return -ERANGE;
        if(copy_to_user((void*)a3,s,n)<0)return -EFAULT;
        return (long)n;
    }
    if(!k)return -ENOKEY;
    if(cmd==3){ k->revoked=1; return 0; } /* REVOKE */
    if(cmd==4){ if((uint32_t)a3!=(uint32_t)-1)k->uid=(uint32_t)a3; if((uint32_t)a4!=(uint32_t)-1)k->gid=(uint32_t)a4; return 0; }
    if(cmd==5){ k->perm=(uint32_t)a3; return 0; }
    if(cmd==7){ k->len=0; return 0; } /* CLEAR: no keyring contents in this backend */
    if(cmd==8||cmd==9)return 0;      /* LINK/UNLINK: no keyring graph */
    if(cmd==15){ /* SET_TIMEOUT (seconds; 0 clears) */
        uint32_t sec=(uint32_t)a3;
        if(sec==0||sec>0x7fffffffU) k->expiry=0;
        else { uint64_t e=(uint64_t)timer_get_ticks()+(uint64_t)sec*100ULL; k->expiry=e>0xFFFFFFFFULL?0xFFFFFFFFU:(uint32_t)e; }
        return 0;
    }
    if(cmd==17)return 0; /* GET_SECURITY: empty label */
    if(ke<0)return ke;
    if(cmd==2||cmd==12){ if(a3>KEY_PAYLOAD)return -EINVAL; if(a3&&copy_from_user(k->payload,(void*)a3,(size_t)a3)<0)return -EFAULT; k->len=(size_t)a3; k->negated=0; return 0; }
    if(cmd==13){ k->negated=1; k->len=0; return 0; }
    if(cmd==11){ size_t n=k->len; if(a3&&n>a4)n=a4; if(a3&&n&&copy_to_user((void*)a3,k->payload,n)<0)return -EFAULT; return (long)n; }
    return -ENOSYS;
}
