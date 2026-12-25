#!/bin/sh
# Builds the test binary and runs it. Every check inside is a CHECK() that
# prints a line on failure; the exit status is non-zero if anything failed.
set -u
cd "$(dirname "$0")/.." || exit 1

make tests/test_gc >/dev/null || { echo "FAIL: test binary did not build"; exit 1; }
./tests/test_gc
