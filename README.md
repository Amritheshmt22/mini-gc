# mini-gc

A mark-and-sweep garbage collector in C, with a small bytecode VM so there is
something to collect. The heap is one arena; the collector walks the object graph
from the roots, keeps what it reaches, and merges everything else back into free
space. Cycles are collected, because nothing is counted.

```
$ ./minigc churn
churn: 200,000 iterations, each building and dropping a 4-node list
200000
  after churn            collections=146  swept=797306 objects (37376 KiB)  used=126/256 KiB  peak=256 KiB
                         average pause 26.9 us, 3.93 ms in total
  heap check: consistent
```

## What it does

- **Traces, does not count.** Two objects pointing at each other with no root are
  freed. A reference-counting collector would leak them forever.
- **Does not move anything.** Live objects stay at the same address, so a
  pointer into the heap never goes stale. The cost of that choice is
  fragmentation, which is the third demo.
- **One arena, address-ordered.** Blocks are found by arithmetic (`next = this +
  size`), so the sweep sees neighbours next to each other and merging free runs
  needs no free-list bookkeeping.
- **Iterative marking.** A 20,000-link list is marked with an explicit worklist,
  not recursion, so the collector cannot blow the C stack exactly when the heap
  is at its fullest.
- **Precise roots.** The VM's stack and globals are the only roots. Nothing is
  scanned conservatively, so an integer that happens to look like a pointer
  cannot keep an object alive.

## How it works

```
arena:  [ Block ][ payload ... ][ Block ][ payload ... ][ Block ] ...
        16 bytes, size in header, every payload 16-byte aligned
```

**Allocation** (`src/heap.c`) is first fit over the blocks in address order. A
free block is split when the leftover can be a block of its own, so small
allocations cannot leave behind slivers too small to ever be used again.

**Marking** (`src/gc.c`) pushes every object found in the roots, then drains the
worklist: pop a block, look at its fields, push any object it points to. A mark
bit in the block header makes the walk terminate even with cycles.

**Sweeping** walks the arena in address order, clears the mark on live blocks,
and frees the rest. **Coalescing** is a separate pass immediately afterwards, and
that separation is deliberate: during a sweep the block after the current one has
not been visited yet, so it may still look live, and merging inline misses it.
See the bug list below.

**Collection is triggered by failure to allocate.** `gc_alloc` tries the raw
allocator, and only if that fails does it collect and retry once. Nothing else in
the code decides when to collect, which means every allocation path is safe.

### The VM

A stack machine with 21 opcodes: push/pop, `cons`, `car`, `cdr`, arrays
(`newarr`, `aget`, `aset`, `alen`), arithmetic, comparisons, jumps, globals and
`print`. Programs are `Insn` arrays, so a demo is a table of instructions next to
the code that runs it.

The interesting discipline is rooting: a value that has to survive must be
reachable from the VM stack or the globals at the moment an allocation happens.
The VM never holds a value in a C local across an allocation. `newarr` is the
clearest case: it allocates the array *while the element values are still on the
stack*, copies them in, and only then pops them.

| file | lines | what it does |
| --- | --- | --- |
| `src/minigc.h` | 165 | values, block header, heap and collector API, opcodes |
| `src/heap.c` | 143 | arena, first-fit allocation, free, coalescing, integrity check |
| `src/gc.c` | 138 | marking, sweeping, the allocate-or-collect entry point |
| `src/vm.c` | 204 | bytecode interpreter and its rooting rules |
| `src/demo.c` | 161 | the three demonstrations |
| `tests/test_gc.c` | 378 | unit tests plus the randomized shadow-model test |

## Run it

```bash
make            # builds ./minigc
make test       # builds and runs the tests
./minigc all    # all three demos
./minigc churn  # 200,000 lists built and dropped
./minigc tree   # a live list survives churn around it
./minigc frag   # fragmentation, then a collection that fixes it
```

## The three demos

**churn** builds and drops a four-node list 200,000 times in a 256 KiB heap.
That is 37 MiB of allocation through a quarter of a megabyte:

```
collections=146  swept=797306 objects (37376 KiB)  used=126/256 KiB  peak=256 KiB
                 average pause 26.9 us, 3.93 ms in total
```

**tree** keeps a 2,000-node list alive in a global while 50,000 pairs of garbage
are collected around it. Afterwards the demo walks the list and checks every
node is still there and in order:

```
collections=14  swept=48454 objects (2271 KiB)  used=166/256 KiB
                 average pause 33.8 us, 0.47 ms in total
  walked 2000 nodes, all intact, values in order
```

**frag** fills the heap, frees every other object, and asks for 3,200 bytes. The
free space is there in total, but not in one piece:

```
  filled the heap: 5461 pairs, 256 KiB used of 256 KiB
  freed every other one: used is now 128 KiB, 2730 holes of 48 bytes each
  a 3200-byte request now: does not fit (free space is split up)
  after dropping the roots and collecting: used is 0 KiB
  the same request now: fits
```

