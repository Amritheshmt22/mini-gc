/* Tests for the allocator and the collector.
 *
 * The last test is the interesting one: it builds random object graphs, runs
 * the collector, and checks the result against an independent model of what is
 * reachable. A collector that frees a live object is a bug you cannot see by
 * running a demo that only prints numbers.
 */
#include "minigc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        checks++;                                                             \
        if (!(cond)) {                                                        \
            failures++;                                                       \
            printf("    FAIL %s:%d: ", __FILE__, __LINE__);                   \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

static int check_heap(Heap *h) {
    char err[256];
    if (heap_check(h, err, sizeof err)) return 1;
    printf("    heap: %s\n", err);
    return 0;
}

/* ------------------------------------------------------------------ */

static void test_alloc_and_free(void) {
    printf("  alloc and free\n");
    Heap *h = heap_new(4096);
    Block *a = heap_alloc(h, OBJ_PAIR, 2 * sizeof(Value));
    Block *b = heap_alloc(h, OBJ_PAIR, 2 * sizeof(Value));
    CHECK(a && b, "two pairs should fit in 4 KiB");
    CHECK(a != b, "allocations must not overlap");
    CHECK(h->used == 2 * a->size, "used counts both blocks");

    heap_free(h, a);
    CHECK(a->flags & BLOCK_FREE, "freed block is marked free");
    CHECK(h->used == b->size, "used drops by the freed size");
    CHECK(check_heap(h), "heap stays consistent");

    Block *c = heap_alloc(h, OBJ_PAIR, 2 * sizeof(Value));
    CHECK(c == a, "the freed block is reused first-fit");
    heap_destroy(h);
}

static void test_coalescing(void) {
    printf("  coalescing\n");
    Heap *h = heap_new(1024);
    enum { N = 4 };
    Block *b[N];
    for (int i = 0; i < N; i++) b[i] = heap_alloc(h, OBJ_PAIR, 2 * sizeof(Value));

    for (int i = 0; i < N; i++) heap_free(h, b[i]);
    CHECK(check_heap(h), "no adjacent free blocks after freeing neighbours");

    Block *big = heap_alloc(h, OBJ_ARRAY, 512);
    CHECK(big != NULL, "a 512-byte array fits once the blocks are merged");
    heap_destroy(h);
}

static void test_live_survives(void) {
    printf("  live objects survive\n");
    Heap *h = heap_new(4096);
    RootSet rs;
    roots_init(&rs);
    static Value roots[2];
    roots_add(&rs, roots, 2);

    /* (1 . (2 . (3 . 0))) */
    Block *n3 = gc_cons(h, &rs, val_int(3), val_int(0));
    Block *n2 = gc_cons(h, &rs, val_int(2), val_obj(n3));
    Block *n1 = gc_cons(h, &rs, val_int(1), val_obj(n2));
    roots[0] = val_obj(n1);

    gc_collect(h, &rs);
    CHECK(!(n1->flags & BLOCK_FREE) && !(n2->flags & BLOCK_FREE) && !(n3->flags & BLOCK_FREE),
          "every node reachable from the root is still allocated");

    Value *p = (Value *)block_payload(n2);
    CHECK(p[0].tag == TAG_INT && p[0].as.i == 2, "contents are unchanged");
    heap_destroy(h);
}

static void test_garbage_collected(void) {
    printf("  garbage is collected\n");
    Heap *h = heap_new(4096);
    RootSet rs;
    roots_init(&rs);
    static Value roots[1];
    roots_add(&rs, roots, 1);

    for (int i = 0; i < 20; i++) gc_cons(h, &rs, val_int(i), val_int(0));
    CHECK(h->used > 0, "objects were allocated");

    gc_collect(h, &rs);
    CHECK(h->used == 0, "used is 0 when nothing is rooted, got %zu", h->used);
    CHECK(check_heap(h), "heap consistent after collecting everything");
    heap_destroy(h);
}

static void test_cycle_collected(void) {
    printf("  cycles are collected\n");
    Heap *h = heap_new(4096);
    RootSet rs;
    roots_init(&rs);
    static Value roots[1];
    roots_add(&rs, roots, 1);

    /* Two pairs pointing at each other with no root: a reference-counting
     * collector would leak these forever, a tracing one must free both. */
    Block *a = gc_cons(h, &rs, val_int(1), val_int(0));
    Block *b = gc_cons(h, &rs, val_int(2), val_obj(a));
    Value *pa = (Value *)block_payload(a);
    pa[1] = val_obj(b);

    gc_collect(h, &rs);
    CHECK((a->flags & BLOCK_FREE) && (b->flags & BLOCK_FREE), "both nodes of the cycle are freed");
    heap_destroy(h);
}

static void test_deep_list(void) {
    printf("  a long list does not blow the stack\n");
    Heap *h = heap_new(1024 * 1024);
    RootSet rs;
    roots_init(&rs);
    static Value roots[1];
    roots_add(&rs, roots, 1);

    enum { N = 20000 };
    Value list = val_int(0);
    for (int i = 0; i < N; i++) {
        Block *b = gc_cons(h, &rs, val_int(i), list);
        if (!b) { printf("    out of memory at %d\n", i); break; }
        list = val_obj(b);
    }
    roots[0] = list;

    gc_collect(h, &rs);   /* marking is iterative, so 20,000 links is fine */

    long n = 0;
    Value cur = roots[0];
    while (cur.tag == TAG_OBJ && cur.as.o) {
        Value *p = (Value *)block_payload(cur.as.o);
        n++;
        cur = p[1];
    }
    CHECK(n == N, "all %d nodes survived, walked %ld", N, n);
    heap_destroy(h);
}

/* ------------------------------------------------------------------ */
/* randomized test against a shadow model                              */
/* ------------------------------------------------------------------ */

#define SHADOW_MAX 400
#define ROOT_SLOTS 8

typedef struct {
    Block *block;
    int live;
    uint8_t type;      /* what was allocated here, to notice block reuse */
    uint32_t len;
} Shadow;

static Shadow shadow[SHADOW_MAX];
static int nshadow;
static Value roots[ROOT_SLOTS];
static size_t last_collections;

static int random_int(int n) { return n > 0 ? rand() % n : 0; }

static int find_shadow(Block *b) {
    for (int i = 0; i < nshadow; i++)
        if (shadow[i].live && shadow[i].block == b) return i;
    return -1;
}

/* Edges are read back out of memory rather than tracked separately: the test
 * writes into payloads directly, so memory is the only place the truth is. */
static void reachable_set(int reach[SHADOW_MAX]) {
    for (int i = 0; i < nshadow; i++) reach[i] = 0;

    int stack[SHADOW_MAX];
    int sp = 0;
    for (int r = 0; r < ROOT_SLOTS; r++) {
        if (roots[r].tag != TAG_OBJ || !roots[r].as.o) continue;
        int i = find_shadow(roots[r].as.o);
        if (i >= 0 && !reach[i]) { reach[i] = 1; stack[sp++] = i; }
    }

    while (sp) {
        int i = stack[--sp];
        Block *b = shadow[i].block;
        if (b->flags & BLOCK_FREE) continue;
        Value *payload = (Value *)block_payload(b);
        int slots = b->type == OBJ_PAIR ? 2 : (int)b->len;
        for (int c = 0; c < slots; c++) {
            if (payload[c].tag != TAG_OBJ || !payload[c].as.o) continue;
            int j = find_shadow(payload[c].as.o);
            if (j >= 0 && !reach[j]) { reach[j] = 1; stack[sp++] = j; }
        }
    }
}

/* A collection can happen inside an allocation, and the allocation that
 * follows it may immediately reuse a block the model still believes in. So
 * after any collection the model re-checks itself: anything whose block is now
 * free, or now holds a different kind of object, is dead. */
static void resync(Heap *h) {
    if (h->collections == last_collections) return;
    last_collections = h->collections;

    int reach[SHADOW_MAX];
    reachable_set(reach);

    for (int i = 0; i < nshadow; i++) {
        if (!shadow[i].live) continue;
        Block *b = shadow[i].block;
        int freed = (b->flags & BLOCK_FREE) != 0;
        int reused = !freed && (b->type != shadow[i].type || b->len != shadow[i].len);

        if (reach[i]) {
            CHECK(!freed, "a collection freed reachable object %d", i);
            CHECK(!reused, "a collection lost the contents of reachable object %d", i);
        }
        if (freed || reused) shadow[i].live = 0;
    }
}

/* The strict check, only valid straight after an explicit collection, before
 * anything else is allocated: reachable objects must be alive and unchanged,
 * unreachable ones must be free, and no allocated block may be unknown. */
static void verify(const char *when) {
    int reach[SHADOW_MAX];
    reachable_set(reach);

    for (int i = 0; i < nshadow; i++) {
        if (!shadow[i].live) continue;
        Block *b = shadow[i].block;

        if (reach[i]) {
            CHECK(!(b->flags & BLOCK_FREE), "%s: reachable object %d was freed", when, i);
            if (b->flags & BLOCK_FREE) { shadow[i].live = 0; continue; }
            CHECK(b->type == shadow[i].type && b->len == shadow[i].len,
                  "%s: reachable object %d changed shape", when, i);
        } else {
            CHECK(b->flags & BLOCK_FREE, "%s: unreachable object %d was not freed", when, i);
            if (b->flags & BLOCK_FREE) shadow[i].live = 0;
        }
    }
}

static void verify_no_orphans(Heap *h, const char *when) {
    for (Block *b = (Block *)h->base; b; b = block_next(h, b)) {
        if (b->flags & BLOCK_FREE) continue;
        CHECK(find_shadow(b) >= 0, "%s: an allocated block is not in the model", when);
    }
}

static void test_randomized(void) {
    printf("  randomized graphs against a shadow model\n");
    srand(12345);

    for (int round = 0; round < 3; round++) {
        Heap *h = heap_new(16 * 1024);
        RootSet rs;
        roots_init(&rs);
        roots_add(&rs, roots, ROOT_SLOTS);

        nshadow = 0;
        last_collections = h->collections;
        for (int i = 0; i < ROOT_SLOTS; i++) roots[i] = val_int(0);

        for (int op = 0; op < 2000; op++) {
            int kind = random_int(100);

            if (kind < 55) {
                /* allocate, then attach it somewhere so it is reachable */
                int is_array = random_int(100) < 20;
                uint32_t len = is_array ? (uint32_t)(1 + random_int(4)) : 0;
                Block *b = is_array ? gc_array(h, &rs, len)
                                    : gc_cons(h, &rs, val_int(random_int(1000)), val_int(0));
                resync(h);
                if (!b) continue;
                if (b->flags & BLOCK_FREE) continue;   /* collected before it was rooted */

                if (nshadow >= SHADOW_MAX) { heap_free(h, b); continue; }
                int idx = nshadow++;
                shadow[idx].block = b;
                shadow[idx].live = 1;
                shadow[idx].type = b->type;
                shadow[idx].len = b->len;

                if (random_int(100) < 40 || nshadow == 1) {
                    roots[random_int(ROOT_SLOTS)] = val_obj(b);
                } else {
                    int p = random_int(nshadow - 1);
                    if (!shadow[p].live) { roots[random_int(ROOT_SLOTS)] = val_obj(b); continue; }
                    Block *pb = shadow[p].block;
                    if (pb->flags & BLOCK_FREE) { roots[random_int(ROOT_SLOTS)] = val_obj(b); continue; }
                    Value *payload = (Value *)block_payload(pb);
                    int slots = pb->type == OBJ_PAIR ? 2 : (int)pb->len;
                    payload[random_int(slots)] = val_obj(b);
                }
            } else if (kind < 80) {
                /* overwrite a field: whatever was there may become garbage */
                int p = random_int(nshadow);
                if (p >= nshadow || !shadow[p].live) continue;
                Block *pb = shadow[p].block;
                if (pb->flags & BLOCK_FREE) { shadow[p].live = 0; continue; }
                if (pb->type != shadow[p].type || pb->len != shadow[p].len) { shadow[p].live = 0; continue; }
                Value *payload = (Value *)block_payload(pb);
                int slots = pb->type == OBJ_PAIR ? 2 : (int)pb->len;
                payload[random_int(slots)] = val_int(random_int(1000));
            } else if (kind < 92) {
                roots[random_int(ROOT_SLOTS)] = val_int(0);
            } else {
                gc_collect(h, &rs);
                verify("after explicit collect");
                verify_no_orphans(h, "after explicit collect");
                if (!check_heap(h)) { heap_destroy(h); return; }
                last_collections = h->collections;
            }
        }

        gc_collect(h, &rs);
        verify("after final collect");
        verify_no_orphans(h, "after final collect");
        check_heap(h);
        heap_destroy(h);
    }
}

static void test_vm(void) {
    printf("  the VM builds and drops objects\n");
    static const Insn code[] = {
        {OP_PUSH, 10}, {OP_PUSH, 20}, {OP_CONS, 0}, {OP_STOREG, 0},
        {OP_LOADG, 0}, {OP_CAR, 0}, {OP_PRINT, 0},
        {OP_LOADG, 0}, {OP_CDR, 0}, {OP_PRINT, 0},
        {OP_PUSH, 3}, {OP_NEWARR, 1}, {OP_STOREG, 1},
        {OP_LOADG, 1}, {OP_ALEN, 0}, {OP_PRINT, 0},
        {OP_HALT, 0}
    };
    Heap *h = heap_new(8192);
    VM vm;
    vm_init(&vm, h);
    int rc = vm_run(&vm, code, sizeof code / sizeof code[0]);
    CHECK(rc == 0, "the program runs to completion");
    CHECK(vm.globals[0].tag == TAG_OBJ, "g0 holds the pair");
    CHECK(vm.globals[1].tag == TAG_OBJ && vm.globals[1].as.o->len == 1, "g1 holds a 1-element array");
    CHECK(check_heap(h), "heap consistent after running the VM");
    heap_destroy(h);
}

int main(void) {
    printf("mini-gc tests\n");
    test_alloc_and_free();
    test_coalescing();
    test_live_survives();
    test_garbage_collected();
    test_cycle_collected();
    test_deep_list();
    test_vm();
    test_randomized();

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
