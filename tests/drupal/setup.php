<?php
// Run after the Umami install: uninstall the page caches so every request runs
// PHP (the render cache stays), run cron (search index), rebuild caches.
use Drupal\Core\DrupalKernel;
use Symfony\Component\HttpFoundation\Request;

chdir('/var/www/site/web');
$autoloader = require 'autoload.php';
$request = Request::create('/');
$kernel = DrupalKernel::createFromRequest($request, $autoloader, 'prod');
$kernel->boot();
$kernel->preHandle($request);
$kernel->getContainer()->get('request_stack')->push($request);
\Drupal::service('module_installer')->uninstall(['page_cache', 'dynamic_page_cache']);
\Drupal::service('cron')->run();
drupal_flush_all_caches();
echo "modules: ", implode(' ', array_keys(\Drupal::moduleHandler()->getModuleList())), "\n";
