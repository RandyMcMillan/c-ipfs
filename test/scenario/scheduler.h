#pragma once
/* #52: deterministic scenario scheduler on async/async.h (ours — extend
 * freely). Cooperative coroutines stepped on ONE thread: the harness
 * controls the exact interleaving, so thread-race bugs (the #50 family,
 * the mutual-dial supersede crash, the parallel-lookup lifetime bug)
 * become reproducible test cases instead of stress-loop flakes.
 *
 * Scheduling modes:
 *   round-robin — deterministic baseline
 *   seeded-random — reproducible fuzzing: same seed, same interleaving
 *
 * The harness clock is manual: scenarios advance virtual time explicitly,
 * so timeout/skew behavior is testable without sleeping. */
#include <stdint.h>
#include <stddef.h>
#include "../../async/async.h"

#define SCHED_MAX_TASKS 64

struct sched_task {
    const char *name;
    struct async state;         /* the async.h coroutine state */
    async (*fn)(struct sched_task *self, void *ctx);
    void *ctx;
    int done;
};

struct scheduler {
    struct sched_task tasks[SCHED_MAX_TASKS];
    size_t count;
    uint64_t rng;               /* xorshift state; the seed */
    uint64_t now_ms;            /* virtual clock */
    int random_mode;            /* 0 = round-robin, 1 = seeded-random */
};

void sched_init(struct scheduler *s, uint64_t seed, int random_mode);
int  sched_add(struct scheduler *s, const char *name,
               async (*fn)(struct sched_task *, void *), void *ctx);
/* run one scheduling step: picks a runnable task (per the mode) and
 * resumes it once. Returns the number of tasks still running. */
size_t sched_step(struct scheduler *s);
/* run until all tasks finish or max_steps is hit (0 = unlimited).
 * Returns 1 when every task finished, 0 on step-limit exhaustion. */
int  sched_run(struct scheduler *s, uint64_t max_steps);
void sched_advance_ms(struct scheduler *s, uint64_t ms);
uint64_t sched_rand(struct scheduler *s);
