<?php
// Objects: graphs with cycles and the cycle collector, destructors, clone,
// inheritance and interfaces, enums, readonly props, closures, generators,
// fibers, WeakMap/WeakReference, dynamic props via stdClass, serialization.
declare(strict_types=1);
require __DIR__ . '/_check.php';

$scale = (int)($argv[1] ?? 1);
mt_srand(1234);

interface Shape { public function area(): float; }
abstract class Base implements Shape, JsonSerializable {
    public static int $live = 0;
    public array $children = [];
    public ?Base $parent = null;
    public function __construct(public readonly int $id) { self::$live++; }
    public function __destruct() { self::$live--; }
    public function __wakeup(): void { self::$live++; }   // unserialize skips the constructor
    public function jsonSerialize(): mixed { return ['id' => $this->id, 'area' => round($this->area(), 3)]; }
}
final class Rect extends Base { public function __construct(int $id, public float $w, public float $h) { parent::__construct($id); } public function area(): float { return $this->w * $this->h; } }
final class Circle extends Base { public function __construct(int $id, public float $r) { parent::__construct($id); } public function area(): float { return M_PI * $this->r ** 2; } }
enum Color: string { case Red = 'r'; case Green = 'g'; case Blue = 'b';
    public function next(): self { return match ($this) { self::Red => self::Green, self::Green => self::Blue, self::Blue => self::Red }; } }

// 1. trees with parent back-links (cycles), freed by the cycle collector
for ($round = 0; $round < 3; $round++) {
    $roots = [];
    $id = 0;
    for ($t = 0; $t < 200 * $scale; $t++) {
        $root = new Rect($id++, 1.0, 2.0);
        $stack = [$root];
        for ($k = 0; $k < 60; $k++) {
            $p = $stack[mt_rand(0, count($stack) - 1)];
            $c = ($k & 1) ? new Circle($id++, $k / 10) : new Rect($id++, $k, 1.5);
            $c->parent = $p;
            $p->children[] = $c;
            $stack[] = $c;
        }
        $roots[] = $root;
    }
    $sum = 0.0;
    foreach ($roots as $r) {
        $walk = [$r];
        while ($walk) { $n = array_pop($walk); $sum += $n->area(); foreach ($n->children as $c) $walk[] = $c; }
    }
    Check::feed(sprintf('%.6f', $sum));
    Check::same($id, Base::$live, "live objects round $round");
    unset($roots, $root, $stack, $p, $c, $walk, $n, $r);
    gc_collect_cycles();
    Check::same(0, Base::$live, "all objects collected after round $round");
}

// 2. clone (shallow and deep via __clone), equality
class Bag { public array $items = []; public ?Bag $inner = null; public function __clone() { if ($this->inner) $this->inner = clone $this->inner; } }
$b = new Bag(); $b->items = range(1, 1000); $b->inner = new Bag(); $b->inner->items = ['x' => str_repeat('y', 5000)];
$copies = [];
for ($i = 0; $i < 2000 * $scale; $i++) { $c = clone $b; $c->items[] = $i; $copies[] = $c; }
Check::same(1001, count($copies[17]->items), 'clone copy-on-write');
Check::that($copies[3]->inner !== $b->inner && $copies[3]->inner == $b->inner, 'deep clone');
Check::feed(array_sum(array_map(fn($c) => end($c->items), $copies)));
unset($copies, $c);

// 3. enums, readonly, match
$colors = []; $c = Color::Red;
for ($i = 0; $i < 30000; $i++) { $colors[] = $c; $c = $c->next(); }
Check::same('rgb', implode('', array_map(fn($c) => $c->value, array_slice($colors, 0, 3))), 'enum next');
Check::feed(array_count_values(array_map(fn($c) => $c->name, $colors)));
try { $r = new Rect(1, 1, 1); $r->id = 5; Check::that(false, 'readonly write'); } catch (Error $e) { Check::that(str_contains($e->getMessage(), 'readonly'), 'readonly error'); }
unset($r, $e);

// 4. closures capturing state, generators, fibers
$counters = [];
for ($i = 0; $i < 5000; $i++) { $n = 0; $counters[] = function () use (&$n, $i) { return ++$n + $i; }; }
$s = 0; foreach ($counters as $f) { $f(); $s += $f(); }
Check::feed($s);
function gen(int $n): Generator { for ($i = 0; $i < $n; $i++) { $x = yield $i => str_repeat('g', $i % 97); if ($x) $i += $x; } return 'end'; }
$g = gen(100000 * $scale); $len = 0;
foreach ($g as $k => $v) { $len += strlen($v); }
Check::same('end', $g->getReturn(), 'generator return');
Check::feed($len);
$fibers = [];
for ($i = 0; $i < 500; $i++) {
    $fibers[] = new Fiber(function (int $start): string { $acc = []; for ($k = 0; $k < 20; $k++) { $acc[] = Fiber::suspend($start + $k); } return implode(',', $acc); });
}
$out = [];
foreach ($fibers as $i => $f) { $v = $f->start($i); while (!$f->isTerminated()) { $v = $f->resume($v * 2); } $out[] = crc32($f->getReturn()); }
Check::feed($out);
unset($fibers, $counters);

// 5. WeakMap / WeakReference
$wm = new WeakMap(); $objs = [];
for ($i = 0; $i < 10000; $i++) { $o = new stdClass(); $o->i = $i; $o->{"dyn$i"} = [$i]; $wm[$o] = str_repeat('w', 64); $objs[] = $o; }
$ref = WeakReference::create($objs[5]);
Check::same(10000, count($wm), 'weakmap size');
unset($o); array_splice($objs, 0, 5000);
Check::same(5000, count($wm), 'weakmap shrinks with its keys');
Check::same(null, $ref->get(), 'weakref cleared');
unset($objs);
Check::same(0, count($wm), 'weakmap empty');

// 6. serialize / unserialize / json of object graphs
$tree = new Rect(1, 2, 3); for ($i = 0; $i < 3000; $i++) { $c = new Circle($i + 10, $i / 7); $c->parent = $tree; $tree->children[] = $c; }
$ser = serialize($tree); $back = unserialize($ser);
Check::same(count($tree->children), count($back->children), 'unserialize children');
Check::that($back->children[7]->parent === $back, 'unserialize keeps shared references');
Check::feed(json_encode($tree->children));
unset($tree, $back, $c); gc_collect_cycles();
Check::same(0, Base::$live, 'no live shapes at end');

Check::done('objects');
