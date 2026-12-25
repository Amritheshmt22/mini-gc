#include "minigc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void roots_init(RootSet *rs) {
    rs->nspans = 0;
    for (int i = 0; i < MAX_ROOT_SPANS; i++) {
        rs->spans[i].slots = NULL;
        rs->spans[i].count = 0;
    }
}

void roots_add(RootSet *rs, Value *slots, size_t count) {
    if (rs->nspans >= MAX_ROOT_SPANS || !slots || count == 0) return;
    rs->spans[rs->nspans].slots = slots;
    rs->spans[rs->nspans].count = count;
    rs->nspans++;
}

/* ------------------------------------------------------------------ */
/* marking                                                             */
/* ------------------------------------------------------------------ */

/* An explicit worklist rather than recursion: a long linked list would
 * otherwise blow the C stack exactly when the heap is biggest, which is the
 * worst possible time for the collector to crash. */
typedef struct {
    Block **items;
    size_t count;
    size_t cap;
} Worklist;

static void wl_push(Worklist *w, Block *b) {
    if (w->count == w->cap) {
        w->cap = w->cap ? w->cap * 2 : 256;
        w->items = realloc(w->items, w->cap * sizeof(Block *));
        if (!w->items) { fprintf(stderr, "gc: out of memory in worklist\n"); exit(1); }
    }
    w->items[w->count++] = b;
}

static void mark_value(Worklist *w, Value v) {
    if (v.tag != TAG_OBJ || !v.as.o) return;
    Block *b = v.as.o;
    if (b->flags & BLOCK_FREE) return;          /* already collected: a stale pointer */
    if (b->flags & BLOCK_MARKED) return;
    b->flags |= BLOCK_MARKED;
    wl_push(w, b);
}

static void trace_block(Worklist *w, Block *b) {
    switch (b->type) {
    case OBJ_PAIR: {
        Value *p = (Value *)block_payload(b);
        mark_value(w, p[0]);
        mark_value(w, p[1]);
        break;
    }
    case OBJ_ARRAY: {
        Value *items = (Value *)block_payload(b);
        for (uint32_t i = 0; i < b->len; i++) mark_value(w, items[i]);
        break;
    }
    case OBJ_STRING:
        break;                                   /* no references */
    default:
        break;
    }
}

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void gc_collect(Heap *h, RootSet *roots) {
    h->collections++;
    double started = now_seconds();

    Worklist w = { 0 };
    for (int i = 0; i < roots->nspans; i++) {
        RootSpan *s = &roots->spans[i];
        for (size_t j = 0; j < s->count; j++) mark_value(&w, s->slots[j]);
    }
    while (w.count) trace_block(&w, w.items[--w.count]);
    free(w.items);

    /* Sweep in address order: clear marks on live objects, free the rest.
     *
     * Merging is left to heap_coalesce() afterwards, on purpose. The first
     * version merged inline and was wrong twice over: the block following the
     * current one has not been visited yet during a sweep, so it still looks
     * live and the merge is skipped. The arena ended up full of adjacent free
     * blocks, which is exactly the fragmentation the collector should undo. */
    Block *b = (Block *)h->base;
    while (b) {
        if (!(b->flags & BLOCK_FREE)) {
            if (b->flags & BLOCK_MARKED) {
                b->flags &= ~BLOCK_MARKED;
            } else {
                h->objects_swept++;
                h->bytes_swept += b->size;
                h->used -= b->size;
                h->blocks_freed++;
                b->flags = BLOCK_FREE;
                b->type = 0;
                b->len = 0;
            }
        }
        b = block_next(h, b);
    }

    heap_coalesce(h);
    h->gc_seconds += now_seconds() - started;
}

Block *gc_alloc(Heap *h, RootSet *roots, ObjType type, size_t payload) {
    Block *b = heap_alloc(h, type, payload);
    if (b) return b;

    gc_collect(h, roots);
    b = heap_alloc(h, type, payload);
    if (!b) h->oom++;
    return b;
}

Block *gc_cons(Heap *h, RootSet *roots, Value car, Value cdr) {
    Block *b = gc_alloc(h, roots, OBJ_PAIR, 2 * sizeof(Value));
    if (!b) return NULL;
    Value *p = (Value *)block_payload(b);
    p[0] = car;
    p[1] = cdr;
    return b;
}

Block *gc_array(Heap *h, RootSet *roots, uint32_t len) {
    Block *b = gc_alloc(h, roots, OBJ_ARRAY, (size_t)len * sizeof(Value));
    if (!b) return NULL;
    b->len = len;
    Value *items = (Value *)block_payload(b);
    for (uint32_t i = 0; i < len; i++) items[i] = val_int(0);
    return b;
}
