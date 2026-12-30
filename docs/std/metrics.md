---
title: std.metrics
description: Write a Prometheus text snapshot of counters, gauges and classic histograms.
---

# std.metrics

Build one `Metrics` value per scrape. Call `text()` to get a UTF-8 response body in the [Prometheus text format](https://prometheus.io/docs/instrumenting/exposition_formats/) version 0.0.4. Use `std.metrics.CONTENT_TYPE` as the HTTP Content-Type. The writer opens no sockets and reads no clocks.

```calx
import std.metrics.{Metrics}

fn main() ! String {
    var metrics = Metrics.new()
    try metrics.counter("clips_saved_total", 3, help: "Clips saved")
    try metrics.gauge("buffer_seconds", 2.5, [("source", "replay")])
    try metrics.histogram("save_seconds", [(0.25, 1), (0.5, 2)], 3, 1.25)
    print(metrics.text())
    // out: # HELP clips_saved_total Clips saved
    // out: # TYPE clips_saved_total counter
    // out: clips_saved_total 3
    // out: # TYPE buffer_seconds gauge
    // out: buffer_seconds{source="replay"} 2.5
    // out: # TYPE save_seconds histogram
    // out: save_seconds_bucket{le="0.25"} 1
    // out: save_seconds_bucket{le="0.5"} 2
    // out: save_seconds_bucket{le="+Inf"} 3
    // out: save_seconds_sum 1.25
    // out: save_seconds_count 3
}
```

## Adding samples

Each method takes the current value. Keep the running totals in your application. Every call also accepts `labels: List<(String, String)> = []` and `help: String = ""` after the arguments below. Give the help text on the first call for a name. Later calls can omit it or repeat it.

| Method | Value |
| --- | --- |
| `counter(name, total)` | An unsigned `u64` total, printed in decimal. The writer leaves the name as supplied, including any `_total` suffix. |
| `gauge(name, value)` | An `f64` reading. Special values use `NaN`, `+Inf` and `-Inf`. |
| `histogram(name, buckets, count, sum)` | A list of `(f64, u64)` pairs, the `u64` number of observations and their `f64` sum. Each pair holds an inclusive upper bound and a cumulative count. |

Bucket bounds must be finite and strictly increasing. Counts can stay equal or rise up to the total. The writer adds the `+Inf` bucket with the total, even when the list is empty. A histogram owns `name_bucket`, `name_count` and `name_sum`, and supplies the `le` label itself.

The writer accepts the [traditional names](https://prometheus.io/docs/concepts/data_model/) made of ASCII letters, digits and underscores. Digits cannot come first. A metric name may also contain a colon, which Prometheus reserves for recording rules. Label names starting with `__` are reserved. Label values and help text can contain Unicode, quotes, line feeds and backslashes. The writer escapes them for their context. Label order has no effect on identity. The writer sorts labels by name and omits empty values.

Each method fails with a `String` and leaves the snapshot unchanged if a name, label or bucket is invalid, a label repeats, a name conflicts with an existing family, or the same series appears twice. `text()` groups interleaved calls under the first appearance of each family. The result is empty for an empty snapshot, otherwise each line ends with a line feed.

This is an in-memory writer for integer counters, gauges and classic histograms. Bound the number of series in your application. Timestamps, summaries, exemplars, native histograms and quoted UTF-8 metric names are outside this API.

Source is in [std/metrics.calx](../../std/metrics.calx).
