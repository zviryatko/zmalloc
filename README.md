# zmalloc

A `malloc` for musl libc (Alpine Linux) with the chunk / page / run layout of
PHP's Zend Memory Manager, plus a policy for giving freed memory back to the
kernel. Drop it in with `LD_PRELOAD` or link it into the program.

It exists because musl's own allocator (mallocng) is compact but slow on
allocation-heavy code and returns every freed group to the kernel at once, so
runtimes that allocate and free in bursts (Ruby, PHP without ZendMM, Rails apps,
JSON/XML processing) spend much of their time in `mmap`, `munmap` and page
faults. jemalloc and mimalloc fix the speed but keep, and keep growing, a lot of
resident memory. zmalloc aims at the middle: allocation as cheap as ZendMM's,
with a bounded amount of freed memory kept resident (16 MB by default).

It is built for processes that allocate from one thread at a time: PHP (NTS),
Ruby and Python with their global locks, nginx Unit and php-fpm workers. There
is one lock around every operation; library threads pay an uncontended atomic.

[![ci](https://github.com/zviryatko/zmalloc/actions/workflows/ci.yml/badge.svg)](https://github.com/zviryatko/zmalloc/actions/workflows/ci.yml)

## Quick start on Alpine

```sh
apk add build-base linux-headers
make                       # build/libzmalloc.so (+ -stats and -debug variants)
make test                  # conformance, realloc, alignment, threads/fork, stress, memory return
make install PREFIX=/usr/local

LD_PRELOAD=/usr/local/lib/libzmalloc.so php app.php
LD_PRELOAD=/usr/local/lib/libzmalloc.so ruby --yjit app.rb
```

In a container image, set it once for every process:

```dockerfile
RUN apk add --no-cache build-base linux-headers \
 && git clone https://github.com/zviryatko/zmalloc /tmp/zmalloc \
 && make -C /tmp/zmalloc install PREFIX=/usr/local && rm -rf /tmp/zmalloc \
 && apk del build-base linux-headers
ENV LD_PRELOAD=/usr/local/lib/libzmalloc.so
```

To build it into a program instead, compile `src/zmalloc.c` with it (also for
`-static` binaries: musl lets a program define `malloc`, `free`, `calloc`,
`realloc`, `aligned_alloc`, `posix_memalign` and `malloc_usable_size` and uses
them for its own internal allocations). `make test-linked` runs the tests that
way. It also works on glibc systems, which is how the Ubuntu CI job runs.

Requirements: Linux with `mmap`, `madvise`, `mremap`; x86_64 and aarch64 are
tested, any 64-bit target with 4 KB pages should work. On a kernel with larger
pages (16 KB or 64 KB, as on some aarch64, ppc64le and loongarch64 systems)
zmalloc still works but never purges: freed memory comes back only when a
whole chunk empties. GCC or clang.

## How allocation works

Every block except the largest lives in a **chunk**: a 2 MB mapping aligned to
2 MB, split into 512 pages of 4 KB. The first four pages hold a 32-byte
**page record** for each page, page 4 holds the chunk header, pages 5 to 511
hold data.

![chunk layout](docs/chunk.svg)

Three size tiers share that layout:

| request size | tier | how it is placed |
|---|---|---|
| 1 … 14,336 B | **small** | a slot in a *run*: 1–7 pages dedicated to one of 35 size classes: 16, 32, 48, … 3,072 B in 16-byte steps, then 3,584, 4,096, 5,120, 6,144, 7,168, 8,192, 10,240, 12,288, 14,336 B (jemalloc's 1.25× steps) |
| 14,337 B … 2,076,672 B | **large** | a run of whole pages, found first-fit in the chunk's page bitmap |
| larger | **huge** | its own 2 MB-aligned mapping, size rounded up to 2 MB (untouched tail pages cost no memory) |

`malloc(size)` for a small object:

1. `bin = table[(size + 15) / 16]`, an 897-entry lookup filled at start-up.
2. Take the bin's current run. If there is none, ask the page layer for the
   bin's run size (1–7 pages) and initialise its page record.
3. Pop a slot from the run's intrusive free list; if the list is empty, take
   the next never-used slot at the bump pointer. `used++`.
4. If the run is now full, drop it from the bin's list of runs with room.

![a run](docs/run.svg)

Large blocks ask the page layer for *n* consecutive pages: chunks that still
have free pages sit on their own list, oldest first; each is scanned with a
word-at-a-time, count-trailing-zeros walk over its 512-bit `used_map`; if none
fits, a new chunk is mapped. Huge blocks are `mmap`'d 2 MB aligned and recorded
on a list; `realloc` grows them with `mremap`, so a growing buffer never copies.

## How freeing works

`free(p)`:

1. `chunk = p & ~(2 MB − 1)`; `record = chunk->pages[(p − chunk) >> 12]`. There
   is no header in front of the object. If `p` is itself 2 MB aligned it is a
   huge block (no pointer inside a chunk can be, the first data page is page 5),
   and the mapping is unmapped.
2. **Small**: if the record is a continuation page, step back to the run's
   first page. Push `p` on the run's free list, `used--`. When `used` reaches 0
   the run's pages return to the chunk at once, unless this is the bin's only
   run with room (that one is kept and its bump pointer reset, so a bin that
   oscillates around empty does not cost a page round-trip per cycle). A run
   that was full goes back on the bin's list.
3. **Large**: the pages return to the chunk.

Freed pages are **dirty**: still resident, counted per chunk and globally. When
the dirty total exceeds `ZMALLOC_RETAIN_KB` (16 MB) a purge runs, stopping once
it is down to half the cap:

1. empty chunks: one `madvise(MADV_DONTNEED)` over the whole chunk body;
2. runs of at least 4 dirty pages, found with the per-chunk `dirty_map`;
3. only when more than twice over the cap: every free run that contains a dirty
   page, clean pages included, so scattered pages cost one call per run instead
   of one per page.

A chunk with no live pages is unmapped on the spot unless it is one of the
`ZMALLOC_CACHE_CHUNKS` (1) empty chunks kept around, and `malloc_trim(0)`
releases everything the cap kept (a useful request-end hook for servers).
Compared with ZendMM, whose free lists are global per size class and which only
reclaims at the end of a PHP request, zmalloc pays two bytes per page record
for a live-object count and gets page-level reclamation without a request
boundary.

`calloc` skips the `memset` when the pages it got are clean (never touched, or
dropped with `MADV_DONTNEED`, which reads back as zeros). `posix_memalign` and
`aligned_alloc` use a size class that is a multiple of the alignment for small
sizes (runs start on page boundaries, slots sit at `k × size`), a page run for
alignments up to 4 KB, and a huge mapping beyond. `malloc_usable_size` reads
the page record without taking the lock; Ruby's GC calls it on every
allocation and free.

Every chunk and huge block is also recorded in a two-level **address map**
with one entry per 2 MB of address space (a 128 KB table of 64 KB leaves,
mapped on first use). `free`, `realloc` and `malloc_usable_size` look a
pointer up there before reading anything at its address, so a pointer that
zmalloc never handed out (a stack address, a block from another allocator,
ld.so's start-up allocator under glibc `LD_PRELOAD`) never makes `free`
fault: release builds ignore it, the debug build aborts, `realloc` aborts
(its size is unknown) and `malloc_usable_size` returns 0. Huge blocks are
found through the same map in constant time.

## Tuning

| environment variable | default | meaning |
|---|---|---|
| `ZMALLOC_RETAIN_KB` | 16384 | freed memory allowed to stay resident before a purge; larger = fewer page faults on re-use, more idle RSS |
| `ZMALLOC_CACHE_CHUNKS` | 1 | completely empty 2 MB chunks kept mapped instead of unmapped |
| `ZMALLOC_MADV` | `dontneed` | `free` uses `MADV_FREE` (lazy, cheaper, `calloc` must zero), `none` never purges |
| `ZMALLOC_THP` | 0 | `1`: `madvise(MADV_HUGEPAGE)` on chunks (needs `/sys/kernel/mm/transparent_hugepage/enabled` = `madvise` or `always`) |
| `ZMALLOC_STATS` | 0 | `1` with `libzmalloc-stats.so`: print operation counters at exit |

A memory-tight worker might run with `ZMALLOC_RETAIN_KB=4096`; a latency-tight
one with `ZMALLOC_RETAIN_KB=65536 ZMALLOC_CACHE_CHUNKS=8`.
`ZMALLOC_RETAIN_KB=0` purges in batches of at least 256 KB, not on every
free; the two size settings are clamped (64 GB, 4,096 chunks).

Every build checks frees and free lists:

- a small pointer must be the start of a slot that was handed out (an
  interior or never-used pointer aborts);
- a double free of a small block aborts: a freed slot holds a per-slot marker
  in its second word, and only a block that holds it is looked up in its run's
  free list;
- free-list links are stored XOR-ed with a per-process secret (from the
  kernel's `AT_RANDOM`) and the slot address, and `malloc` aborts on a link
  that leaves its run, so a write after free cannot hand out an arbitrary
  address.

`libzmalloc-debug.so` also poisons freed memory and checks every `free`
against the run's whole free list.

zmalloc, like every lock-based `malloc`, is not async-signal-safe. A signal
handler that calls `malloc` while its thread is inside `malloc` aborts with
`malloc re-entered by the thread that holds its lock` instead of hanging (the
lock word holds the owner's thread id). If `madvise` fails, purging recovers:
`MADV_FREE` falls back to `MADV_DONTNEED`, a transient error is retried at the
next purge, and only `EINVAL` for `MADV_DONTNEED` turns purging off.

## PHP-FPM

Two ways to use zmalloc under PHP-FPM, measured on Drupal 11 (Alpine 3.24,
PHP 8.4, SQLite, 4 workers, page caches off; `bench/drupal/`):

| set-up | req/s vs stock | worker memory (PSS, 4 workers) |
|---|---|---|
| stock PHP: ZendMM + musl | 100 % | 63 MB |
| **ZendMM + zmalloc preloaded** | **107 %** | 68 MB |
| `USE_ZEND_ALLOC=0` + zmalloc + `USE_TRACKED_ALLOC=1` | 90 % | 89 MB |
| same with `ZMALLOC_RETAIN_KB=4096` | 85 % | 57 MB |
| `USE_ZEND_ALLOC=0` + musl + `USE_TRACKED_ALLOC=1` | 68 % | 51 MB |

**Keep ZendMM and preload zmalloc** (`LD_PRELOAD` only). The gain comes from
the libraries next to PHP that call `malloc` themselves: on this site SQLite
takes about 100 page faults and 13 extra `mmap`/`munmap` pairs per request under
musl, which returns freed groups to the kernel at once; with zmalloc it takes
none.

**`USE_ZEND_ALLOC=0` needs `USE_TRACKED_ALLOC=1` and `report_memleaks=0`**
under any allocator, musl's included. At request end PHP frees the contents of
objects that are still alive (Drupal's service container keeps cycles) but not
the objects themselves, and relies on ZendMM discarding its whole heap. Without
ZendMM that memory is never freed: about 260 KB per Drupal request, 980 MB
across 4 workers after 3,000 requests. The tracked allocator frees what is left
at the end of each request, and only does so when `report_memleaks` is off:

```sh
USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1 LD_PRELOAD=/usr/local/lib/libzmalloc.so \
    php-fpm -d report_memleaks=0
```

ZendMM stays ahead of every general `malloc` here: its `efree` pushes the block
on a free list with no lock and no bookkeeping, and at request end PHP skips
freeing objects one by one and resets the heap. The 10 % gap between stock
ZendMM and zmalloc + tracking splits into the tracked allocator's hash table
(about 2 ms per request), zmalloc's per-call cost (lock, per-run counts that let
it return memory), and the full shutdown.

## Tests

`make test` runs each test under `LD_PRELOAD` with the release and the debug
build; `make test-linked` runs them with zmalloc compiled in. The rules come
from the C standard, POSIX, and what musl, glibc and jemalloc actually do:

| test | rules checked |
|---|---|
| `conformance` | C11 contract; `malloc(0)` is a unique freeable pointer (musl, glibc); every pointer 16-byte aligned (musl guarantee, glibc `MALLOC_ALIGNMENT`); `calloc` zeroes recycled memory and fails on overflow; impossible sizes return `NULL` with `ENOMEM`; `malloc_usable_size(p) >= size` and writing that much is safe (glibc, musl); live blocks never overlap |
| `realloc` | content kept across every tier change (16 B → 33 MB → 1 B), `realloc(NULL, n)`, `realloc(p, 0)` (musl and glibc styles), a failed `realloc` leaves the block intact |
| `align` | POSIX `posix_memalign` `EINVAL` cases; alignments 8 B … 4 MB with sizes 0 … 3 MB; `aligned_alloc`/`memalign` as glibc and musl implement them; aligned blocks are ordinary blocks (`realloc`, `free`, usable size) |
| `threads` | 8 threads allocating concurrently; blocks freed by a thread other than the allocating one; `fork()` while other threads allocate, the child must be able to allocate (atfork handlers) |
| `stress` | randomised malloc/calloc/realloc/aligned_alloc/free with content, zeroing, alignment and usable-size verification over all size tiers |
| `double_free` | a block freed twice aborts, small or large, whatever else its run holds; a live block whose data matches the freed-slot marker frees normally |
| `return_memory` | the zmalloc-specific property: RSS falls back to the retain cap after freeing 256 MB of page-tier blocks and after freeing one million small objects; `malloc_trim` releases the rest; a 40 MB block costs nothing after `free` |
| `hardening` | `free` of stack, static, unmapped and foreign-mmap pointers never segfaults; an interior pointer and a corrupted free-list link abort; `malloc` from a signal handler that interrupted `malloc` aborts instead of hanging; 300 huge blocks freed out of order; `malloc_trim` returns whether it released memory; `reallocarray`, `valloc`, `pvalloc`, `mallinfo2`; `realloc(p, 0)` as the libc does it |

PHP and Drupal, each under stock PHP (ZendMM), `USE_ZEND_ALLOC=0` with the
libc allocator (musl or glibc), zmalloc, the zmalloc debug build, jemalloc and
mimalloc:

| test | what it checks |
|---|---|
| `tests/php/` | PHP 8.6 CLI scripts: objects (cycles and the cycle collector, destructors, clone, enums, readonly, closures, generators, fibers, `WeakMap`, serialize), arrays (packed and hash tables up to 2^20 elements, copy-on-write, references, sorting, the `array_*` library, SPL), JSON (round trips, pretty print, 3 MB documents, 30,000 small ones, errors and depth limits) and the CLI (child processes with pipes and exit codes, `exec`, output buffering, regex, zlib, CSV files, generated includes). Each script must succeed and produce the same digest of its results as stock PHP |
| `tests/drupal/` | Drupal 11 with the Umami demo profile on php-fpm + nginx + SQLite: admin login, 14 public and admin pages must return the same status and the same HTML (random tokens masked) as stock PHP, then a load of every public page and an admin page; no failed request and no worker crash |

```sh
docker build -f tests/php/Dockerfile.alpine -t zmalloc-php-alpine . && docker run --rm zmalloc-php-alpine
docker build -f tests/php/Dockerfile.debian -t zmalloc-php-debian . && docker run --rm zmalloc-php-debian
docker build -f tests/drupal/Dockerfile.alpine -t zmalloc-umami-alpine . && docker run --rm zmalloc-umami-alpine
docker build -f tests/drupal/Dockerfile.debian -t zmalloc-umami-debian . && docker run --rm zmalloc-umami-debian
```

CI (`.github/workflows/ci.yml`) runs the suite inside Alpine 3.19, 3.21 and
edge containers on x86_64, Alpine 3.21 on aarch64 under QEMU, on Ubuntu with
glibc, builds with `-Werror` and UBSan, and runs the PHP 8.6 and Drupal Umami
tests on Alpine and Debian.

## Benchmarks

`bench/php.sh` and `bench/ruby.sh` compare zmalloc with the system allocator,
jemalloc and mimalloc on PHP CLI scripts and on optcarrot plus Shopify's
yjit-bench; `bench/Dockerfile.php` and `bench/Dockerfile.ruby` build Alpine
images with everything installed, and `bench/drupal/` runs a Drupal 11 site
on nginx + php-fpm. See [bench/README.md](bench/README.md);
the measured tables, including the memory comparison and how the lobsters
RSS gap was traced, are in [bench/RESULTS.md](bench/RESULTS.md).

Numbers from the development machine (Alpine 3.24 containers, Ryzen 7 PRO
7840U, one pinned core, medians), relative to musl mallocng:

| workload | musl | zmalloc | jemalloc 5.3 | mimalloc 2.2 |
|---|---|---|---|---|
| Ruby 3.4 +YJIT, 20 yjit-bench/optcarrot benchmarks, iteration time (geomean) | 100 % | 87 % | 85 % | 90 % |
| same, process boot + warm-up | 100 % | 58 % | 60 % | 62 % |
| same, RSS at end after a full GC (geomean) | 100 % | 103 % | 111 % | 117 % |
| same, system time | 100 % | 24 % | 23 % | 25 % |
| Rails app `lobsters` after the 3.5–14 KB classes, ms per iteration · RSS | 723 · 322 MB | 615 · 315 MB | 591 · 324 MB | |
| Rails app `railsbench`, same run | 1,107 · 126 MB | 1,020 · 119 MB | 1,021 · 120 MB | |
| PHP 8.4 CLI with `USE_ZEND_ALLOC=0`, time vs stock ZendMM (geomean, 6 scripts) | +37 % | +1 % | | |
| replay of 12.3 M recorded PHP malloc/free/realloc calls, ns per call | 116 | 65 | 60 | 92 |
| Drupal 11 on php-fpm, `USE_ZEND_ALLOC=0` + tracked alloc, req/s vs stock ZendMM | 68 % | 90 % | 90 % | 77 % |

The suite rows were measured before the 3.5–14 KB size classes were added
(they changed memory, not speed: see [bench/RESULTS.md](bench/RESULTS.md) for
the before/after and the investigation). The Ruby difference is mostly the kernel: on a 180-frame optcarrot run musl
makes 67,000 `mmap` and 67,000 `munmap` calls and takes 180,000 page faults
where zmalloc makes 700 and 900 and takes 13,000. Inside PHP, ZendMM itself
stays faster per request than any general allocator because the request end
tells it when everything is garbage; zmalloc's place there is the libc traffic
next to it (extensions, libxml, OpenSSL, SQLite: preloading it under stock
ZendMM gave −8 % per php-fpm request on the test scripts and +7 % req/s on
Drupal) and `USE_ZEND_ALLOC=0` set-ups (see [PHP-FPM](#php-fpm)).

## Limits

- One global lock. Fine for PHP, Ruby, Python and most servers that fork
  workers; not for a multithreaded allocator-bound program (use jemalloc or
  mimalloc there).
- `malloc_trim(0)`, `mallinfo`/`mallinfo2` (page-granular), `valloc`,
  `pvalloc`, `reallocarray` and `malloc_stats` are provided; `mallopt` accepts
  nothing (returns 0).
- `realloc(p, 0)` follows the libc it is built against: musl returns a
  minimal block (as mallocng does), glibc frees and returns `NULL`.
- No quarantine: a stale pointer to a slot that was freed and handed out
  again is not detected.
- glibc only: PHP loads shared extensions with `RTLD_DEEPBIND`, so an
  extension can bind to glibc's own `malloc` while PHP uses the preloaded one.
  That breaks every preloaded allocator, jemalloc and mimalloc too, on
  distribution PHP builds (Ubuntu's `php8.3` aborts in `munmap_chunk()` with
  `USE_ZEND_ALLOC=0`); the official Docker images, which build most extensions
  in, work.
- Small sizes are rounded to 16-byte classes (a 24-byte object costs 32 bytes) and 3.5–14 KB requests to 1.25× classes (a 4,097-byte request costs 5 KB; without those classes it would cost a whole 8 KB, which is what made Ruby heaps 10 % larger than under jemalloc).
- Huge blocks are 2 MB granular in address space (not in RSS).

## License

MIT, see [LICENSE](LICENSE).