That is the honest weakness of a non-moving collector: it can only give back what
it can merge.

## Tests

```
$ make test
mini-gc tests
  alloc and free
  coalescing
  live objects survive
  garbage is collected
  cycles are collected
  a long list does not blow the stack
  the VM builds and drops objects
  randomized graphs against a shadow model
4487 checks, 0 failures
```

The last test is the one worth reading. It builds random object graphs: allocates
pairs and arrays, attaches them to roots and to other objects, overwrites fields
so things become garbage, drops roots, and collects. It keeps an independent
model of the graph and checks, after every collection, that

- every object reachable from a root is still allocated, with the same type and
  length, and
- every object that is not reachable has been freed, and
- every allocated block in the arena belongs to some object the model knows.

### I broke the collector on purpose to check the test notices

A test that never fails is not evidence. Three deliberate mutations:

| mutation | what the suite said |
| --- | --- |
| stop tracing a pair's `cdr` | `reachable object 12 was freed`, and the live-list unit test failed |
| free nothing, just clear the mark (leak) | `used is 0 when nothing is rooted, got 960`, `unreachable object 1 was not freed` |
| skip the coalescing pass after sweeping | `heap: two free blocks in a row at offset 48` |

All three were caught, and the collector was restored after each one.

## Four bugs this caught in itself

**1. Merging free blocks inside the sweep was wrong, twice.** The sweep merged a
free block with the next one if the next was free, but during a sweep the next
block has not been visited yet, so it still looks live and the merge is skipped.
The arena ended up with runs of adjacent free blocks, which is exactly the
fragmentation the collector exists to undo. The second attempt (merge after
freeing the current block) had the same flaw for the same reason. The fix is a
separate `heap_coalesce` pass over the whole arena after sweeping, and it is
covered by the integrity check and by the third mutation above.

**2. The integrity check found the fragmentation, not the demos.** `heap_check`
walks the arena and asserts that no two free blocks are adjacent. Every demo
printed correct numbers while the arena was in a state the allocator should
never produce. If the check had not existed, this would have shipped as "works".

**3. The randomized test was wrong before the collector was.** The first version
kept a shadow model that only re-synced at explicit collections. A collection can
also happen *inside* an allocation, and the allocation that follows it can
immediately reuse a block the model still believed in. The test then wrote
through a stale pointer into a different object, corrupted the arena, and
reported the collector as broken. The fix: re-sync after any collection, and
treat a block whose type or length changed as reused. A test that models reuse
has to know about reuse.

**4. The fragmentation demo was not fragmenting anything.** It allocated 4,000
pairs in a heap with room for 5,461, so 64 KiB of clean space sat at the end and
the "big" request fitted immediately. The demo was reporting the opposite of what
it claimed. Fixed by allocating until the allocator refuses, so the heap is
genuinely full before every other object is freed.

There was also the usual `-std=c11` trap: `clock_gettime` is POSIX, and without
`_POSIX_C_SOURCE` it is implicitly declared as returning `int`, which is the same
class of bug as yesterday's `strdup`. It is a warning, and the warning is easy to
scroll past.

## Limits

- Non-moving, so fragmentation is real. The `frag` demo shows a request failing
  while the free bytes are all there in 48-byte pieces. A compacting or
  mark-and-copy collector would fix it at the cost of invalidating pointers.
- Stop the world, single threaded, no incremental marking and no generations.
- First fit over a linear scan of the arena: allocation is O(blocks), so a heap
  with thousands of small blocks allocates slowly.
- Fixed-size arena chosen at `heap_new`; no growth.
- Precise roots, so C code that wants an object to survive has to put it in a
  registered root span. The VM does this correctly; ad-hoc C code has to be
  careful, and that is the main hazard of this design.
- No finalizers, no weak references, and no type metadata beyond the three object
  kinds the VM uses.
- The VM's instruction set is deliberately tiny: no closures, no strings beyond
  the object type, no call frames (a program is one flat instruction array).

## What I learned

- The two-phase structure of a collector (mark, then sweep) is easy. The
  invariants around it are what break: "no two free blocks adjacent" is a
  property nobody checks by looking at demo output, and it was broken for two
  attempts in a row.
- A randomized test needs a model that understands the same lifetime rules as the
  system under test. My first model did not know that allocation can collect, so
  it accused a correct collector of corrupting memory.
- Mutation testing is cheap and decisive: three small edits turned "4487 checks
  pass" into a statement about what those checks actually cover.
- Writing the test to prove "reachable survives" is much easier than proving
  "unreachable is freed", because the second one depends on when the check runs.
  Checking it immediately after a collection, before anything else allocates, is
  the only moment the answer is unambiguous.

## AI assistance

Built with an AI coding agent (Instinct), directed and reviewed by Amrithesh Mt:
the heap layout, the collector, the VM, the test suite and this README were
produced in that session, and every number above is copied from real runs of this
code. It is not a copy of an existing collector. The bugs listed above are real
failures hit while building it, kept in rather than tidied away.
