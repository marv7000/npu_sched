// SPDX-License-Identifier: GPL-2.0
#include <scx/common.bpf.h>

#include "scx_npu.h"

enum : u64 {
    NSEC_PER_MSEC = 1000000,
    SLICE_NS = 5 * NSEC_PER_MSEC,
    SHARED_DSQ = 0,
};

char _license[] SEC("license") = "GPL";

UEI_DEFINE(uei);

struct {
    __uint(type, BPF_MAP_TYPE_LRU_HASH);
    __uint(max_entries, NPU_MAX_TRACKED);
    __type(key, u32);
    __type(value, struct npu_task_stat);
} task_stats SEC(".maps");

struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, NPU_MAX_TRACKED);
    __type(key, u32);
    __type(value, struct npu_advice);
} advice SEC(".maps");

static u64 vtime_now;

static struct npu_task_stat* stat_of(struct task_struct* p)
{
    u32 pid = p->pid;
    struct npu_task_stat* s = bpf_map_lookup_elem(&task_stats, &pid);
    if (s)
        return s;

    // Another CPU may have created the entry meanwhile.
    // BPF_NOEXIST keeps its counters, and the lookup below finds whichever entry won.
    struct npu_task_stat init = { .last_cpu = -1 };
    bpf_map_update_elem(&task_stats, &pid, &init, BPF_NOEXIST);

    return bpf_map_lookup_elem(&task_stats, &pid);
}

s32 BPF_STRUCT_OPS(npu_select_cpu, struct task_struct* p, s32 prev_cpu, u64 wake_flags)
{
    struct task_struct* waker = bpf_get_current_task_btf();
    struct npu_task_stat* s = stat_of(p);
    if (s && waker->pid && waker->pid != p->pid)
        s->waker_pid = waker->pid;

    u32 pid = p->pid;
    struct npu_advice* a = bpf_map_lookup_elem(&advice, &pid);
    if (a) {
        // The daemon may rewrite the advice at any moment.
        // We read it once and stick with that value.
        s32 advised = a->cpu;
        if (advised >= 0 && bpf_cpumask_test_cpu(advised, p->cpus_ptr)
            && scx_bpf_test_and_clear_cpu_idle(advised)) {
            scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SLICE_NS, 0);
            return advised;
        }
    }

    bool is_idle = false;
    s32 cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
    if (is_idle)
        scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, SLICE_NS, 0);

    return cpu;
}

void BPF_STRUCT_OPS(npu_enqueue, struct task_struct* p, u64 enq_flags)
{
    // A long sleeper only gets to bank one slice of credit.
    u64 vtime = p->scx.dsq_vtime;
    if (time_before(vtime, vtime_now - SLICE_NS))
        vtime = vtime_now - SLICE_NS;

    scx_bpf_dsq_insert_vtime(p, SHARED_DSQ, SLICE_NS, vtime, enq_flags);
}

void BPF_STRUCT_OPS(npu_dispatch, s32 cpu, struct task_struct* prev)
{
    scx_bpf_dsq_move_to_local(SHARED_DSQ, 0);
}

void BPF_STRUCT_OPS(npu_running, struct task_struct* p)
{
    if (time_before(vtime_now, p->scx.dsq_vtime))
        vtime_now = p->scx.dsq_vtime;
}

void BPF_STRUCT_OPS(npu_stopping, struct task_struct* p, bool runnable)
{
    u64 used = SLICE_NS > p->scx.slice ? SLICE_NS - p->scx.slice : 0;
    p->scx.dsq_vtime += scale_by_task_weight_inverse(p, used);

    struct npu_task_stat* s = stat_of(p);
    if (s) {
        s->sum_exec_ns = p->se.sum_exec_runtime;
        s->last_cpu = scx_bpf_task_cpu(p);
        s->nr_cpus_allowed = p->nr_cpus_allowed;
    }
}

void BPF_STRUCT_OPS(npu_enable, struct task_struct* p)
{
    p->scx.dsq_vtime = vtime_now;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(npu_init)
{
    return scx_bpf_create_dsq(SHARED_DSQ, NUMA_NO_NODE);
}

void BPF_STRUCT_OPS(npu_exit, struct scx_exit_info* ei)
{
    UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(npu_ops,
    .select_cpu = (void*)npu_select_cpu,
    .enqueue = (void*)npu_enqueue,
    .dispatch = (void*)npu_dispatch,
    .running = (void*)npu_running,
    .stopping = (void*)npu_stopping,
    .enable = (void*)npu_enable,
    .init = (void*)npu_init,
    .exit = (void*)npu_exit,
    .name = "npu");
