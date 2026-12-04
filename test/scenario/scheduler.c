/* #52: see scheduler.h */
#include <string.h>
#include "scheduler.h"

void sched_init(struct scheduler *s, uint64_t seed, int random_mode) {
    memset(s, 0, sizeof(*s));
    s->rng = seed ? seed : 0x9e3779b97f4a7c15ULL;
    s->random_mode = random_mode;
}

int sched_add(struct scheduler *s, const char *name,
              async (*fn)(struct sched_task *, void *), void *ctx) {
    if (s->count >= SCHED_MAX_TASKS)
        return -1;
    struct sched_task *t = &s->tasks[s->count];
    memset(t, 0, sizeof(*t));
    t->name = name;
    t->fn = fn;
    t->ctx = ctx;
    async_init(&t->state);
    s->count++;
    return (int)(s->count - 1);
}

uint64_t sched_rand(struct scheduler *s) {
    uint64_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    s->rng = x;
    return x;
}

size_t sched_step(struct scheduler *s) {
    size_t running = 0;
    for (size_t i = 0; i < s->count; i++)
        if (!s->tasks[i].done)
            running++;
    if (running == 0)
        return 0;
    size_t pick;
    if (s->random_mode) {
        size_t n = (size_t)(sched_rand(s) % running);
        pick = 0;
        for (size_t i = 0; i < s->count; i++) {
            if (s->tasks[i].done)
                continue;
            if (n == 0) { pick = i; break; }
            n--;
        }
    } else {
        /* round-robin: resume from just after the last pick */
        static size_t rr = 0; /* per-process is fine: one scheduler per test */
        pick = rr % s->count;
        while (s->tasks[pick].done)
            pick = (pick + 1) % s->count;
        rr = pick + 1;
    }
    struct sched_task *t = &s->tasks[pick];
    if (t->fn(t, t->ctx) == ASYNC_DONE)
        t->done = 1;
    running = 0;
    for (size_t i = 0; i < s->count; i++)
        if (!s->tasks[i].done)
            running++;
    return running;
}

int sched_run(struct scheduler *s, uint64_t max_steps) {
    uint64_t steps = 0;
    while (sched_step(s) > 0) {
        if (max_steps && ++steps >= max_steps)
            return 0;
    }
    return 1;
}

void sched_advance_ms(struct scheduler *s, uint64_t ms) {
    s->now_ms += ms;
}
