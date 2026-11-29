# Drupal 11 on Alpine: php84-fpm + nginx + SQLite, 200 articles, page caches off.
#   docker build -f bench/drupal/Dockerfile -t zmalloc-bench-drupal .
#   docker run --rm --cap-add SYS_PTRACE zmalloc-bench-drupal            # bench.sh 3 1000 4
FROM alpine:3.24
RUN apk add --no-cache build-base linux-headers util-linux-misc jemalloc mimalloc2 \
      php84 php84-fpm php84-opcache php84-pdo php84-pdo_sqlite php84-sqlite3 php84-gd php84-session \
      php84-phar php84-iconv php84-openssl php84-zip php84-fileinfo php84-sodium php84-xmlwriter \
      php84-xmlreader php84-posix php84-pcntl php84-simplexml php84-dom php84-xml php84-mbstring \
      php84-ctype php84-tokenizer php84-curl php84-intl composer nginx apache2-utils \
    && ln -sf /usr/bin/php84 /usr/bin/php
COPY Makefile /zmalloc/Makefile
COPY src /zmalloc/src
RUN make -C /zmalloc build/libzmalloc.so && cp /zmalloc/build/libzmalloc.so /usr/lib/
WORKDIR /var/www
# composer's own package may pull a newer php8x; run it with php84
RUN COMPOSER_ALLOW_SUPERUSER=1 php84 /usr/bin/composer.phar create-project --no-interaction --no-dev drupal/recommended-project:^11 site \
    && cd site && COMPOSER_ALLOW_SUPERUSER=1 php84 /usr/bin/composer.phar require --no-interaction drush/drush
COPY bench/drupal/setup.php /tmp/setup.php
# Drupal 11.4's standard profile installs no content types: apply the recipes
RUN cd site && vendor/bin/drush -y site:install standard --db-url=sqlite://../db/drupal.sqlite \
      --account-pass=admin --site-name=bench >/dev/null \
    && (cd web && php core/scripts/drupal recipe core/recipes/article_tags && php core/scripts/drupal recipe core/recipes/page_content_type) \
    && vendor/bin/drush -y pm:uninstall page_cache dynamic_page_cache \
    && vendor/bin/drush php:script /tmp/setup.php \
    && vendor/bin/drush cr && chown -R nobody:nobody /var/www/site
COPY bench/drupal/nginx.conf /etc/nginx/nginx.conf
COPY bench/drupal/fpm.conf /etc/php84/php-fpm.conf
COPY bench/drupal/bench.sh bench/drupal/summarize.py /bench/
CMD ["sh", "/bench/bench.sh", "3", "1000", "4"]
