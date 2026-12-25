/* mini-gc - a mark-and-sweep garbage collector, with a small bytecode VM to
 * give it something to collect.
 *
 * The heap is one contiguous arena of 16-byte-aligned blocks. Every block
 * carries a 16-byte header; everything after the header is payload. Blocks are
 * walked by address arithmetic (next = this + size), which is what makes
 * sweeping and coalescing simple: a sweep in address order sees neighbours next
 * to each other, so merging free blocks needs no free-list bookkeeping.
 */
#ifndef MINIGC_H
#define MINIGC_H

/* clock_gettime and CLOCK_MONOTONIC are POSIX, and -std=c11 hides them
 * without this. Same trap as strdup: the declaration disappears, the compiler
 * warns, and the call is assumed to return int. */
#define _POSIX_C_SOURCE 200809L

#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* values                                                              */
/* ------------------------------------------------------------------ */

typedef enum { OBJ_PAIR, OBJ_ARRAY, OBJ_STRING } ObjType;

typedef struct Block Block;

typedef struct {
    uint8_t tag;                 /* TAG_INT or TAG_OBJ */
    union {
        long i;
        Block *o;
    } as;
} Value;

#define TAG_INT 0
#define TAG_OBJ 1

static inline Value val_int(long i) { Value v; v.tag = TAG_INT; v.as.i = i; return v; }
static inline Value val_obj(Block *b) { Value v; v.tag = TAG_OBJ; v.as.o = b; return v; }

/* A block header. 16 bytes, so every payload is 16-byte aligned. */
struct Block {
    uint32_t size;      /* total bytes including this header, multiple of 16 */
    uint32_t flags;     /* BLOCK_FREE / BLOCK_MARKED */
    uint8_t type;       /* ObjType while allocated */
    uint8_t pad[3];
    uint32_t len;       /* element count for arrays, byte count for strings */
};

#define BLOCK_FREE   1u
#define BLOCK_MARKED 2u

#define BLOCK_HEADER sizeof(Block)          /* 16 */
#define BLOCK_MIN    32u                    /* header + room for a pair */

/* ------------------------------------------------------------------ */
/* heap                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char *base;
    size_t capacity;

    /* stats */
    size_t used;            /* bytes inside allocated blocks */
    size_t peak_used;
    size_t blocks_allocated;
    size_t blocks_freed;
    size_t explicit_frees;
    size_t collections;
    size_t objects_swept;   /* objects reclaimed by the collector */
    size_t bytes_swept;
    size_t oom;             /* allocations that failed even after a collection */
    double gc_seconds;      /* total time spent inside the collector */
} Heap;

Heap *heap_new(size_t capacity);
void heap_destroy(Heap *h);

/* Raw allocator: returns NULL when no free block fits. Does not collect.
 * `payload` is rounded up so the whole block is a multiple of 16. */
Block *heap_alloc(Heap *h, ObjType type, size_t payload);

/* Return a block to the free list, merging it with free neighbours. */
void heap_free(Heap *h, Block *b);

/* Merge every run of adjacent free blocks into one block. This is a separate
 * pass rather than something the sweep does inline: during a sweep the block
 * after the current one has not been visited yet, so it may still look live. */
void heap_coalesce(Heap *h);

/* Block containing `ptr`, or NULL if ptr is not inside the arena. */
Block *heap_block_at(Heap *h, const void *ptr);

/* Walk every block in address order; the callback returns 0 to stop. */
void heap_walk(Heap *h, int (*fn)(Block *b, void *ctx), void *ctx);

/* Check the arena's internal consistency: every byte accounted for, no
 * allocated block marked free, used byte count matching the blocks. */
int heap_check(Heap *h, char *err, size_t errlen);

void *block_payload(Block *b);
Block *block_next(Heap *h, Block *b);

/* ------------------------------------------------------------------ */
/* collector                                                           */
/* ------------------------------------------------------------------ */

#define MAX_ROOT_SPANS 4

typedef struct {
    Value *slots;
    size_t count;
} RootSpan;

typedef struct {
    RootSpan spans[MAX_ROOT_SPANS];
    int nspans;
} RootSet;

void roots_init(RootSet *rs);
void roots_add(RootSet *rs, Value *slots, size_t count);

/* Mark from the roots, then sweep. Live objects survive untouched (this
 * collector does not move anything), garbage is merged back into free space. */
void gc_collect(Heap *h, RootSet *roots);

/* Allocate, collecting and retrying once if the heap is full. */
Block *gc_alloc(Heap *h, RootSet *roots, ObjType type, size_t payload);

/* Convenience constructors. */
Block *gc_cons(Heap *h, RootSet *roots, Value car, Value cdr);
Block *gc_array(Heap *h, RootSet *roots, uint32_t len);

/* ------------------------------------------------------------------ */
/* bytecode VM                                                         */
/* ------------------------------------------------------------------ */

typedef enum {
    OP_HALT, OP_PUSH, OP_POP, OP_DUP,
    OP_CONS, OP_CAR, OP_CDR,
    OP_NEWARR, OP_AGET, OP_ASET, OP_ALEN,
    OP_ADD, OP_SUB, OP_MUL, OP_LT, OP_EQ,
    OP_JMP, OP_JZ, OP_LOADG, OP_STOREG,
    OP_PRINT
} Opcode;

typedef struct {
    uint8_t op;
    long arg;
} Insn;

#define VM_STACK_MAX 1024
#define VM_GLOBALS   64

typedef struct {
    Heap *heap;
    Value stack[VM_STACK_MAX];
    int sp;
    Value globals[VM_GLOBALS];
    size_t steps;
} VM;

void vm_init(VM *vm, Heap *h);
void vm_roots(VM *vm, RootSet *rs);
/* Runs until OP_HALT. Returns 0 on success, -1 on a runtime error (printed). */
int vm_run(VM *vm, const Insn *code, size_t ninsn);

#endif /* MINIGC_H */
