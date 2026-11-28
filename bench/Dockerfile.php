# PHP benchmark image: Alpine, newest packaged PHP 8.x, jemalloc and mimalloc for comparison.
#   docker build -f bench/Dockerfile.php -t zmalloc-bench-php .
#   docker run --rm zmalloc-bench-php            # bench/php.sh 3
FROM alpine:3.21

RUN apk add --no-cache build-base linux-headers bash curl util-linux-misc jemalloc \
    && (apk add --no-cache mimalloc2 || apk add --no-cache mimalloc || true) \
    && for PHP in $(apk search --no-cache -q php8 | grep -E '^php8[0-9]$' | sort -Vr); do \
         apk add --no-cache $PHP $PHP-dom $PHP-xml $PHP-mbstring $PHP-ctype $PHP-tokenizer \
         && ln -sf /usr/bin/$PHP /usr/local/bin/php && break; \
       done \
    && php -v

WORKDIR /zmalloc
COPY . .
RUN make bench && curl -fsSL -o bench/php/zend_bench.php https://raw.githubusercontent.com/php/php-src/master/Zend/bench.php
ENTRYPOINT ["bench/php.sh"]
CMD ["3"]
