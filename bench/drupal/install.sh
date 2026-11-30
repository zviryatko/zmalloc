#!/bin/sh
# install.sh DB_URL : (re)install the bench site in /var/www/site.
#   PROFILE=standard   (default) 200 articles with tags from setup.php, both page caches off:
#                      every request renders everything.
#   PROFILE=demo_umami Drupal's Umami demo (recipes, articles, pages, English + Spanish,
#                      media, views, search); only page_cache off, so anonymous requests
#                      run PHP but reuse the render cache like a typical site.
#   UNINSTALL=...      modules to uninstall instead of the profile's default list.
set -e
DB_URL=$1; PROFILE=${PROFILE:-standard}
case $PROFILE in
  demo_umami) UNINSTALL=${UNINSTALL-page_cache};;
  *)          UNINSTALL=${UNINSTALL-page_cache dynamic_page_cache};;
esac
cd /var/www/site
DRUSH="php -d memory_limit=-1 vendor/drush/drush/drush.php"   # Umami content needs more than 128 MB
chmod u+w web/sites/default 2>/dev/null || true
rm -rf web/sites/default/settings.php web/sites/default/files   # a fresh site, also on reinstall
cp web/sites/default/default.settings.php web/sites/default/settings.php
$DRUSH -y site:install $PROFILE --db-url="$DB_URL" --account-pass=admin --site-name=bench >/dev/null
if [ $PROFILE = standard ]; then
  # Drupal 11.4's standard profile installs no content types: apply the recipes
  (cd web && php -d memory_limit=-1 core/scripts/drupal recipe core/recipes/article_tags >/dev/null \
          && php -d memory_limit=-1 core/scripts/drupal recipe core/recipes/page_content_type >/dev/null)
fi
[ -n "$UNINSTALL" ] && $DRUSH -y pm:uninstall $UNINSTALL >/dev/null
[ $PROFILE = standard ] && $DRUSH php:script /bench/setup.php
$DRUSH cr >/dev/null
# fail the build when the site is not there (a wrapper exiting 0 hid this once)
$DRUSH status --field=bootstrap | grep -q Successful
chown -R nobody:nobody /var/www/site
