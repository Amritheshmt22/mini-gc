#include "minigc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t round_up(size_t n, size_t to) {
    return (n + to - 1) / to * to;
}

Heap *heap_new(size_t capacity) {
    capacity = round_up(capacity, 16);
    Heap *h = calloc(1, sizeof(Heap));
    if (!h) return NULL;
    h->base = malloc(capacity);
    if (!h->base) { free(h); return NULL; }
    h->capacity = capacity;

    /* One free block covering the whole arena. */
    Block *b = (Block *)h->base;
    b->size = (uint32_t)capacity;
    b->flags = BLOCK_FREE;
    b->type = 0;
    b->len = 0;
    return h;
}

void heap_destroy(Heap *h) {
    if (!h) return;
    free(h->base);
    free(h);
}

void *block_payload(Block *b) { return (char *)b + BLOCK_HEADER; }

Block *block_next(Heap *h, Block *b) {
    char *next = (char *)b + b->size;
    if (next >= h->base + h->capacity) return NULL;
    return (Block *)next;
}

/* First fit, in address order. A block is split when the leftover is big
 * enough to be a block of its own, so small allocations cannot leave behind
 * slivers too small to ever be used. */
Block *heap_alloc(Heap *h, ObjType type, size_t payload) {
    size_t need = round_up(BLOCK_HEADER + payload, 16);
    if (need < BLOCK_MIN) need = BLOCK_MIN;

    for (Block *b = (Block *)h->base; b; b = block_next(h, b)) {
        if (!(b->flags & BLOCK_FREE) || b->size < need) continue;

        if (b->size >= need + BLOCK_MIN) {
            Block *rest = (Block *)((char *)b + need);
            rest->size = b->size - (uint32_t)need;
            rest->flags = BLOCK_FREE;
            rest->type = 0;
            rest->len = 0;
            b->size = (uint32_t)need;
        }

        b->flags = 0;
        b->type = (uint8_t)type;
        b->len = 0;
        h->used += b->size;
        h->blocks_allocated++;
        if (h->used > h->peak_used) h->peak_used = h->used;
        return b;
    }
    return NULL;
}

void heap_coalesce(Heap *h) {
    Block *b = (Block *)h->base;
    while (b) {
        Block *next = block_next(h, b);
        if ((b->flags & BLOCK_FREE) && next && (next->flags & BLOCK_FREE)) {
            b->size += next->size;
            continue;                 /* stay here: the run may be longer */
        }
        b = next;
    }
}

void heap_free(Heap *h, Block *b) {
    if (!b || (b->flags & BLOCK_FREE)) return;

    h->used -= b->size;
    h->blocks_freed++;
    b->flags = BLOCK_FREE;
    b->type = 0;
    b->len = 0;

    heap_coalesce(h);
}

Block *heap_block_at(Heap *h, const void *ptr) {
    const char *p = (const char *)ptr;
    if (!p || p < h->base || p >= h->base + h->capacity) return NULL;

    for (Block *b = (Block *)h->base; b; b = block_next(h, b)) {
        const char *start = (const char *)b;
        if (p >= start && p < start + b->size) return b;
        if (p < start) return NULL;
    }
    return NULL;
}

void heap_walk(Heap *h, int (*fn)(Block *b, void *ctx), void *ctx) {
    for (Block *b = (Block *)h->base; b; b = block_next(h, b)) {
        if (!fn(b, ctx)) return;
    }
}

int heap_check(Heap *h, char *err, size_t errlen) {
    size_t total = 0, used = 0;
    Block *b = (Block *)h->base;
    Block *prev = NULL;

    while (b) {
        if (b->size == 0 || b->size % 16 != 0) {
            snprintf(err, errlen, "block at offset %zu has bad size %u", total, b->size);
            return 0;
        }
        if (prev && (prev->flags & BLOCK_FREE) && (b->flags & BLOCK_FREE)) {
            snprintf(err, errlen, "two free blocks in a row at offset %zu", total);
            return 0;
        }
        total += b->size;
        if (!(b->flags & BLOCK_FREE)) used += b->size;
        prev = b;
        b = block_next(h, b);
    }

    if (total != h->capacity) {
        snprintf(err, errlen, "blocks cover %zu bytes, arena is %zu", total, h->capacity);
        return 0;
    }
    if (used != h->used) {
        snprintf(err, errlen, "used counter says %zu, blocks say %zu", h->used, used);
        return 0;
    }
    return 1;
}
