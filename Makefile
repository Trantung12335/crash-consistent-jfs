# Crash-consistent journaling file system (course project 9)
# Targets: all (default), test, crash, experiments, clean

CC      ?= gcc
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra
CFLAGS  += -D_GNU_SOURCE -pthread -Isrc
LDLIBS  += -pthread

PROGNAMES := jfs crashtest bench
LIBSRC  := $(filter-out $(addprefix src/,$(addsuffix .c,$(PROGNAMES))),$(wildcard src/*.c))
LIBOBJ  := $(patsubst src/%.c,build/%.o,$(LIBSRC))
HEADERS := $(wildcard src/*.h)
PROGS   := $(patsubst src/%.c,build/%,$(wildcard $(addprefix src/,$(addsuffix .c,$(PROGNAMES)))))
TESTS   := $(patsubst tests/%.c,build/%,$(wildcard tests/test_*.c))

.PHONY: all test crash experiments clean
.SECONDARY:

all: $(PROGS) $(TESTS)

build:
	mkdir -p build

build/tmp: | build
	mkdir -p build/tmp

build/%.o: src/%.c $(HEADERS) | build
	$(CC) $(CFLAGS) -c $< -o $@

build/test_%: tests/test_%.c tests/test.h $(LIBOBJ) | build/tmp
	$(CC) $(CFLAGS) $< $(LIBOBJ) -o $@ $(LDLIBS)

build/%: src/%.c $(LIBOBJ) | build
	$(CC) $(CFLAGS) $< $(LIBOBJ) -o $@ $(LDLIBS)

# Run every unit / functional / negative test. Fails on the first failing binary.
test: all | build/tmp
	@set -e; for t in $(TESTS); do echo "== $$t"; ./$$t; done; \
	for t in tests/test_*.sh; do echo "== $$t"; bash $$t; done; echo "ALL TESTS PASSED"

# Bounded crash matrix (see scripts/experiments.sh for the full set)
crash: all
	./scripts/crash_matrix.sh

experiments: all
	./scripts/experiments.sh

clean:
	rm -rf build work
