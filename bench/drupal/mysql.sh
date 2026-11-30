#!/bin/sh
# mysql.sh [bench.sh args] : reinstall the site on MariaDB, then run bench.sh.
# MariaDB runs as a second container on its own CPUs:
#   docker network create zmb
#   docker run -d --name zmb-db --network zmb --cpuset-cpus 6-7 -e MARIADB_DATABASE=drupal \
#     -e MARIADB_USER=drupal -e MARIADB_PASSWORD=drupal -e MARIADB_ROOT_PASSWORD=root \
#     mariadb:11 --innodb-buffer-pool-size=512M --max-connections=200
#   docker run --rm --cap-add SYS_PTRACE --network zmb -e DB_HOST=zmb-db zmalloc-bench-drupal sh /bench/mysql.sh 3 1000 4
# Same site as the SQLite image (install.sh, same PROFILE); DB_URL overrides the connection.
set -e
DB_URL=${DB_URL:-mysql://drupal:drupal@${DB_HOST:-zmb-db}:3306/drupal}
h=${DB_URL#*@}; h=${h%%/*}
until mariadb-admin ping -h "${h%:*}" -P "${h#*:}" --skip-ssl --silent 2>/dev/null; do sleep 1; done
sh /bench/install.sh "$DB_URL"
exec sh /bench/bench.sh "$@"
