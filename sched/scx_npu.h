#ifndef SCX_NPU_H
#define SCX_NPU_H

// The BPF side gets these types from vmlinux.h.
#ifndef __bpf__
#include <linux/types.h>
#endif

#define NPU_MAX_TRACKED 8192

struct npu_task_stat {
    __u64 sum_exec_ns;
    __u64 base_exec_ns;
    __s32 last_cpu;
    __u32 waker_pid;
    __u32 nr_cpus_allowed;
    __u32 pad;
};

struct npu_advice {
    __s32 cpu;
};

#endif
