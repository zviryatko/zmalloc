# Drupal 11 on Alpine: php84-fpm + nginx + SQLite, 200 articles, page caches off.
# /opt/php is the same PHP 8.4 rebuilt with php-free-leftover-objects.patch and
# php-zmalloc-heap.patch (configs ending in F or H in bench.sh); it loads Alpine's
# extension modules.
#   docker build -f bench/drupal/Dockerfile -t zmalloc-bench-drupal .
#   docker run --rm --cap-add SYS_PTRACE zmalloc-bench-drupal            # bench.sh 3 1000 4
# MariaDB instead of SQLite: see mysql.sh.  Apache instead of nginx: -e SERVER=apache.
# Umami demo instead of the generated articles:
#   docker build -f bench/drupal/Dockerfile --build-arg PROFILE=demo_umami -t zmalloc-bench-umami .
FROM alpine:3.24
RUN apk add --no-cache build-base linux-headers util-linux-misc jemalloc mimalloc2 \
      php84 php84-fpm php84-opcache php84-pdo php84-pdo_sqlite php84-sqlite3 php84-gd php84-session \
      php84-phar php84-iconv php84-openssl php84-zip php84-fileinfo php84-sodium php84-xmlwriter \
      php84-xmlreader php84-posix php84-pcntl php84-simplexml php84-dom php84-xml php84-mbstring \
      php84-ctype php84-tokenizer php84-curl php84-intl php84-pdo_mysql php84-mysqlnd \
      mariadb-client composer nginx apache2 apache2-proxy apache2-utils \
    && ln -sf /usr/bin/php84 /usr/bin/php
# PHP with the patch, built like Alpine's php84 (same version, core extensions and -O2)
ARG PHP_VERSION=8.4.28
COPY bench/drupal/php-free-leftover-objects.patch bench/drupal/php-zmalloc-heap.patch /tmp/
RUN apk add --no-cache --virtual .phpbuild libxml2-dev zlib-dev pcre2-dev argon2-dev acl-dev \
    && cd /tmp && wget -q https://www.php.net/distributions/php-$PHP_VERSION.tar.xz \
    && tar xJf php-$PHP_VERSION.tar.xz && cd php-$PHP_VERSION \
    && patch -p1 < /tmp/php-free-leftover-objects.patch && patch -p1 < /tmp/php-zmalloc-heap.patch \
    && CFLAGS="-O2 -fstack-clash-protection -Wformat -Werror=format-security" \
       ./configure --prefix=/opt/php --disable-all --disable-phpdbg --enable-cli --enable-cgi \
         --enable-fpm --with-fpm-acl --with-libxml --with-zlib --with-external-pcre --enable-filter \
         --with-password-argon2 --with-pic --with-config-file-path=/etc/php84 \
         --with-config-file-scan-dir=/etc/php84/conf.d EXTENSION_DIR=/usr/lib/php84/modules >/dev/null \
    && make -j"$(nproc)" >/dev/null && make install >/dev/null \
    && cd / && rm -rf /tmp/php-* && apk del .phpbuild && /opt/php/bin/php -m >/dev/null
COPY Makefile /zmalloc/Makefile
COPY src /zmalloc/src
RUN make -C /zmalloc build/libzmalloc.so && cp /zmalloc/build/libzmalloc.so /usr/lib/
WORKDIR /var/www
# composer's own package may pull a newer php8x; run it with php84
RUN COMPOSER_ALLOW_SUPERUSER=1 php84 /usr/bin/composer.phar create-project --no-interaction --no-dev drupal/recommended-project:^11 site \
    && cd site && COMPOSER_ALLOW_SUPERUSER=1 php84 /usr/bin/composer.phar require --no-interaction drush/drush
COPY bench/drupal/install.sh bench/drupal/setup.php /bench/
# PROFILE=standard | demo_umami (see install.sh); URLS = what bench.sh requests
ARG PROFILE=standard
ENV PROFILE=$PROFILE
RUN mkdir -p /var/www/db && sh /bench/install.sh sqlite://../db/drupal.sqlite && chown -R nobody:nobody /var/www/db
RUN if [ "$PROFILE" = demo_umami ]; then \
      echo "/en /en/recipes /en/articles /en/recipes/deep-mediterranean-quiche /es/recipes/crema-catalana" > /bench/urls; \
    else echo "/ /node/7 /taxonomy/term/3" > /bench/urls; fi
COPY bench/drupal/nginx.conf /etc/nginx/nginx.conf
COPY bench/drupal/apache.conf /etc/apache2/bench.conf
COPY bench/drupal/fpm.conf /etc/php84/php-fpm.conf
COPY bench/drupal/bench.sh bench/drupal/mysql.sh bench/drupal/summarize.py /bench/
CMD ["sh", "/bench/bench.sh", "3", "1000", "4"]
