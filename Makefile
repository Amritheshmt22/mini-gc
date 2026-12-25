CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -O2 -g -Isrc

LIB_SRC = src/heap.c src/gc.c src/vm.c
LIB_OBJ = $(LIB_SRC:.c=.o)

all: minigc

libminigc.a: $(LIB_OBJ)
	ar rcs $@ $(LIB_OBJ)

minigc: src/demo.o libminigc.a
	$(CC) $(CFLAGS) -o $@ src/demo.o libminigc.a

tests/test_gc: tests/test_gc.o libminigc.a
	$(CC) $(CFLAGS) -o $@ tests/test_gc.o libminigc.a

%.o: %.c src/minigc.h
	$(CC) $(CFLAGS) -c -o $@ $<

test: tests/test_gc
	sh tests/run_tests.sh

clean:
	rm -f $(LIB_OBJ) src/demo.o tests/test_gc.o libminigc.a minigc tests/test_gc

.PHONY: all test clean
