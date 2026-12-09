// The daemon samples per-task CPU usage and wakeup relations, and asks a solver for a
// task -> CPU assignment that minimises:
//   * load imbalance            sum_c  L_c^2 / 256
//   * SMT sibling contention    sum_pairs L_c * L_s / 512   (busy siblings share a core)
//   * migration (cache warmth)  load_i/8 to the SMT sibling, load_i/2 elsewhere
//   * waker/wakee separation    bonus for partners on the same physical core
// All loads are in 1/256 CPU units, all arithmetic is 32-bit integer without division.
// AIE-ML tiles have no divider and no fp.
#ifndef PLACE_H
#define PLACE_H

#include <stdint.h>

constexpr uint32_t PL_MAX_TASKS = 256;
constexpr uint32_t PL_MAX_CPUS = 16;
constexpr uint8_t PL_NO_CPU = 0xff;
constexpr int16_t PL_NO_PARTNER = -1;

constexpr uint32_t PL_MAX_LOG2_ITERS = 24;

constexpr uint32_t PL_LOAD_SHIFT = 8;
constexpr uint32_t PL_LOAD_SCALE = 1u << PL_LOAD_SHIFT;
constexpr uint32_t PL_LOAD_MAX = PL_LOAD_SCALE - 1;

constexpr uint32_t PL_PROBLEM_SIZE = 2048;
constexpr uint32_t PL_RESULT_SIZE = 512;

enum pl_magic : uint32_t {
    PL_PROBLEM_MAGIC = 0x504c5052u,
    PL_RESULT_MAGIC = 0x504c5253u,
};

typedef struct {
    uint32_t magic;
    uint32_t ntasks;
    uint32_t ncpus;
    uint32_t log2_iters;
    uint32_t seed;
    uint32_t temp0;
    uint32_t reserved[2];
    // SMT sibling of each CPU, or the CPU itself if it has none.
    uint8_t sibling[PL_MAX_CPUS];
    uint8_t load[PL_MAX_TASKS];
    uint8_t prev_cpu[PL_MAX_TASKS];
    int16_t partner[PL_MAX_TASKS];
} pl_problem_t;

typedef struct {
    uint32_t magic;
    uint32_t chain;
    // Cost of leaving every task where it last ran.
    int32_t cost_initial;
    int32_t cost_best;
    uint32_t accepted;
    uint32_t iters;
    uint32_t reserved[2];
    uint8_t cpu[PL_MAX_TASKS];
} pl_result_t;

static_assert(sizeof(pl_problem_t) <= PL_PROBLEM_SIZE, "problem too big");
static_assert(sizeof(pl_result_t) <= PL_RESULT_SIZE, "result too big");

#ifdef __cplusplus
extern "C" {
#endif
// Runs one annealing chain on the pl_problem_t in `problem` and writes a pl_result_t to `out_result`.
void pl_solve(const uint8_t* problem, uint8_t* out_result, int32_t chain);
#ifdef __cplusplus
}
#endif

#endif
