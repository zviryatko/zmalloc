<?php
// Shared helpers for the L2 scripts: RSS probes and the ZMALLOC: result line.

function zmb_rss(): array
{
    $s = file_get_contents('/proc/self/status');
    preg_match('/VmRSS:\s+(\d+)/', $s, $r);
    preg_match('/VmHWM:\s+(\d+)/', $s, $h);
    return [(int)$r[1], (int)$h[1]];
}

function zmb_report(array $extra = []): void
{
    [$rss, $hwm] = zmb_rss();
    $fields = [
        'php_peak_kb' => intdiv(memory_get_peak_usage(true), 1024),
        'php_usage_kb' => intdiv(memory_get_usage(true), 1024),
        'rss_end_kb' => $rss,
        'hwm_kb' => $hwm,
    ] + $extra;
    $out = 'ZMALLOC:';
    foreach ($fields as $k => $v) {
        $out .= " $k=$v";
    }
    fwrite(STDERR, $out . "\n");
}
