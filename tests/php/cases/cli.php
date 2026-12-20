<?php
// CLI: argv/argc, STDIN, environment, exit codes and output of child PHP
// processes (proc_open, pipes, exec, shell_exec), output buffering,
// sprintf/printf, preg, string functions, files and streams, include of
// generated code, ini settings, register_shutdown_function.
declare(strict_types=1);
require __DIR__ . '/_check.php';

$scale = (int)($argv[1] ?? 1);
$php = PHP_BINARY;

if (($argv[1] ?? '') === 'child') {           // child mode: echo stdin transformed, exit with a code
    $in = stream_get_contents(STDIN);
    $lines = explode("\n", trim($in));
    echo strtoupper(implode('|', array_reverse($lines))), "\n";
    fwrite(STDERR, 'env=' . getenv('ZM_CHILD') . "\n");
    exit((int)($argv[2] ?? 0));
}

Check::that(PHP_SAPI === 'cli', 'sapi');
Check::same(count($argv), $argc, 'argc');

// 1. child processes with pipes, env and exit codes
for ($i = 0; $i < 4 * $scale; $i++) {
    $p = proc_open([$php, '-n', __FILE__, 'child', (string)($i % 3)], [0 => ['pipe', 'r'], 1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pipes, null, ['ZM_CHILD' => "c$i"] + getenv());
    Check::that(is_resource($p), 'proc_open');
    fwrite($pipes[0], implode("\n", array_map(fn($k) => "line$k", range(1, 2000)))); fclose($pipes[0]);
    $out = stream_get_contents($pipes[1]); $err = stream_get_contents($pipes[2]);
    fclose($pipes[1]); fclose($pipes[2]);
    $code = proc_close($p);
    Check::same($i % 3, $code, 'child exit code');
    Check::that(str_starts_with($out, 'LINE2000|LINE1999|'), 'child output');
    Check::same("env=c$i\n", $err, 'child env');
    Check::feed($out);
}
exec(escapeshellarg($php) . ' -n -r ' . escapeshellarg('echo implode(",", range(1, 5)), PHP_EOL, "two\n";'), $lines, $rc);
Check::same([['1,2,3,4,5', 'two'], 0], [$lines, $rc], 'exec');
Check::same("42\n", shell_exec(escapeshellarg($php) . ' -n -r ' . escapeshellarg('echo 6*7, "\n";')), 'shell_exec');

// 2. output buffering, nested, with callbacks
ob_start();                                   // collects what the callback buffer flushes
ob_start(fn($b) => strrev($b));
ob_start();
for ($i = 0; $i < 20000; $i++) printf("%05d:%s;", $i, dechex($i));
$inner = ob_get_clean();
echo $inner;
ob_end_flush();
$outer = ob_get_clean();
Check::same(strrev($inner), $outer, 'ob callback');
Check::feed(md5($inner));

// 3. strings and regex
$s = '';
for ($i = 0; $i < 50000 * $scale; $i++) $s .= sprintf("%-8s|%08.3f|%x\n", "k$i", $i / 7, $i);
preg_match_all('/^k(\d+)\s*\|(\d+\.\d+)\|([0-9a-f]+)$/m', $s, $m);
Check::same(50000 * $scale, count($m[0]), 'preg_match_all');
$r = preg_replace_callback('/\d{3}/', fn($x) => strrev($x[0]), $s);
$sp = preg_split('/[|\n]/', $s, -1, PREG_SPLIT_NO_EMPTY);
Check::feed([md5($r), count($sp), str_word_count(ucwords(str_replace('|', ' ', substr($s, 0, 100000)))), substr_count($s, '7'), levenshtein('kitten', 'sitting'), similar_text(substr($s, 0, 2000), strrev(substr($s, 0, 2000)))]);
Check::same($s, gzuncompress(gzcompress($s)), 'zlib round trip');
Check::same($s, base64_decode(base64_encode($s)), 'base64');
Check::feed([hash('crc32b', $s), iconv_strlen("ünïcødé ✓", "UTF-8"), iconv("UTF-8", "UTF-16LE", "straße"), htmlspecialchars('<a href="x">&</a>')]);
unset($s, $m, $r, $sp);

// 4. files, streams, temp files, generated include
$dir = sys_get_temp_dir() . '/zm-cli-' . getmypid(); @mkdir($dir);
$f = "$dir/data.csv"; $h = fopen($f, 'w');
for ($i = 0; $i < 20000; $i++) fputcsv($h, [$i, "name $i", $i * 1.5, "quote\"d"], ',', '"', '');
fclose($h);
$rows = 0; $sum = 0.0; $h = fopen($f, 'r');
while (($row = fgetcsv($h, null, ',', '"', '')) !== false) { $rows++; $sum += (float)$row[2]; }
fclose($h);
Check::same([20000, 299985000.0], [$rows, $sum], 'csv');
$code = "<?php\nreturn [\n"; for ($i = 0; $i < 3000; $i++) $code .= "  'k$i' => fn(\$x) => \$x + $i,\n"; $code .= "];\n";
file_put_contents("$dir/gen.php", $code);
$fns = include "$dir/gen.php";
Check::same(3001, $fns['k2999'](2), 'generated include');
$mem = fopen('php://memory', 'w+'); fwrite($mem, str_repeat('m', 1 << 20)); rewind($mem);
Check::same(1 << 20, strlen(stream_get_contents($mem)), 'php://memory');
$tmp = tmpfile(); fwrite($tmp, 'tmp'); fseek($tmp, 0); Check::same('tmp', fread($tmp, 3), 'tmpfile');
array_map('unlink', glob("$dir/*")); rmdir($dir);

// 5. ini, env, shutdown functions
ini_set('precision', '10'); Check::same('3.141592654', (string)M_PI, 'ini precision'); ini_restore('precision');
putenv('ZM_X=1'); Check::same('1', getenv('ZM_X'), 'putenv');
register_shutdown_function(function () { /* allocates during shutdown */ $x = array_fill(0, 10000, str_repeat('s', 10)); unset($x); });

Check::done('cli');
