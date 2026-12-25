/* Three demonstrations, each showing one property of the collector.
 *
 *   churn  - allocate far more than the heap holds; the collector keeps up
 *   tree   - a live structure survives while garbage is collected around it
 *   frag   - free blocks that are not adjacent cannot serve a large request;
 *            a collection that reclaims everything can
 */
#include "minigc.h"

#include <stdio.h>
#include <string.h>

static void print_stats(const char *label, Heap *h) {
    printf("  %-22s collections=%zu  swept=%zu objects (%zu KiB)  used=%zu/%zu KiB  peak=%zu KiB\n",
           label, h->collections, h->objects_swept, h->bytes_swept / 1024,
           h->used / 1024, h->capacity / 1024, h->peak_used / 1024);
    if (h->collections) {
        printf("  %-22s average pause %.1f us, %.2f ms in total\n", "",
               h->gc_seconds / (double)h->collections * 1e6, h->gc_seconds * 1e3);
    }
}

/* Build a 4-node list and drop it, 200,000 times. Nothing keeps the list, so
 * every iteration's 128 bytes become garbage almost immediately. */
static const Insn churn_code[] = {
    {OP_PUSH, 0}, {OP_STOREG, 0},              /* 0,1   g0 = 0 */
    {OP_LOADG, 0}, {OP_PUSH, 200000}, {OP_LT, 0}, {OP_JZ, 21},   /* 2..5  loop */
    {OP_PUSH, 4}, {OP_PUSH, 0}, {OP_CONS, 0},  /* 6..8  (4) */
    {OP_PUSH, 3}, {OP_CONS, 0},                /* 9,10  (3 4) */
    {OP_PUSH, 2}, {OP_CONS, 0},                /* 11,12 (2 3 4) */
    {OP_PUSH, 1}, {OP_CONS, 0},                /* 13,14 (1 2 3 4) */
    {OP_POP, 0},                               /* 15    drop it: garbage */
    {OP_LOADG, 0}, {OP_PUSH, 1}, {OP_ADD, 0}, {OP_STOREG, 0},    /* 16..19 */
    {OP_JMP, 2},                               /* 20 */
    {OP_LOADG, 0}, {OP_PRINT, 0}, {OP_HALT, 0} /* 21..23 */
};

/* Build a 2,000-node list and keep it in g0, then churn 50,000 pairs of
 * garbage around it. */
static const Insn tree_code[] = {
    {OP_PUSH, 0}, {OP_STOREG, 0},              /* 0,1   g0 = empty list */
    {OP_PUSH, 0}, {OP_STOREG, 1},              /* 2,3   g1 = i */
    {OP_LOADG, 1}, {OP_PUSH, 2000}, {OP_LT, 0}, {OP_JZ, 17},     /* 4..7 */
    {OP_LOADG, 1}, {OP_LOADG, 0}, {OP_CONS, 0}, {OP_STOREG, 0},  /* 8..11 */
    {OP_LOADG, 1}, {OP_PUSH, 1}, {OP_ADD, 0}, {OP_STOREG, 1},    /* 12..15 */
    {OP_JMP, 4},                               /* 16 */
    {OP_PUSH, 0}, {OP_STOREG, 2},              /* 17,18 g2 = 0 */
    {OP_LOADG, 2}, {OP_PUSH, 50000}, {OP_LT, 0}, {OP_JZ, 32},    /* 19..22 */
    {OP_PUSH, 7}, {OP_PUSH, 0}, {OP_CONS, 0},  /* 23..25 */
    {OP_POP, 0},                               /* 26    garbage */
    {OP_LOADG, 2}, {OP_PUSH, 1}, {OP_ADD, 0}, {OP_STOREG, 2},    /* 27..30 */
    {OP_JMP, 19},                              /* 31 */
    {OP_LOADG, 2}, {OP_PRINT, 0}, {OP_HALT, 0} /* 32..34 prints the churn count */
};

static int run_churn(void) {
    printf("churn: 200,000 iterations, each building and dropping a 4-node list\n");
    Heap *h = heap_new(256 * 1024);
    VM vm;
    vm_init(&vm, h);

    if (vm_run(&vm, churn_code, sizeof churn_code / sizeof churn_code[0]) != 0) return 1;
    print_stats("after churn", h);

    char err[256];
    int ok = heap_check(h, err, sizeof err);
    printf("  heap check: %s\n", ok ? "consistent" : err);
    heap_destroy(h);
    return ok ? 0 : 1;
}

