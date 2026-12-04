#pragma once
/* #52: simnet — an in-memory Libp2pV2Stream pair (the "wire") for
 * deterministic scenarios. Bytes written on one end become readable on
 * the other, but only when the harness PUMPS the wire — so the scheduler
 * controls exactly when data (and teardown) is observed. Fault knobs:
 * frame-level reorder, duplicate, and drop, driven by the scheduler's
 * seeded RNG. */
#include <stdint.h>
#include <stddef.h>
#include "scheduler.h"

#define SIMNET_MAX_FRAMES 256
#define SIMNET_FRAME_CAP 65536

struct simnet_frame {
    unsigned char *data;
    size_t len;
    uint64_t deliver_at_ms; /* virtual time gate */
};

struct simnet_dir { /* one direction: a -> b */
    struct simnet_frame frames[SIMNET_MAX_FRAMES];
    size_t head, count;
};

struct simnet {
    struct scheduler *sched;
    struct simnet_dir a2b, b2a;
    int a_closed, b_closed;
    /* fault knobs (0 = clean wire) */
    int reorder_pct;   /* chance a frame is held one pump (reorders vs later frames) */
    int duplicate_pct; /* chance a frame is delivered twice */
    int drop_pct;      /* chance a frame is dropped */
};

/* endpoints: stream_a/ stream_b are Libp2pV2Stream-compatible */
struct simnet_endpoint {
    struct simnet *net;
    int side; /* 0 = a, 1 = b */
    void *stream; /* the Libp2pV2Stream handed to the code under test */
};

void simnet_init(struct simnet *net, struct scheduler *sched);
/* create the two endpoints; returns Libp2pV2Stream* (as void* to keep this
 * header independent of the v2 include path) */
void *simnet_endpoint_a(struct simnet *net);
void *simnet_endpoint_b(struct simnet *net);
/* move deliverable frames across the wire (call between sched_steps) */
void simnet_pump(struct simnet *net);
