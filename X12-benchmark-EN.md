# Round-trip latency in Xanother Classic Sync, Wayland and X11

Classic Sync restores X12’s original `sync` handler and surface traversal while retaining Low Latency mode, HDR support and graphics optimizations.

**With no CPU pinning**, Classic Sync recorded **32.91% lower P95** and **26.60% lower P99** latency with Low Latency enabled than with its default settings in the same test series.

Each measurement covers the time from sending one request to receiving its reply. **Lower is better.** P50 is the median. P95 and P99 are the times within which 95% and 99% of requests completed, respectively. All latency values are in microseconds (µs).

## After the partial rollback

### No CPU pinning

Each row combines 225,000 measurements across five runs. All servers restarted between runs.

| Server | P50. µs | P95. µs | P99. µs |
|---|---:|---:|---:|
| Original X12 | 23.56 | 61.12 | 175.86 |
| X12 Classic Sync | 23.16 | 53.52 | 150.88 |
| Classic Sync with Low Latency | 13.88 | 35.90 | 110.75 |
| Wayland · Sway | 24.17 | 61.67 | 167.13 |
| X11 · Xvfb | 23.54 | 57.21 | 160.80 |

### Client and servers pinned to one logical CPU

Each row represents 45,000 measurements from one run. X12 automatically disables busy polling when restricted to one logical CPU. The two Classic Sync rows therefore measure the same effective configuration twice.

| Server | P50. µs | P95. µs | P99. µs |
|---|---:|---:|---:|
| Original X12 | 5.33 | 5.89 | 35.33 |
| X12 Classic Sync | 5.33 | 6.01 | 46.31 |
| Classic Sync with Low Latency | 5.32 | 5.83 | 31.45 |
| Wayland · Sway | 5.55 | 6.24 | 40.65 |
| X11 · Xvfb | 5.48 | 5.99 | 46.56 |

### P99 by run without CPU pinning (µs)

| Server | 1 | 2 | 3 | 4 | 5 |
|---|---:|---:|---:|---:|---:|
| Original X12 | 251.41 | 175.45 | 122.09 | 154.00 | 190.84 |
| X12 Classic Sync | 110.74 | 178.43 | 124.96 | 130.71 | 224.34 |
| Classic Sync with Low Latency | 109.27 | 115.85 | 93.59 | 110.90 | 130.85 |
| Wayland · Sway | 185.72 | 204.02 | 144.24 | 138.46 | 143.61 |
| X11 · Xvfb | 144.21 | 208.74 | 123.32 | 116.95 | 200.31 |

## Previous benchmark before the rollback

The reference servers also restarted between test series. Virtual machine scheduling can affect the results, so comparisons across series cannot isolate the effect of the rollback.

### No CPU pinning

| Server | P50. µs | P95. µs | P99. µs |
|---|---:|---:|---:|
| Original X12 | 5.63 | 40.67 | 132.38 |
| X12 before rollback | 22.88 | 70.35 | 199.87 |
| X12 before rollback with Low Latency | 14.50 | 46.83 | 137.00 |
| Wayland · Sway | 24.34 | 73.33 | 188.11 |
| X11 · Xvfb | 23.60 | 70.81 | 195.44 |

### Client and servers pinned to one logical CPU

| Server | P50. µs | P95. µs | P99. µs |
|---|---:|---:|---:|
| Original X12 | 5.32 | 6.06 | 55.58 |
| X12 before rollback | 5.00 | 5.89 | 52.43 |
| X12 before rollback with Low Latency | 5.00 | 5.80 | 53.51 |
| Wayland · Sway | 5.53 | 6.23 | 43.15 |
| X11 · Xvfb | 5.37 | 6.25 | 58.89 |

## Method and limitations

- **Environment.** Debian 13, Intel Xeon Platinum 8573C, 1280 × 720, no physical display. Sway used Pixman. Xvfb provided the X11 display.
- **Requests.** The client used local Unix sockets and sent `x12_connection.sync` to X12, `wl_display.sync` to Wayland and `GetInputFocus` to X11. These requests involve different amounts of server work.
- **Sampling.** Each run included nine rounds with the server order rotated between rounds. Each configuration received 500 warm-up requests and 5,000 timed requests per round. The post-rollback series included 1,350,000 timed requests. Percentiles were calculated from pooled individual measurements.
- **CPU usage.** The Low Latency configuration used `X12_POLL_US=15`. Busy polling can increase CPU usage. This benchmark did not measure CPU usage.
- **Scope.** The benchmark measures protocol round-trip latency. It does not measure frame rate, Vulkan performance, HDR quality or input-to-display latency.
