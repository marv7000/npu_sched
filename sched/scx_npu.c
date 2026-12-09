#define _GNU_SOURCE
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>

#include "place.h"
#include "scx_npu.h"
#include "scx_npu.skel.h"

static constexpr uint64_t NSEC_PER_MSEC = 1'000'000;
static constexpr unsigned USEC_PER_MSEC = 1'000;
static constexpr double SEC_PER_NSEC = 1e-9;
static constexpr double MSEC_PER_SEC = 1e3;

static constexpr unsigned PERIOD_MS = 50;
static constexpr uint32_t LOG2_ITERS = 16;
static constexpr uint32_t TEMP0 = 64;
static constexpr int NPU_BUDGET_PERIODS = 4;
static constexpr uint32_t SEED_MIX = 2654435761u;

static volatile sig_atomic_t exiting;

static void on_signal(int sig)
{
    (void)sig;
    exiting = 1;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * SEC_PER_NSEC;
}

static int npu_fd = -1;

static bool npu_connect(void)
{
    if (npu_fd >= 0)
        return true;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;

    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", SCX_NPU_SOCKET);
    if (connect(fd, (struct sockaddr*)&sa, sizeof sa) < 0) {
        close(fd);
        return false;
    }

    npu_fd = fd;
    return true;
}

static bool io_full(bool wr, void* buf, size_t n, int timeout_ms)
{
    uint8_t* p = buf;
    double deadline = now_s() + timeout_ms / MSEC_PER_SEC;
    while (n) {
        struct pollfd pfd = { .fd = npu_fd, .events = wr ? POLLOUT : POLLIN };
        int left = (int)((deadline - now_s()) * MSEC_PER_SEC);
        if (left <= 0 || poll(&pfd, 1, left) <= 0)
            return false;

        ssize_t r = wr ? send(npu_fd, p, n, MSG_NOSIGNAL) : recv(npu_fd, p, n, 0);
        if (r <= 0)
            return false;

        p += r;
        n -= (size_t)r;
    }

    return true;
}

static bool npu_solve(const uint8_t* prob, uint8_t* out_result)
{
    if (!npu_connect())
        return false;

    int budget = (int)PERIOD_MS * NPU_BUDGET_PERIODS;
    if (!io_full(true, (void*)prob, PL_PROBLEM_SIZE, budget)
        || !io_full(false, out_result, PL_RESULT_SIZE, budget)) {
        fprintf(stderr, "scx_npu: NPU solver timed out or disconnected\n");
        close(npu_fd);
        npu_fd = -1;
        return false;
    }

    return ((pl_result_t*)out_result)->magic == PL_RESULT_MAGIC;
}

struct sample {
    __u32 pid;
    __u32 waker_pid;
    __u64 dexec;
    __s32 last_cpu;
};

static struct sample samples[NPU_MAX_TRACKED];

static int by_dexec_desc(const void* a, const void* b)
{
    const struct sample *x = a, *y = b;
    if (x->dexec < y->dexec)
        return 1;
    if (x->dexec > y->dexec)
        return -1;
    return 0;
}

// Reads task_stats, computes per-period deltas, resets bases. Returns #runnable samples.
static unsigned sample_tasks(int stats_fd, unsigned ncpus)
{
    // Updating an entry moves it to the head of its hash bucket.
    // Walking the map while updating it can then visit the same entries forever.
    // We collect the keys first and update them afterwards.
    static __u32 keys[NPU_MAX_TRACKED];
    unsigned nkeys = 0;
    const __u32* prev = NULL;
    while (nkeys < NPU_MAX_TRACKED && bpf_map_get_next_key(stats_fd, prev, &keys[nkeys]) == 0) {
        prev = &keys[nkeys];
        nkeys++;
    }

    unsigned n = 0;
    for (unsigned k = 0; k < nkeys; k++) {
        __u32 key = keys[k];
        struct npu_task_stat st;
        if (bpf_map_lookup_elem(stats_fd, &key, &st))
            continue;

        __u64 dexec = st.sum_exec_ns - st.base_exec_ns;
        st.base_exec_ns = st.sum_exec_ns;
        bpf_map_update_elem(stats_fd, &key, &st, BPF_EXIST);

        // Idle tasks and tasks pinned to a subset of CPUs (per-CPU kthreads etc.) can't
        // follow placement advice anyway.
        // On a task's first sample the delta is its whole lifetime, which says nothing
        // about the last period either.
        if (!dexec || st.nr_cpus_allowed < ncpus || st.base_exec_ns == dexec)
            continue;

        samples[n].pid = key;
        samples[n].waker_pid = st.waker_pid;
        samples[n].dexec = dexec;
        samples[n].last_cpu = st.last_cpu;
        n++;
    }

    qsort(samples, n, sizeof *samples, by_dexec_desc);
    return n;
}

