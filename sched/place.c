#include <stdint.h>

#include "place.h"

// Divisors of the cost model in place.h as shifts since AIE-ML tiles have no divider.
static constexpr uint32_t SMT_SHIFT = 9;
static constexpr uint32_t MIG_SIBLING_SHIFT = 3;
static constexpr uint32_t MIG_OTHER_SHIFT = 1;
static constexpr uint32_t PARTNER_SHIFT = 2;
static constexpr uint32_t PARTNER_BONUS = 8;

// The temperature is 16.16 fixed point.
static constexpr uint32_t TEMP_FRAC_BITS = 16;
static constexpr uint32_t CHAIN_TEMP_SHIFT = 2;
static constexpr uint32_t CHAIN_SEED_MIX = 0x9e3779b9u;
static constexpr uint32_t ACCEPT_RAND_MASK = PL_LOAD_MAX;
static constexpr uint32_t PICK_BITS = 16;

// Working state is static.
// It lives in tile data memory then, rather than on the small stack.
static uint8_t asg[PL_MAX_TASKS];
// Representative CPU of each physical core.
static uint8_t rep[PL_MAX_CPUS];
static int32_t L[PL_MAX_CPUS];
// Tasks whose partner is task `i` are rev_list[rev_start[i] .. rev_start[i + 1])
static uint16_t rev_start[PL_MAX_TASKS + 1];
static uint8_t rev_list[PL_MAX_TASKS];

static inline uint32_t xorshift(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;

    return x;
}

// Uniform integer in [0, n) for n <= 65536, without division.
static inline uint32_t pick(uint32_t* s, uint32_t n)
{
    return ((xorshift(s) >> PICK_BITS) * n) >> PICK_BITS;
}

static inline int32_t sq(int32_t l)
{
    return (int32_t)(((uint32_t)l * (uint32_t)l) >> PL_LOAD_SHIFT);
}

static int32_t core_cost(const pl_problem_t* p, uint32_t r)
{
    uint32_t s = p->sibling[r];
    if (s == r)
        return sq(L[r]);

    return sq(L[r]) + sq(L[s]) + (int32_t)(((uint32_t)L[r] * (uint32_t)L[s]) >> SMT_SHIFT);
}

static int32_t mig_cost(const pl_problem_t* p, uint32_t i, uint32_t c)
{
    uint32_t pc = p->prev_cpu[i];
    if (pc == PL_NO_CPU || pc == c)
        return 0;

    if (rep[pc] == rep[c])
        return p->load[i] >> MIG_SIBLING_SHIFT;
    return p->load[i] >> MIG_OTHER_SHIFT;
}

// Partner bonus for tasks i and j placed on CPUs ci and cj (negative cost = good).
static int32_t pair_cost(const pl_problem_t* p, uint32_t i, uint32_t j, uint32_t ci, uint32_t cj)
{
    if (rep[ci] != rep[cj])
        return 0;

    uint32_t m = p->load[i] < p->load[j] ? p->load[i] : p->load[j];
    return -(int32_t)((m >> PARTNER_SHIFT) + PARTNER_BONUS);
}

static int32_t edges_cost(const pl_problem_t* p, uint32_t i, uint32_t c)
{
    int32_t cost = 0;
    int32_t j = p->partner[i];
    if (j >= 0 && (uint32_t)j != i)
        cost += pair_cost(p, i, (uint32_t)j, c, asg[j]);

    for (uint32_t k = rev_start[i]; k < rev_start[i + 1]; k++) {
        uint32_t w = rev_list[k];
        if (w != i)
            cost += pair_cost(p, w, i, asg[w], c);
    }

    return cost;
}

// Cost change of moving task i from asg[i] to CPU b.
static int32_t delta_move(const pl_problem_t* p, uint32_t i, uint32_t b)
{
    uint32_t a = asg[i], ra = rep[a], rb = rep[b];
    int32_t before = core_cost(p, ra) + (rb != ra ? core_cost(p, rb) : 0);

    L[a] -= p->load[i];
    L[b] += p->load[i];
    int32_t after = core_cost(p, ra) + (rb != ra ? core_cost(p, rb) : 0);
    L[b] -= p->load[i];
    L[a] += p->load[i];

    return after - before + mig_cost(p, i, b) - mig_cost(p, i, a) + edges_cost(p, i, b) - edges_cost(p, i, a);
}

