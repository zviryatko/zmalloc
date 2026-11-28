<?php
// 2M small strings in an array, drop them, rebuild.
require __DIR__ . '/_zmb.php';

$n = (int)($argv[1] ?? 2000000);

function build(int $n): array
{
    $a = [];
    for ($i = 0; $i < $n; $i++) {
        $a[] = 'str_' . $i . '_' . ($i * 7) . '_' . dechex($i);
    }
    return $a;
}

$t0 = hrtime(true);
$a = build($n);
[$rssLive] = zmb_rss();
unset($a);
gc_collect_cycles();
[$rssAfterFree] = zmb_rss();
$a = build($n);
$sum = 0;
foreach ($a as $s) {
    $sum += strlen($s);
}
unset($a);
$t1 = hrtime(true);

zmb_report([
    'rss_live_kb' => $rssLive,
    'rss_after_free_kb' => $rssAfterFree,
    'work_ms' => intdiv($t1 - $t0, 1000000),
    'check' => $sum,
]);