static void read_siblings(unsigned ncpus, uint8_t* out_sibling)
{
    for (unsigned c = 0; c < ncpus; c++) {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", c);

        // The list looks like "0-1" or "0,8".
        FILE* f = fopen(path, "r");
        unsigned a = c, b = c;
        if (f) {
            if (fscanf(f, "%u%*[-,]%u", &a, &b) < 2)
                b = a;
            fclose(f);
        }

        out_sibling[c] = (uint8_t)(a == c ? b : a);
        if (out_sibling[c] >= ncpus)
            out_sibling[c] = (uint8_t)c;
    }
}

struct loop_state {
    unsigned ncpus;
    int stats_fd, advice_fd;
    unsigned periods;

    alignas(pl_problem_t) uint8_t prob_buf[PL_PROBLEM_SIZE];
    alignas(pl_result_t) uint8_t res_buf[PL_RESULT_SIZE];
    pl_problem_t* prob;
    pl_result_t* res;

    __u32 advised[PL_MAX_TASKS];
    unsigned nadvised;
};

static void build_problem(struct loop_state* st, unsigned n)
{
    pl_problem_t* prob = st->prob;
    prob->magic = PL_PROBLEM_MAGIC;
    prob->ntasks = n;
    prob->ncpus = st->ncpus;
    prob->log2_iters = LOG2_ITERS;
    prob->seed = (uint32_t)(st->periods * SEED_MIX) | 1;
    prob->temp0 = TEMP0;

    __u64 period_ns = (__u64)PERIOD_MS * NSEC_PER_MSEC;
    for (unsigned i = 0; i < n; i++) {
        __u64 l = samples[i].dexec * PL_LOAD_SCALE / period_ns;
        prob->load[i] = (uint8_t)(l > PL_LOAD_MAX ? PL_LOAD_MAX : l);

        __s32 last = samples[i].last_cpu;
        if (last >= 0 && (unsigned)last < st->ncpus)
            prob->prev_cpu[i] = (uint8_t)last;
        else
            prob->prev_cpu[i] = PL_NO_CPU;

        prob->partner[i] = PL_NO_PARTNER;
        for (unsigned j = 0; j < n; j++) {
            if (samples[j].pid == samples[i].waker_pid && j != i) {
                prob->partner[i] = (int16_t)j;
                break;
            }
        }
    }
}

// Also retracts advice for tasks that dropped out of the top n.
static void publish_advice(struct loop_state* st, unsigned n)
{
    for (unsigned k = 0; k < st->nadvised; k++) {
        bool keep = false;
        for (unsigned i = 0; i < n && !keep; i++)
            keep = samples[i].pid == st->advised[k];
        if (!keep)
            bpf_map_delete_elem(st->advice_fd, &st->advised[k]);
    }

    for (unsigned i = 0; i < n; i++) {
        struct npu_advice a = { .cpu = st->res->cpu[i] };
        bpf_map_update_elem(st->advice_fd, &samples[i].pid, &a, BPF_ANY);
        st->advised[i] = samples[i].pid;
    }
    st->nadvised = n;
}

int main(void)
{
    unsigned ncpus = (unsigned)libbpf_num_possible_cpus();
    if (ncpus > PL_MAX_CPUS) {
        fprintf(stderr, "scx_npu: %u CPUs, solver supports at most %u\n", ncpus, PL_MAX_CPUS);
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    struct scx_npu* skel = SCX_OPS_OPEN(npu_ops, scx_npu);
    SCX_OPS_LOAD(skel, npu_ops, scx_npu, uei);
    struct bpf_link* link = SCX_OPS_ATTACH(skel, npu_ops, scx_npu);

    static struct loop_state st;
    st.ncpus = ncpus;
    st.stats_fd = bpf_map__fd(skel->maps.task_stats);
    st.advice_fd = bpf_map__fd(skel->maps.advice);
    st.prob = (pl_problem_t*)st.prob_buf;
    st.res = (pl_result_t*)st.res_buf;
    read_siblings(ncpus, st.prob->sibling);

    while (!exiting && !UEI_EXITED(skel, uei)) {
        usleep(PERIOD_MS * USEC_PER_MSEC);
        st.periods++;

        unsigned n = sample_tasks(st.stats_fd, ncpus);
        if (n > PL_MAX_TASKS)
            n = PL_MAX_TASKS;

        build_problem(&st, n);
        if (n && npu_solve(st.prob_buf, st.res_buf))
            publish_advice(&st, n);
    }

    bpf_link__destroy(link);
    UEI_REPORT(skel, uei);
    scx_npu__destroy(skel);
    if (npu_fd >= 0)
        close(npu_fd);

    return 0;
}