static void setup(const pl_problem_t* p)
{
    uint32_t n = p->ntasks;
    for (uint32_t c = 0; c < p->ncpus; c++) {
        uint32_t s = p->sibling[c];
        rep[c] = (uint8_t)(s < c ? s : c);
    }

    // Reverse partner lists.
    for (uint32_t i = 0; i <= n; i++)
        rev_start[i] = 0;
    for (uint32_t i = 0; i < n; i++)
        if (p->partner[i] >= 0)
            rev_start[p->partner[i] + 1]++;
    for (uint32_t i = 0; i < n; i++)
        rev_start[i + 1] += rev_start[i];

    uint16_t fill[PL_MAX_TASKS];
    for (uint32_t i = 0; i < n; i++)
        fill[i] = rev_start[i];
    for (uint32_t i = 0; i < n; i++)
        if (p->partner[i] >= 0)
            rev_list[fill[p->partner[i]]++] = (uint8_t)i;
}

static int32_t full_cost(const pl_problem_t* p)
{
    for (uint32_t c = 0; c < p->ncpus; c++)
        L[c] = 0;
    for (uint32_t i = 0; i < p->ntasks; i++)
        L[asg[i]] += p->load[i];

    // Only the representative counts a physical core, or SMT pairs would be counted twice.
    int32_t cost = 0;
    for (uint32_t c = 0; c < p->ncpus; c++)
        if (rep[c] == c)
            cost += core_cost(p, c);

    for (uint32_t i = 0; i < p->ntasks; i++) {
        cost += mig_cost(p, i, asg[i]);
        int32_t j = p->partner[i];
        if (j >= 0 && (uint32_t)j != i)
            cost += pair_cost(p, i, (uint32_t)j, asg[i], asg[j]);
    }

    return cost;
}

void pl_solve(const uint8_t* problem, uint8_t* out_result, int32_t chain)
{
    const pl_problem_t* p = (const pl_problem_t*)problem;
    pl_result_t* r = (pl_result_t*)out_result;
    uint32_t n = p->ntasks, nc = p->ncpus;

    // The magic stays 0 if we reject the problem below.
    r->magic = 0;
    r->chain = (uint32_t)chain;
    r->reserved[0] = 0;
    r->reserved[1] = 0;
    if (p->magic != PL_PROBLEM_MAGIC || n > PL_MAX_TASKS || nc == 0 || nc > PL_MAX_CPUS
        || p->log2_iters > PL_MAX_LOG2_ITERS)
        return;

    setup(p);

    uint32_t rr = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t pc = p->prev_cpu[i];
        if (pc >= nc) {
            pc = rr;
            if (++rr == nc)
                rr = 0;
        }
        asg[i] = (uint8_t)pc;
        r->cpu[i] = (uint8_t)pc;
    }
    int32_t cost = full_cost(p), best = cost;
    r->cost_initial = cost;

    // xorshift never leaves 0, any other seed is fine.
    uint32_t rng = p->seed ^ (CHAIN_SEED_MIX * (uint32_t)(chain + 1));
    if (!rng)
        rng = 1;

    uint32_t t = (p->temp0 + ((uint32_t)chain << CHAIN_TEMP_SHIFT)) << TEMP_FRAC_BITS;
    uint32_t dt = t >> p->log2_iters;
    uint32_t iters = 1u << p->log2_iters, accepted = 0;

    for (uint32_t k = 0; k < iters && n; k++, t -= dt) {
        uint32_t i = pick(&rng, n);
        uint32_t b = pick(&rng, nc);
        if (b == asg[i] || !p->load[i])
            continue;

        int32_t d = delta_move(p, i, b);
        if (d > 0 && (uint32_t)d * PL_LOAD_SCALE >= (t >> TEMP_FRAC_BITS) * (xorshift(&rng) & ACCEPT_RAND_MASK))
            continue;

        L[asg[i]] -= p->load[i];
        L[b] += p->load[i];
        asg[i] = (uint8_t)b;

        accepted++;
        cost += d;
        if (cost < best) {
            best = cost;
            for (uint32_t m = 0; m < n; m++)
                r->cpu[m] = asg[m];
        }
    }

    r->cost_best = best;
    r->accepted = accepted;
    r->iters = iters;
    r->magic = PL_RESULT_MAGIC;
}
