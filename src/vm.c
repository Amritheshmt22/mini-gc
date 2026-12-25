/* A tiny stack VM, just big enough to build object graphs and drop them.
 *
 * The interesting part is not the interpreter, it is the rooting discipline:
 * every value the collector must keep alive has to be reachable from the VM
 * stack or the globals at the moment an allocation happens. Values sitting in
 * C locals are invisible to the collector, so the VM never holds one there
 * across an allocation.
 */
#include "minigc.h"

#include <stdio.h>

void vm_init(VM *vm, Heap *h) {
    vm->heap = h;
    vm->sp = 0;
    vm->steps = 0;
    for (int i = 0; i < VM_GLOBALS; i++) vm->globals[i] = val_int(0);
}

void vm_roots(VM *vm, RootSet *rs) {
    roots_init(rs);
    roots_add(rs, vm->stack, (size_t)vm->sp);
    roots_add(rs, vm->globals, VM_GLOBALS);
}

static void push(VM *vm, Value v) {
    if (vm->sp >= VM_STACK_MAX) {
        fprintf(stderr, "vm: stack overflow\n");
        return;
    }
    vm->stack[vm->sp++] = v;
}

static Value pop(VM *vm) {
    if (vm->sp <= 0) {
        fprintf(stderr, "vm: stack underflow\n");
        return val_int(0);
    }
    return vm->stack[--vm->sp];
}

static void print_value(Value v) {
    if (v.tag == TAG_INT) {
        printf("%ld\n", v.as.i);
    } else if (!v.as.o || (v.as.o->flags & BLOCK_FREE)) {
        printf("<collected>\n");
    } else {
        switch (v.as.o->type) {
        case OBJ_PAIR: printf("<pair>\n"); break;
        case OBJ_ARRAY: printf("<array len=%u>\n", v.as.o->len); break;
        case OBJ_STRING: printf("<string>\n"); break;
        default: printf("<obj>\n"); break;
        }
    }
}

#define REQUIRE_OBJ(v, what)                                                     \
    do {                                                                         \
        if ((v).tag != TAG_OBJ || !(v).as.o || ((v).as.o->flags & BLOCK_FREE)) {  \
            fprintf(stderr, "vm: %s needs a live object\n", (what));              \
            return -1;                                                           \
        }                                                                        \
    } while (0)

int vm_run(VM *vm, const Insn *code, size_t ninsn) {
    size_t ip = 0;
    while (ip < ninsn) {
        Insn in = code[ip++];
        vm->steps++;

        switch (in.op) {
        case OP_HALT:
            return 0;

        case OP_PUSH: push(vm, val_int(in.arg)); break;
        case OP_POP:  pop(vm); break;
        case OP_DUP: {
            if (vm->sp <= 0) { fprintf(stderr, "vm: stack underflow\n"); return -1; }
            push(vm, vm->stack[vm->sp - 1]);
            break;
        }

        case OP_CONS: {
            Value cdr = pop(vm);
            Value car = pop(vm);
            RootSet rs;
            vm_roots(vm, &rs);
            Block *b = gc_cons(vm->heap, &rs, car, cdr);
            if (!b) { fprintf(stderr, "vm: out of memory\n"); return -1; }
            push(vm, val_obj(b));
            break;
        }

        case OP_CAR:
        case OP_CDR: {
            Value v = pop(vm);
            REQUIRE_OBJ(v, in.op == OP_CAR ? "car" : "cdr");
            if (v.as.o->type != OBJ_PAIR) { fprintf(stderr, "vm: not a pair\n"); return -1; }
            Value *p = (Value *)block_payload(v.as.o);
            push(vm, in.op == OP_CAR ? p[0] : p[1]);
            break;
        }

        case OP_NEWARR: {
            long n = in.arg;
            if (n < 0 || vm->sp < n) { fprintf(stderr, "vm: bad array size\n"); return -1; }
            RootSet rs;
            vm_roots(vm, &rs);                 /* the n values are still on the stack */
            Block *b = gc_array(vm->heap, &rs, (uint32_t)n);
            if (!b) { fprintf(stderr, "vm: out of memory\n"); return -1; }
            Value *items = (Value *)block_payload(b);
            for (long i = 0; i < n; i++) items[i] = vm->stack[vm->sp - n + i];
            vm->sp -= (int)n;
            push(vm, val_obj(b));
            break;
        }

        case OP_AGET: {
            Value idx = pop(vm);
            Value arr = pop(vm);
            REQUIRE_OBJ(arr, "array index");
            if (arr.as.o->type != OBJ_ARRAY) { fprintf(stderr, "vm: not an array\n"); return -1; }
            if (idx.tag != TAG_INT || idx.as.i < 0 || (uint32_t)idx.as.i >= arr.as.o->len) {
                fprintf(stderr, "vm: array index out of range\n");
                return -1;
            }
            Value *items = (Value *)block_payload(arr.as.o);
            push(vm, items[idx.as.i]);
            break;
        }

        case OP_ASET: {
            Value val = pop(vm);
            Value idx = pop(vm);
            Value arr = pop(vm);
            REQUIRE_OBJ(arr, "array store");
            if (arr.as.o->type != OBJ_ARRAY) { fprintf(stderr, "vm: not an array\n"); return -1; }
            if (idx.tag != TAG_INT || idx.as.i < 0 || (uint32_t)idx.as.i >= arr.as.o->len) {
                fprintf(stderr, "vm: array index out of range\n");
                return -1;
            }
            Value *items = (Value *)block_payload(arr.as.o);
            items[idx.as.i] = val;
            break;
        }

        case OP_ALEN: {
            Value arr = pop(vm);
            REQUIRE_OBJ(arr, "array length");
            push(vm, val_int(arr.as.o->len));
            break;
        }

        case OP_ADD: case OP_SUB: case OP_MUL: case OP_LT: case OP_EQ: {
            Value b = pop(vm), a = pop(vm);
            long result = 0;
            if (in.op == OP_EQ) {
                if (a.tag == TAG_INT && b.tag == TAG_INT) result = a.as.i == b.as.i;
                else if (a.tag == TAG_OBJ && b.tag == TAG_OBJ) result = a.as.o == b.as.o;
                else result = 0;
            } else {
                if (a.tag != TAG_INT || b.tag != TAG_INT) {
                    fprintf(stderr, "vm: arithmetic on a non-integer\n");
                    return -1;
                }
                switch (in.op) {
                case OP_ADD: result = a.as.i + b.as.i; break;
                case OP_SUB: result = a.as.i - b.as.i; break;
                case OP_MUL: result = a.as.i * b.as.i; break;
                case OP_LT:  result = a.as.i < b.as.i; break;
                default: break;
                }
            }
            push(vm, val_int(result));
            break;
        }

        case OP_JMP: ip = (size_t)in.arg; break;
        case OP_JZ: {
            Value v = pop(vm);
            if (v.tag != TAG_INT || v.as.i == 0) ip = (size_t)in.arg;
            break;
        }

        case OP_LOADG: {
            if (in.arg < 0 || in.arg >= VM_GLOBALS) { fprintf(stderr, "vm: bad global\n"); return -1; }
            push(vm, vm->globals[in.arg]);
            break;
        }
        case OP_STOREG: {
            if (in.arg < 0 || in.arg >= VM_GLOBALS) { fprintf(stderr, "vm: bad global\n"); return -1; }
            vm->globals[in.arg] = pop(vm);
            break;
        }

        case OP_PRINT: print_value(pop(vm)); break;

        default:
            fprintf(stderr, "vm: bad opcode %u\n", in.op);
            return -1;
        }
    }
    return 0;
}
