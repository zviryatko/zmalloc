# Measured results

All numbers from one machine (Ryzen 7 PRO 7840U, Alpine 3.24 containers, one
pinned core, medians of 3–5 runs, 2026-11-28). The harness behind them is the
`zend-musl` experiment the allocator came out of; `bench/php.sh` and
`bench/ruby.sh` in this repository reproduce the same comparisons locally.
"libc" is musl mallocng, Alpine's default allocator.

## Ruby 3.4.13 +YJIT: optcarrot and Shopify's yjit-bench

Geometric mean over 20 benchmarks (optcarrot, railsbench, lobsters, shipit,
activerecord, sequel, erubi-rails, liquid-render, liquid-c, liquid-compile,
hexapdf, mail, psych-load, rubocop, ruby-lsp, chunky-png, rubykon, ruby-json,
graphql, fluentd), each value divided by musl's:

| allocator | iteration time | boot + warm-up | RSS at end | peak RSS | system time | page faults |
|---|---|---|---|---|---|---|
| musl mallocng | 100 % | 100 % | 100 % | 100 % | 100 % | 100 % |
| **zmalloc** | **87 %** | **58 %** | **103 %** | **99 %** | 24 % | 9 % |
| jemalloc 5.3 | 85 % | 60 % | 111 % | 103 % | 23 % | 8 % |
| mimalloc 2.2 | 90 % | 62 % | 117 % | 112 % | 25 % | 10 % |

"Boot + warm-up" is process wall time minus the measured iterations: Ruby
start, gem loading, Rails boot and the warm-up iterations. "RSS at end" is read
by the harness after a full GC.

Where the time goes: on a 180-frame optcarrot run musl makes 67,000 `mmap`
and 67,000 `munmap` calls and takes 180,000 page faults (a frame buffer is
allocated and freed per frame, and mallocng returns every freed group to the
kernel at once); zmalloc makes 700 and 900 and takes 13,000. On the Rails
app `lobsters` musl spends 9.3 s of a 31 s run in the kernel.

Selected benchmarks (ms per iteration, lower is better; RSS in MB after the
final GC):

| benchmark | musl | zmalloc | jemalloc | mimalloc |
|---|---|---|---|---|
| lobsters (Rails app) | 972 · 317 MB | 428 · 349 MB | 454 · 330 MB | 447 · 353 MB |
| railsbench (Rails app) | 1,025 · 126 MB | 957 · 119 MB | 968 · 121 MB | 971 · 130 MB |
| activerecord | 84.0 · 71 MB | 82.1 · 68 MB | 81.6 · 69 MB | 82.8 · 75 MB |
| optcarrot (fps, higher is better) | 254 | 280 | 279 | 282 |

### Memory

Two minutes of continuous requests, RSS sampled after every iteration:

| benchmark | musl | zmalloc | zmalloc, 64 MB retain | jemalloc | mimalloc |
|---|---|---|---|---|---|
| railsbench, first → last sample | 129 → 129 MB | 122 → 122 MB | 122 → 122 MB | 123 → 123 MB | 134 → 134 MB |
| lobsters, first → last sample | 325 → 334 MB | 362 → 370 MB | 364 → 382 MB | 334 → 337 MB | 355 → 365 MB |

The lobsters gap was traced with the allocator's own statistics (`-DZMALLOC_STATS`,
`zm_dump_stats()` called from the harness) and `mincore`: zmalloc's free-page
bookkeeping was exact (no clean page resident), small runs were 92 % utilised,
dirty pages were under the 16 MB cap, and the difference sat entirely in
4–16 KB blocks: 110 MB of pages for 71 MB of requests, 11,000 of them 8 KB
blocks holding 4,097–8,192-byte requests. Ruby grows string capacities in
powers of two and allocates capacity + 1 byte for the terminator, so a 4 KB
string costs 8 KB with whole-page rounding and 5 KB with jemalloc's 5 KB
class. zmalloc now has the same 3.5–14 KB classes (see the README). Rerun
with them, interleaved per repetition against jemalloc and musl on the same
machine state (ms per iteration or fps; RSS after the final GC / peak):

| benchmark | musl | zmalloc (3.5–14 KB classes) | jemalloc |
|---|---|---|---|
| lobsters | 723 ms · 322 / 327 MB | 615 ms · **315 / 328 MB** | 591 ms · 324 / 326 MB |
| railsbench | 1,107 ms · 126 / 126 MB | 1,020 ms · **119 / 119 MB** | 1,021 ms · 120 / 120 MB |
| optcarrot | 244 fps · – / 53 MB | 274 fps · – / 56 MB | 271 fps · – / 59 MB |
| liquid-render | 45.7 ms · 34 / 35 MB | 41.6 ms · 35 / 35 MB | 42.1 ms · 36 / 36 MB |
| hexapdf | 1,657 ms · 74 / 210 MB | 1,478 ms · 77 / 174 MB | 1,119 ms · 143 / 223 MB |

