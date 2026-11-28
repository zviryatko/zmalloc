<?php
// json_encode / json_decode of a large document, several rounds.
require __DIR__ . '/_zmb.php';

$records = (int)($argv[1] ?? 200000);
$rounds = (int)($argv[2] ?? 3);

$t0 = hrtime(true);
$data = [];
for ($i = 0; $i < $records; $i++) {
    $data[] = [
        'id' => $i,
        'name' => "user $i",
        'email' => "user$i@example.com",
        'tags' => ['x', 'y', (string)($i % 97)],
        'score' => $i * 0.5,
        'active' => ($i & 1) === 1,
        'meta' => ['created' => '2026-01-01', 'n' => $i % 1000],
    ];
}
$json = json_encode($data);
$len = strlen($json);
unset($data);
[$rssLive] = zmb_rss();
$sum = 0;
for ($r = 0; $r < $rounds; $r++) {
    $decoded = json_decode($json, true);
    $sum += count($decoded);
    $json2 = json_encode($decoded);
    $sum += strlen($json2);
    unset($decoded, $json2);
}
unset($json);
gc_collect_cycles();
[$rssAfterFree] = zmb_rss();
$t1 = hrtime(true);

zmb_report([
    'rss_live_kb' => $rssLive,
    'rss_after_free_kb' => $rssAfterFree,
    'work_ms' => intdiv($t1 - $t0, 1000000),
    'json_kb' => intdiv($len, 1024),
    'check' => $sum,
]);
