#!/bin/sh
# Installs Drupal 11 with the Umami demo profile on SQLite in /var/www/site
# (core's quick-start installer, no drush), then tests/drupal/setup.php.
# COMPOSER_FLAGS: extra composer options, e.g. --prefer-source where GitHub
# archive downloads are blocked but git clones work.
# TRANSLATIONS_OFFLINE=1: do not download the Spanish interface translation.
set -eu
export COMPOSER_ALLOW_SUPERUSER=1 COMPOSER_NO_INTERACTION=1
mkdir -p /var/www && cd /var/www
composer create-project ${COMPOSER_FLAGS:-} --no-dev drupal/recommended-project:^11 site
cd site
find . -name .git -type d -prune -exec rm -rf {} +   # left by --prefer-source
cd web
if [ "${TRANSLATIONS_OFFLINE:-0}" = 1 ]; then
    # no access to ftp.drupal.org: give the installer an empty Spanish file
    v=$(sed -n "s/.*const VERSION = '\(.*\)';/\1/p" core/lib/Drupal.php)
    mkdir -p sites/default/files/translations
    printf 'msgid ""\nmsgstr ""\n"Content-Type: text/plain; charset=UTF-8\\n"\n' > sites/default/files/translations/drupal-$v.es.po
    cp sites/default/default.settings.php sites/default/settings.php
    echo "\$config['locale.settings']['translation']['use_source'] = 'local';" >> sites/default/settings.php
fi
php -d memory_limit=-1 core/scripts/drupal install demo_umami --site-name="Umami test" --password=admin
php -d memory_limit=-1 /tmp/setup.php
chown -R www-data:www-data /var/www/site
