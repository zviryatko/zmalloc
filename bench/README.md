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

## In Docker (Alpine, from the repository root)

```sh
docker build -f bench/Dockerfile.php  -t zmalloc-bench-php  . && docker run --rm zmalloc-bench-php
docker build -f bench/Dockerfile.ruby -t zmalloc-bench-ruby . && docker run --rm zmalloc-bench-ruby
```

The Ruby image installs gems for `railsbench lobsters liquid-render
activerecord`; pass `--build-arg BENCH_GEMS="..."` for a different set.
Results are also written as raw rows to `bench/out/`.
