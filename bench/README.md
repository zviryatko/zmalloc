# Local benchmarks

Two scripts compare zmalloc with the system allocator (musl mallocng on Alpine)
and, when installed, jemalloc and mimalloc. Both pin to one core when `CPU=n`
is set, run each configuration several times and print medians. `runstat`
(built by `make bench`) measures wall time, max RSS, system time and page
faults of the whole process.

## PHP

```sh
make bench
bench/php.sh 3                 # zend_bench strings json objects composite
PHP=php84 CPU=2 bench/php.sh 5
```

Configurations: stock PHP (ZendMM for PHP memory, libc for everything else),
stock PHP with zmalloc preloaded for the libc traffic (extensions, libxml,
OpenSSL), and `USE_ZEND_ALLOC=0` with libc, zmalloc, jemalloc, mimalloc.
Scripts live in `bench/php/`; `zend_bench.php` is downloaded from php-src.

## Ruby

```sh
make bench
OPTCARROT=/opt/optcarrot YJIT_BENCH=/opt/yjit-bench bench/ruby.sh 3
BENCHES="optcarrot railsbench hexapdf" MIN_BENCH_TIME=10 bench/ruby.sh
```

Runs optcarrot (`--benchmark`, frames per second) and any yjit-bench benchmark
directory with its gems installed, using yjit-bench's own harness and reporting
the median iteration time after warm-up. Ruby runs with `--yjit`; `YJIT=0`
turns it off.

## Drupal (php-fpm)

```sh
docker build -f bench/drupal/Dockerfile -t zmalloc-bench-drupal .
docker run --rm --cap-add SYS_PTRACE zmalloc-bench-drupal > drupal.txt   # 3 rounds, 1000 requests, 4 clients
python3 bench/drupal/summarize.py drupal.txt
```

Drupal 11 with SQLite and 200 articles behind nginx and 4 static php-fpm
workers; page caches are uninstalled so every request runs PHP. Each round
starts php-fpm once per configuration, warms it, then runs ApacheBench against
the front page, an article and a tag listing, and reads the workers' RSS and
PSS. Configurations: `zendmm`, `zendmm+zmalloc`, and `USE_ZEND_ALLOC=0` with
libc, zmalloc, jemalloc, mimalloc; a `T` suffix adds `USE_TRACKED_ALLOC=1`
(without it PHP leaks every object still alive at request end, see the README),
`zmallocT4` sets `ZMALLOC_RETAIN_KB=4096`. Pick them with `-e CONFIGS="..."`.

## In Docker (Alpine, from the repository root)

```sh
docker build -f bench/Dockerfile.php  -t zmalloc-bench-php  . && docker run --rm zmalloc-bench-php
docker build -f bench/Dockerfile.ruby -t zmalloc-bench-ruby . && docker run --rm zmalloc-bench-ruby
```

The Ruby image installs gems for `railsbench lobsters liquid-render
activerecord`; pass `--build-arg BENCH_GEMS="..."` for a different set.
Results are also written as raw rows to `bench/out/`.
