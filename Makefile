# zmalloc — build, test, install.
#
#   make              libzmalloc.so (+ -stats and -debug variants) in build/
#   make test         conformance/stress tests under LD_PRELOAD, release and debug builds
#   make test-linked  the same tests with zmalloc linked into the executable
#   make install      PREFIX=/usr/local (DESTDIR honoured)
#   make bench        helper binary for bench/*.sh
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
PREFIX  ?= /usr/local
B       ?= build

LIB      = $(B)/libzmalloc.so
LIBS     = $(LIB) $(B)/libzmalloc-stats.so $(B)/libzmalloc-debug.so
TESTS    = conformance realloc align threads stress return_memory double_free heap
TEST_BINS   = $(TESTS:%=$(B)/tests/%)
LINKED_BINS = $(TESTS:%=$(B)/tests/%-linked)

all: $(LIBS)

$(B) $(B)/tests:
	mkdir -p $@

SRCS     = src/zmalloc.c src/zmalloc-heap.c

$(LIB): $(SRCS) | $(B)
	$(CC) $(CFLAGS) -shared -fPIC -fvisibility=hidden -o $@ $(SRCS) -lpthread

$(B)/libzmalloc-stats.so: $(SRCS) | $(B)
	$(CC) $(CFLAGS) -DZMALLOC_STATS -shared -fPIC -fvisibility=hidden -o $@ $(SRCS) -lpthread

$(B)/libzmalloc-debug.so: $(SRCS) | $(B)
	$(CC) -O1 -g -Wall -Wextra -DZMALLOC_DEBUG -DZMALLOC_STATS -shared -fPIC -fvisibility=hidden -o $@ $(SRCS) -lpthread

$(B)/tests/%: tests/%.c tests/test.h | $(B)/tests
	$(CC) $(CFLAGS) -o $@ $< -lpthread -ldl

$(B)/tests/%-linked: tests/%.c $(SRCS) tests/test.h | $(B)/tests
	$(CC) $(CFLAGS) -o $@ tests/$*.c $(SRCS) -lpthread -ldl

test: $(LIB) $(B)/libzmalloc-debug.so $(TEST_BINS)
	tests/run.sh $(LIB) $(TEST_BINS)
	tests/run.sh $(B)/libzmalloc-debug.so $(TEST_BINS)

test-linked: $(LINKED_BINS)
	tests/run.sh - $(LINKED_BINS)

install: $(LIB)
	install -D -m 755 $(LIB) $(DESTDIR)$(PREFIX)/lib/libzmalloc.so

bench: $(LIB) $(B)/runstat

$(B)/runstat: bench/runstat.c | $(B)
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -rf $(B)

.PHONY: all test test-linked install bench clean
