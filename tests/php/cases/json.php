<?php
// JSON: encode/decode round trips of nested documents, objects vs assoc,
// pretty print, unicode and escaping, depth limits, errors, big documents
// (huge allocations), many small documents (allocator churn).
declare(strict_types=1);
require __DIR__ . '/_check.php';

$scale = (int)($argv[1] ?? 1);
mt_srand(7);

function doc(int $depth, int $width): array {
    $o = ['n' => mt_rand(), 'f' => mt_rand() / 3, 's' => str_repeat(chr(97 + mt_rand(0, 25)), mt_rand(0, 40)),
          'u' => "ünïcødé ✓ \u{1F600}", 'b' => (bool)mt_rand(0, 1), 'null' => null, 'esc' => "\"\\/\n\t"];
    if ($depth > 0) { for ($i = 0; $i < $width; $i++) $o["c$i"] = doc($depth - 1, $width); $o['list'] = range(0, $width * 3); }
    return $o;
}

// 1. round trip
$d = doc(5, 4);
$j = json_encode($d, JSON_THROW_ON_ERROR | JSON_PRESERVE_ZERO_FRACTION);
Check::same($d, json_decode($j, true, 512, JSON_THROW_ON_ERROR), 'assoc round trip');
$obj = json_decode($j, false);
Check::same($d['c1']['c2']['n'], $obj->c1->c2->n, 'object decode');
$pretty = json_encode($obj, JSON_PRETTY_PRINT | JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES);
Check::same($d, json_decode($pretty, true), 'pretty round trip');
Check::feed([strlen($j), md5($j), md5($pretty)]);
unset($obj, $pretty);

// 2. churn: many small documents
$acc = 0;
for ($i = 0; $i < 30000 * $scale; $i++) {
    $x = ['id' => $i, 'name' => "item$i", 'tags' => array_fill(0, $i % 9, 't' . ($i % 13)), 'm' => ['a' => $i / 2]];
    $s = json_encode($x);
    $y = json_decode($s, true);
    $acc += $y['id'] + count($y['tags']) + strlen($s);
}
Check::feed($acc);

// 3. big document: a few MB encoded, decoded, re-encoded
$big = []; for ($i = 0; $i < 60000 * $scale; $i++) $big[] = ['i' => $i, 'v' => str_repeat('v', $i % 64), 'f' => $i * 0.5];
$bj = json_encode($big);
Check::that(strlen($bj) > 3_000_000, 'big json size');
$bd = json_decode($bj, true);
Check::same($bj, json_encode($bd), 'big re-encode identical');
Check::feed(md5($bj));
unset($big, $bj, $bd);

// 4. errors and limits
Check::same(null, json_decode('{"a":', true), 'truncated json');
Check::same(JSON_ERROR_SYNTAX, json_last_error(), 'syntax error code');
$deep = str_repeat('[', 600) . str_repeat(']', 600);
Check::same(null, json_decode($deep), 'depth limit');
Check::same(JSON_ERROR_DEPTH, json_last_error(), 'depth error');
try { json_decode('{bad}', flags: JSON_THROW_ON_ERROR); Check::that(false, 'throw'); } catch (JsonException $e) { Check::same(JSON_ERROR_SYNTAX, $e->getCode(), 'exception code'); }
Check::same(false, json_encode("\xB1\x31"), 'invalid utf-8');
Check::same('"\ufffd1"', json_encode("\xB1\x31", JSON_INVALID_UTF8_SUBSTITUTE), 'utf-8 substitute');
Check::that(json_validate($j) && !json_validate('[1,'), 'json_validate');

// 5. JsonSerializable and large integers / floats
final class Money implements JsonSerializable { public function __construct(private int $cents) {} public function jsonSerialize(): mixed { return sprintf('%d.%02d', intdiv($this->cents, 100), $this->cents % 100); } }
$list = array_map(fn($i) => new Money($i * 101), range(0, 20000));
Check::feed(md5(json_encode($list)));
Check::same('12345678901234567890', json_decode('{"big":12345678901234567890}', false, 512, JSON_BIGINT_AS_STRING)->big, 'bigint as string');

Check::done('json');