/* Walk the list the program left in g0 and check every node is still there.
 * If the collector had freed a live node, this walk would step into a block
 * that is no longer allocated, and the count would not match. */
static int run_tree(void) {
    printf("tree: a 2,000-node list is kept while 50,000 pairs of garbage are collected\n");
    Heap *h = heap_new(256 * 1024);
    VM vm;
    vm_init(&vm, h);

    if (vm_run(&vm, tree_code, sizeof tree_code / sizeof tree_code[0]) != 0) return 1;
    print_stats("after churn around it", h);

    long nodes = 0, expected = 1999, bad = 0;
    Value cur = vm.globals[0];
    while (cur.tag == TAG_OBJ && cur.as.o) {
        if (cur.as.o->flags & BLOCK_FREE) { bad++; break; }
        if (cur.as.o->type != OBJ_PAIR) { bad++; break; }
        Value *p = (Value *)block_payload(cur.as.o);
        if (p[0].tag != TAG_INT || p[0].as.i != expected) bad++;
        nodes++;
        expected--;
        cur = p[1];
    }
    printf("  walked %ld nodes, %s\n", nodes, bad ? "CORRUPTED" : "all intact, values in order");
    heap_destroy(h);
    return (nodes == 2000 && !bad) ? 0 : 1;
}

static int run_frag(void) {
    printf("fragmentation: fill the heap with small objects, free every other one, then one big request\n");
    Heap *h = heap_new(256 * 1024);
    RootSet rs;
    roots_init(&rs);

    enum { N = 8000 };   /* more than the arena holds, so the fill loop stops on failure */
    static Value roots[N];
    roots_add(&rs, roots, N);

    /* Fill the heap completely, using the raw allocator so that no collection
     * happens: every object stays rooted and alive. */
    long made = 0;
    for (int i = 0; i < N; i++) {
        Block *b = heap_alloc(h, OBJ_PAIR, 2 * sizeof(Value));
        if (!b) break;
        Value *p = (Value *)block_payload(b);
        p[0] = val_int(i);
        p[1] = val_int(0);
        roots[i] = val_obj(b);          /* rooted immediately */
        made++;
    }
    printf("  filled the heap: %ld pairs, %zu KiB used of %zu KiB\n",
           made, h->used / 1024, h->capacity / 1024);

    size_t hole = roots[1].as.o->size;      /* the block size about to become a hole */
    for (int i = 1; i < made; i += 2) {
        heap_free(h, roots[i].as.o);
        roots[i] = val_int(0);
    }
    printf("  freed every other one: used is now %zu KiB, %ld holes of %zu bytes each\n",
           h->used / 1024, made / 2, hole);

    size_t big_bytes = 200 * sizeof(Value);
    Block *big = heap_alloc(h, OBJ_ARRAY, big_bytes);
    printf("  a %zu-byte request now: %s\n", big_bytes, big ? "fits" : "does not fit (free space is split up)");
    if (big) heap_free(h, big);

    for (int i = 0; i < made; i++) roots[i] = val_int(0);
    gc_collect(h, &rs);
    printf("  after dropping the roots and collecting: used is %zu KiB\n", h->used / 1024);

    big = heap_alloc(h, OBJ_ARRAY, big_bytes);
    printf("  the same request now: %s\n", big ? "fits" : "still does not fit");

    char err[256];
    int ok = heap_check(h, err, sizeof err);
    printf("  heap check: %s\n", ok ? "consistent" : err);
    heap_destroy(h);
    return (big && ok) ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "all";
    int rc = 0;

    if (!strcmp(which, "churn") || !strcmp(which, "all")) rc |= run_churn();
    if (!strcmp(which, "tree") || !strcmp(which, "all")) rc |= run_tree();
    if (!strcmp(which, "frag") || !strcmp(which, "all")) rc |= run_frag();

    if (strcmp(which, "churn") && strcmp(which, "tree") && strcmp(which, "frag") && strcmp(which, "all")) {
        fprintf(stderr, "usage: minigc [churn|tree|frag|all]\n");
        return 2;
    }
    return rc;
}