zmalloc now has the lowest RSS of the three on every benchmark at jemalloc's
speed, with one exception worth knowing about: hexapdf allocates and drops
large buffers in bursts, and with the default 16 MB retain cap zmalloc pays
page faults to re-touch what it gave back (3.3 M faults, 5.5 s of system time
against jemalloc's 0.7 M and 1.5 s). `ZMALLOC_RETAIN_KB=65536` is the knob for
that workload; jemalloc's answer to the same trade-off is 67 MB more resident
memory. The suite-wide table at the top was measured before the classes
were added; a full rerun was started and stopped (machine clock-state drift
over a two-hour run made rows measured at different times incomparable), so
the interleaved table in this section is the reference for the final code.

## PHP 8.4.28 CLI

Six scripts (Zend/bench.php, strings, objects, json, dom, composite), time
relative to stock PHP (ZendMM for PHP memory, libc for the rest):

| configuration | time (geomean) | RSS after frees, composite script |
|---|---|---|
| stock ZendMM + libc | 100 % | 181 MB |
| stock ZendMM + zmalloc preloaded for libc traffic | 92 % | |
| `USE_ZEND_ALLOC=0` + libc (musl) | 137 % | |
| `USE_ZEND_ALLOC=0` + zmalloc | 101 % | 28 MB |
| `USE_ZEND_ALLOC=0` + jemalloc | 97 % | 77 MB after free in the allocator-only replay |
| `USE_ZEND_ALLOC=0` + mimalloc (Alpine build) | 4× slower: copies on every large realloc | |

php-fpm, one worker, 300 requests of a 34 MB-peak script: stock ZendMM
35.2 ms/request at 42 MB idle RSS; stock ZendMM with zmalloc preloaded
33.2 ms; `USE_ZEND_ALLOC=0` + zmalloc 55.2 ms at 16.5 MB (46.9 ms at 30 MB
with a 64 MB retain cap); `USE_ZEND_ALLOC=0` + musl 84.7 ms at 10.4 MB;
jemalloc 51.1 ms, growing from 101 to 184 MB over the 300 requests.

## Drupal 11 on php-fpm (2026-11-29)

`bench/drupal/`: Drupal 11.4 with SQLite and 200 articles, page caches off,
nginx and 4 static php-fpm workers (PHP 8.4.28, Alpine 3.24), ApacheBench with
4 clients, 1,000 requests each on the front page, an article and a tag listing,
all configurations interleaved over 3 rounds (per-round spread 1–2 %). PSS is
summed over the 4 workers after all 3,000 requests, idle.

| configuration | req/s (mean of 3 pages) | vs stock | p99 | PSS |
|---|---|---|---|---|
| stock ZendMM + musl | 100.8 | 100 % | 48 ms | 63 MB |
| **stock ZendMM + zmalloc preloaded** | **107.4** | **107 %** | 46 ms | 68 MB |
| `USE_ZEND_ALLOC=0` + `USE_TRACKED_ALLOC=1` + musl | 68.5 | 68 % | 68 ms | 51 MB |
| same + zmalloc | 90.6 | 90 % | 53 ms | 89 MB |
| same + zmalloc, `ZMALLOC_RETAIN_KB=4096` | 85.7 | 85 % | 56 ms | 57 MB |
| same + jemalloc | 90.3 | 90 % | 53 ms | 76 MB |
| same + mimalloc | 77.9 | 77 % | 60 ms | 97 MB |
| `USE_ZEND_ALLOC=0` + musl, no tracking | 70.8 | 70 % | 66 ms | 891 MB, growing |
| `USE_ZEND_ALLOC=0` + zmalloc, no tracking | 93.0 | 92 % | 51 ms | 982 MB, growing |

The leak without tracking is PHP's: `zend_objects_store_free_object_storage()`
runs the free handler of every object still alive at request end but leaves
the object's own block allocated ("so they show up as leaks"); ZendMM's heap
reset reclaims it, a libc heap never does. Valgrind on `php-cgi -T 4` lists
only `zend_objects_new` / closures / unserialized objects and their property
tables. `USE_TRACKED_ALLOC=1` frees all remaining blocks at request end, but
only when `report_memleaks=0`.

Where the time goes, one worker, perf at 3 kHz, per request of the article page:

| | stock ZendMM | ZendMM + zmalloc | zmalloc + tracking |
|---|---|---|---|
| ms per request | 33.5 | 29.9 | 35.9 |
| user / system ms | 23.0 / 9.8 | 21.4 / 7.9 | 27.0 / 8.2 |
| minor page faults | 570 | 39 | 39 |
| `munmap` calls | 21 | 8 | 8 |

- ZendMM + zmalloc vs stock: SQLite's own `malloc` traffic. Under musl,
  freed groups go back to the kernel, so SQLite page-cache and statement
  buffers are faulted in again on the next query (about 100 faults per request
  inside `sqlite3_step`). The 8 `munmap` left in both are PHP Fiber stacks.
- zmalloc + tracking vs ZendMM + zmalloc (6 ms): the tracked allocator's hash
  insert/delete per call and its sweep, about 2.2 ms; zmalloc's `malloc`/`free`
  through the PLT, lock and per-run bookkeeping, about 1.4 ms against ZendMM's
  0.6 ms for the same calls; the full executor shutdown that ZendMM's fast
  shutdown skips, about 0.4 ms.
- About a third of every configuration's time is the kernel resolving paths:
  SQLite checks for a hot journal with `access()` on every read lock (450 per
  request) and opcache stats the files, through overlayfs, btrfs and SELinux
  on this machine. It is the same for all allocators and dilutes the
  differences above.

## PHP 8.6.1 and Drupal Umami, musl and glibc (2026-12-20)

`tests/php/` and `tests/drupal/` after the issue #3 fixes, official
`php:8.6-fpm-alpine` and `php:8.6-fpm-trixie` images (both ZTS builds), on a
4-vCPU cloud container, unpinned, so differences under about 10 % are noise.
Raw output: [results/2026-12-20-php86-cases.txt](results/2026-12-20-php86-cases.txt)
and [results/2026-12-20-umami-php86.txt](results/2026-12-20-umami-php86.txt).
Every configuration passed and produced the same results as stock PHP.

PHP CLI scripts, wall time vs stock PHP (median of 3) · peak RSS MB:

| script | libc musl | zmalloc musl | jemalloc musl | mimalloc musl | libc glibc | zmalloc glibc | jemalloc glibc | mimalloc glibc |
|---|---|---|---|---|---|---|---|---|
| objects | 132 % · 58 | 93 % · 54 | 107 % · 68 | 103 % · 70 | 92 % · 58 | 101 % · 58 | 113 % · 72 | 91 % · 61 |
| arrays | 109 % · 131 | 105 % · 110 | 66 % · 127 | 106 % · 154 | 55 % · 129 | 101 % · 114 | 57 % · 134 | 50 % · 133 |
| json | 143 % · 115 | 111 % · 104 | 105 % · 102 | 246 % · 122 | 132 % · 108 | 114 % · 108 | 117 % · 106 | 120 % · 114 |
| cli | 122 % · 53 | 114 % · 52 | 113 % · 58 | 472 % · 67 | 102 % · 54 | 104 % · 56 | 101 % · 61 | 97 % · 64 |

`arrays` is the outlier: zmalloc and ZendMM both take about 620,000 page
faults there against 44,000–66,000 for glibc and jemalloc, because both unmap a
huge block (> 2 MB) on free and fault it in again on the next one. Keeping a
few freed huge mappings would close that gap; it is not part of this change.

Drupal 11.5 Umami demo (SQLite, page caches off, 4 static fpm workers,
`USE_ZEND_ALLOC=0 USE_TRACKED_ALLOC=1` for all but zendmm), 500 requests per
URL on six public pages plus 100 on `/admin/content`, 4 clients; req/s is the
harmonic mean over the URLs, RSS summed over the workers afterwards:

| config | musl req/s | musl RSS MB | glibc req/s | glibc RSS MB |
|---|---|---|---|---|
| zendmm (stock) | 71.4 (100 %) | 339 | 78.9 (100 %) | 364 |
| libc | 43.8 (61 %) | 276 | 57.5 (73 %) | 335 |
| zmalloc | 57.5 (80 %) | 308 | 59.4 (75 %) | 309 |
| zmalloc-debug | 48.8 (68 %) | 307 | 47.7 (60 %) | 326 |
| jemalloc | 60.9 (85 %) | 321 | 61.5 (78 %) | 338 |
| mimalloc | 50.8 (71 %) | 353 | 58.2 (74 %) | 353 |

The fixes themselves cost little: on the PHP scripts the old and new
`libzmalloc.so` were within 1–2 % of each other in CPU time (7 runs each,
inside the run-to-run spread).

## Allocator alone

Replay of 12.3 million recorded PHP malloc/free/realloc calls, ns per call:
musl 116, mimalloc 92, glibc (host) 77, zmalloc 65, jemalloc 60. On
allocation-heavy synthetic patterns (random free and re-allocate, bursts)
musl is 3–5× slower than zmalloc; jemalloc is the only faster allocator and
keeps freed memory resident (77 MB after free where zmalloc keeps 10–32 MB
and musl 4 MB).

## Unpinned run, all cores (2026-11-28)

`bench/php.sh 5` and `bench/ruby.sh 3` in the Alpine 3.21 Docker images, no
`CPU=` pinning, on a 32-CPU x86_64 host (PHP 8.4.27, Ruby 3.3.14 +YJIT). Full
tables: `bench/results/2026-11-28-php-unpinned.txt` and
`bench/results/2026-11-28-ruby-unpinned.txt`.

PHP, wall time against stock ZendMM, `USE_ZEND_ALLOC=0` + allocator:

| script | musl | zmalloc | jemalloc | mimalloc |
|---|---|---|---|---|
| strings | 121 % | 100 % | 112 % | 147 % |
| json | 139 % | 112 % | 119 % | 1,781 % |
| objects | 142 % | 113 % | 113 % | 169 % |
| composite | 139 % | 99 % | 99 % | 149 % |

Ruby, iteration time against musl (optcarrot: time per frame), five benchmarks
of the default set: zmalloc 90 % (lobsters), 95 % (railsbench), 95 % (optcarrot),
96 % (liquid-render), 100 % (activerecord); system time 25–60 % of musl's.
