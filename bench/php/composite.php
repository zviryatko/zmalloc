<?php
// Smaller mix of the other scripts, used with shim.so to record a realistic
// allocation trace and size histogram (run with USE_ZEND_ALLOC=0 so PHP's own
// allocations reach libc malloc).
require __DIR__ . '/_zmb.php';

$t0 = hrtime(true);

// strings
$a = [];
for ($i = 0; $i < 300000; $i++) {
    $a[] = 'str_' . $i . '_' . ($i * 7);
}
unset($a);

// objects
final class N { public ?N $next = null; public function __construct(public int $id, public string $name) {} }
$nodes = [];
$prev = null;
for ($i = 0; $i < 200000; $i++) {
    $n = new N($i, "node-$i");
    $n->next = ($i % 8) ? $prev : null;
    $prev = $n;
    $nodes[] = $n;
}
unset($nodes, $prev, $n);

// json
$data = [];
for ($i = 0; $i < 50000; $i++) {
    $data[] = ['id' => $i, 'name' => "user $i", 'tags' => ['x', (string)$i], 'meta' => ['n' => $i % 1000]];
}
$json = json_encode($data);
unset($data);
$sum = 0;
for ($r = 0; $r < 2; $r++) {
    $d = json_decode($json, true);
    $sum += count($d);
    unset($d);
}
unset($json);

// dom
$doc = new DOMDocument();
$root = $doc->createElement('catalog');
$doc->appendChild($root);
for ($i = 0; $i < 40000; $i++) {
    $item = $doc->createElement('item');
    $item->setAttribute('id', (string)$i);
    $item->appendChild($doc->createElement('name', "Item $i"));
    $root->appendChild($item);
}
$xml = $doc->saveXML();
unset($doc, $root, $item);
$d = new DOMDocument();
$d->loadXML($xml);
$sum += $d->getElementsByTagName('name')->length;
unset($d, $xml);

// hash churn: arrays growing and shrinking
$h = [];
for ($i = 0; $i < 400000; $i++) {
    $h["k$i"] = $i;
    if ($i % 3 === 0) {
        unset($h['k' . intdiv($i, 2)]);
    }
}
$sum += count($h);
unset($h);

gc_collect_cycles();
$t1 = hrtime(true);
zmb_report(['work_ms' => intdiv($t1 - $t0, 1000000), 'check' => $sum]);
