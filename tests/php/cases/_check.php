<?php
// Shared helpers: assertions that throw, a running digest of results, a result line.
declare(strict_types=1);

final class Check
{
    private static $ctx;
    public static int $n = 0;

    public static function that(bool $cond, string $what): void
    {
        self::$n++;
        if (!$cond) {
            throw new RuntimeException("check failed: $what");
        }
    }

    public static function same(mixed $want, mixed $got, string $what): void
    {
        $show = fn($v) => substr(var_export($v, true), 0, 200);
        self::that($want === $got, $what . ': want ' . $show($want) . ', got ' . $show($got));
    }

    /** add a value to the digest that every allocator must agree on */
    public static function feed(mixed $v): void
    {
        self::$ctx ??= hash_init('sha256');
        hash_update(self::$ctx, is_string($v) ? $v : serialize($v));
    }

    public static function done(string $name): void
    {
        self::$ctx ??= hash_init('sha256');
        $rss = preg_match('/VmHWM:\s+(\d+)/', (string)@file_get_contents('/proc/self/status'), $m) ? $m[1] : '?';
        echo $name, ' ok checks=', self::$n, ' digest=', substr(hash_final(self::$ctx), 0, 16), "\n";
        fwrite(STDERR, "ZMALLOC: php_peak_kb=" . intdiv(memory_get_peak_usage(true), 1024) . " hwm_kb=$rss\n");
    }
}

set_error_handler(function (int $no, string $msg, string $file, int $line): bool {
    throw new ErrorException($msg, 0, $no, $file, $line);
});
