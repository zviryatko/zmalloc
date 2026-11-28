<?php
// 1M small objects forming a graph, drop them, rebuild.
require __DIR__ . '/_zmb.php';

$n = (int)($argv[1] ?? 1000000);

final class Node
{
    public ?Node $next = null;
    public array $tags = [];
    public function __construct(public int $id, public string $name) {}
}

function build(int $n): array
{
    $nodes = [];
    $prev = null;
    for ($i = 0; $i < $n; $i++) {
        $node = new Node($i, "node-$i");
        if ($i % 3 === 0) {
            $node->tags = ['a', 'b', $i];
        }
        $node->next = ($i % 8) ? $prev : null;   // short chains: deep chains overflow the stack in the destructor
        $prev = $node;
        $nodes[] = $node;
    }
    return $nodes;
}

$t0 = hrtime(true);
$nodes = build($n);
[$rssLive] = zmb_rss();
unset($nodes, $prev, $node);
gc_collect_cycles();
[$rssAfterFree] = zmb_rss();
$nodes = build($n);
$sum = 0;
foreach ($nodes as $node) {
    $sum += $node->id;
}
unset($nodes);
$t1 = hrtime(true);

zmb_report([
    'rss_live_kb' => $rssLive,
    'rss_after_free_kb' => $rssAfterFree,
    'work_ms' => intdiv($t1 - $t0, 1000000),
    'check' => $sum,
]);
