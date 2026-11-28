# Ruby benchmark image: Alpine's ruby (+YJIT), optcarrot, Shopify's yjit-bench with the
# gems of the default benchmark set preinstalled, jemalloc and mimalloc for comparison.
#   docker build -f bench/Dockerfile.ruby -t zmalloc-bench-ruby .
#   docker run --rm zmalloc-bench-ruby                               # bench/ruby.sh 3
#   docker run --rm -e BENCHES="railsbench hexapdf" zmalloc-bench-ruby 5
FROM alpine:3.21

RUN apk add --no-cache build-base linux-headers bash git curl util-linux-misc jemalloc \
        ruby ruby-dev ruby-bundler ruby-rake ruby-bigdecimal ruby-ffi ruby-full \
        sqlite-dev libffi-dev yaml-dev zlib-dev openssl-dev libxml2-dev libxslt-dev readline-dev gmp-dev tzdata \
    && (apk add --no-cache mimalloc2 || apk add --no-cache mimalloc || true) \
    && ruby -v

RUN git clone --depth 1 https://github.com/mame/optcarrot /opt/optcarrot
# Default set; add directories to BENCH_GEMS at build time for more benchmarks.
ARG BENCH_GEMS="railsbench lobsters liquid-render activerecord"
RUN git clone --depth 1 https://github.com/Shopify/yjit-bench /opt/yjit-bench \
    && cd /opt/yjit-bench \
    && for b in $BENCH_GEMS; do \
         if [ -f benchmarks/$b/Gemfile ]; then (cd benchmarks/$b && bundle install --jobs 4 2>&1 | tail -1); fi; \
       done

WORKDIR /zmalloc
COPY . .
RUN make bench
ENTRYPOINT ["bench/ruby.sh"]
CMD ["3"]
