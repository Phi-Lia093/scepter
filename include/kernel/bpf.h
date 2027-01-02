#ifndef KERNEL_BPF_H
#define KERNEL_BPF_H

#include <stdint.h>
#include <stddef.h>

/* Linux bpf(2) command numbers. */
#define BPF_MAP_CREATE          0
#define BPF_MAP_LOOKUP_ELEM     1
#define BPF_MAP_UPDATE_ELEM     2
#define BPF_MAP_DELETE_ELEM     3
#define BPF_MAP_GET_NEXT_KEY    4
#define BPF_PROG_LOAD           5
#define BPF_OBJ_PIN             6
#define BPF_OBJ_GET             7
#define BPF_PROG_ATTACH         8
#define BPF_PROG_DETACH         9
#define BPF_PROG_TEST_RUN       10
#define BPF_PROG_GET_NEXT_ID    11
#define BPF_MAP_GET_NEXT_ID     12
#define BPF_PROG_GET_FD_BY_ID   13
#define BPF_MAP_GET_FD_BY_ID    14
#define BPF_OBJ_GET_INFO_BY_FD  15

#define BPF_MAP_TYPE_HASH       1
#define BPF_MAP_TYPE_ARRAY      2
#define BPF_MAP_TYPE_PROG_ARRAY 3
#define BPF_MAP_TYPE_PERF_EVENT_ARRAY 4
#define BPF_MAP_TYPE_PERCPU_HASH 5
#define BPF_MAP_TYPE_PERCPU_ARRAY 6

#define BPF_PROG_TYPE_SOCKET_FILTER 1
#define BPF_PROG_TYPE_KPROBE        2
#define BPF_PROG_TYPE_SCHED_CLS     3
#define BPF_PROG_TYPE_SCHED_ACT     4
#define BPF_PROG_TYPE_TRACEPOINT    5
#define BPF_PROG_TYPE_XDP           6
#define BPF_PROG_TYPE_CGROUP_SKB    8

#define BPF_ANY     0
#define BPF_NOEXIST 1
#define BPF_EXIST   2

/* eBPF instruction encoding (8 bytes). */
struct bpf_insn {
    uint8_t  code;
    uint8_t  dst_reg:4;
    uint8_t  src_reg:4;
    int16_t  off;
    int32_t  imm;
};

struct bpf_prog;

int sys_bpf(int cmd, void *attr, unsigned int size);
int bpf_close_obj(void *obj);
int bpf_obj_is_prog(void *obj);
/* Run a loaded socket-filter program over packet bytes.  Returns >=0 accepted
 * length (0 drops), or negative on error. */
int bpf_prog_run(void *prog, const uint8_t *data, uint32_t len);
void *bpf_prog_from_fd(int fd);
void *bpf_map_from_fd(int fd);

#endif
