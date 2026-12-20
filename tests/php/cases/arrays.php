<?php
// Arrays: packed and hash tables growing through every allocator tier,
// copy-on-write, references, sorting, the array_* library, nesting,
// string keys, deletion holes and re-packing, very large arrays.
declare(strict_types=1);
require __DIR__ . '/_check.php';

$scale = (int)($argv[1] ?? 1);
mt_srand(42);

// 1. growth: packed then hash, sizes 0..2^20 (small, large and huge blocks)
foreach ([10, 1000, 100000, 1 << 20] as $n) {
    $p = []; for ($i = 0; $i < $n; $i++) $p[] = $i * 3;
    $h = []; for ($i = 0; $i < $n; $i++) $h["k$i"] = $i;
    Check::same($n, count($p), "packed $n"); Check::same($n, count($h), "hash $n");
    Check::feed([array_sum($p), $h['k' . ($n - 1)]]);
}
unset($p, $h);

// 2. copy-on-write and references
$a = range(1, 200000); $b = $a; $b[] = 0; $c = &$a[10]; $c = -1;
Check::same(200000, count($a), 'cow source'); Check::same(-1, $a[10], 'reference write'); Check::same(11, $b[10], 'cow copy untouched');
unset($c);
$nested = []; for ($i = 0; $i < 2000 * $scale; $i++) { $nested[$i % 100]['list'][] = ['i' => $i, 's' => str_repeat('n', $i % 50)]; }
$copy = $nested; foreach ($copy as &$row) { $row['list'][] = 'x'; } unset($row);
Check::that(count($nested[0]['list']) + 1 === count($copy[0]['list']), 'nested cow');
Check::feed($nested);
unset($a, $b, $nested, $copy);

// 3. sorting and the array library
$r = []; for ($i = 0; $i < 200000 * $scale; $i++) $r[] = mt_rand();
$s = $r; sort($s); rsort($r);
Check::same($s, array_reverse($r), 'sort vs rsort');
$assoc = []; foreach (array_slice($s, 0, 50000) as $i => $v) $assoc["w" . ($v % 10007) . "_$i"] = $v;
ksort($assoc, SORT_STRING); asort($assoc); uasort($assoc, fn($x, $y) => $y <=> $x); uksort($assoc, 'strcmp');
Check::feed(array_slice($assoc, 0, 100));
$m = array_map(fn($v) => $v % 97, $s);
$f = array_filter($m, fn($v) => $v > 50);
$u = array_unique($m);
$cnt = array_count_values($m);
$col = array_column(array_map(fn($v) => ['id' => $v, 'mod' => $v % 7], array_slice($s, 0, 10000)), 'mod', 'id');
$merged = array_merge($f, $u, array_fill(0, 1000, 'z'));
$combined = array_combine(array_map('strval', range(1, 5000)), range(5001, 10000));
$chunks = array_chunk($s, 333, true);
$flip = array_flip(array_slice($m, 0, 1000));
$diff = array_diff_key($combined, array_flip(range(1, 2500)));
$inter = array_intersect($u, range(0, 40));
Check::feed([count($f), count($u), $cnt, array_sum($col), count($merged), array_sum($combined), count($chunks), count($flip), count($diff), $inter]);
array_walk_recursive($chunks, function (&$v) { $v = $v & 0xff; });
Check::feed(array_sum(array_map('array_sum', $chunks)));
unset($r, $s, $assoc, $m, $f, $u, $cnt, $col, $merged, $combined, $chunks, $flip, $diff, $inter);

// 4. holes, unset, re-pack, splice, shift/unshift, stacks/queues
$q = range(0, 100000);
for ($i = 0; $i < 100000; $i += 3) unset($q[$i]);
$q = array_values($q); array_splice($q, 1000, 5000, array_fill(0, 7000, -2));
for ($i = 0; $i < 2000; $i++) { array_unshift($q, $i); array_shift($q); array_push($q, $i); array_pop($q); }
Check::feed([count($q), array_sum($q)]);
$spl = new SplFixedArray(100000); for ($i = 0; $i < 100000; $i++) $spl[$i] = $i;
$heap = new SplMinHeap(); foreach (array_slice($q, 0, 50000) as $v) $heap->insert($v);
$top = []; for ($i = 0; $i < 10; $i++) $top[] = $heap->extract();
$dll = new SplDoublyLinkedList(); for ($i = 0; $i < 50000; $i++) $dll->push([$i]);
Check::feed([array_sum($spl->toArray()), $top, count($dll)]);
unset($q, $spl, $heap, $dll);

// 5. strings as keys and values: implode/explode/str_split round trips
$words = []; for ($i = 0; $i < 100000 * $scale; $i++) $words[] = base_convert((string)mt_rand(0, PHP_INT_MAX >> 8), 10, 36);
$text = implode(' ', $words); $back = explode(' ', $text);
Check::same($words, $back, 'implode/explode');
$freq = array_count_values(str_split(md5($text) . $text, 1)); ksort($freq);
Check::feed($freq);
$big = str_repeat('abcdefgh', 1 << 19); $parts = str_split($big, 4097);
Check::same($big, implode('', $parts), 'str_split 4 MB');
unset($words, $text, $back, $big, $parts);

Check::done('arrays');
