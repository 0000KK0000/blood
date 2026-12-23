# log.otlp

Async-batched OTLP/HTTP Protobuf exporter layer for `std.Log`. It encodes log events and
complete spans (not streaming start/end marks) into OTLP v1 requests and never opens sockets
itself: callers provide `http.Client`, `std.sys.Clock`, and `std.tasks.Tasks`.

## Capabilities

`package.blood` declares `caps: [.Clock, .Env, .Fs, .Net, .Process, .Random, .Scheduler, .Stdio]`.
The package itself only uses `.Clock`, `.Env` and `.Scheduler` (for `std.tasks.Tasks`); the others are
for `http` and `log`, which it depends on.

## Config

`Config` holds endpoint, service name, gzip, minimum level, queue/batch/flush/shutdown sizes,
retry count, and `headers: Vec<Header>` whose values are `std.Redacted<str>` (safe `Show`,
never leaked in errors). `Config.from_env` reads `OTEL_EXPORTER_OTLP_ENDPOINT`, `OTEL_SERVICE_NAME`,
`OTEL_EXPORTER_OTLP_COMPRESSION`, and `OTEL_EXPORTER_OTLP_HEADERS` overrides (header values
are percent-decoded, `%XX`, keeping `+` literal); `Config.validate` rejects bad endpoints,
queue/batch sizes, and invalid header names/values.

`client_fetch_config(endpoint)` returns an `http.ClientFetchConfig` that opts into cleartext
HTTP and private IPs only for the IPv4 loopback literal `127.0.0.1` (with a valid non-zero port
when specified, without userinfo, query, or fragment), e.g. a local Motel collector at
`http://127.0.0.1:27686`. Every other endpoint keeps the fail-closed default policy; `[::1]`
stays on that default until `http` supports IPv6 dialing. The returned `ClientFetchConfig`
widens `allow_http` / `allow_private_ips` **scope-wide** for that `ClientFetch` layer, not as
a per-host allowlist, so keep it dedicated to OTLP or shadow it with `http.Client.Live` inside
`body` for outbound application calls.

`Content-Type` and `Content-Encoding` are managed by the exporter; custom `headers` entries
with those names are ignored. Steady-state HTTP requests use a 5,000 ms timeout, separate
from `shutdown_ms`, which bounds the single shared shutdown drain deadline across the worker
and owner (remaining records are marked failed on expiry). An already-in-flight steady-state
request may take up to 5,000 ms past `shutdown_ms` (and an active backoff sleep slice up to
50 ms), while response-body reads and subsequent retries/batches obey the shared deadline.
OTLP/HTTP retries apply to `429`, `502`, `503`, `504`, and retryable transport/timeout
errors; HTTP 200 `partial_success` rejections increment `failed()` without retrying, server
`error_message` text is not copied into `Queue.last_error()` (so redacted headers cannot be
echoed back), and responses over 64 KiB are recorded as truncated without retrying. Locally
minted trace and span IDs are process-seeded with the high bit set (disjoint from monotonic
`log.Ring` IDs and reducing restart collisions); downstream `SpanOpen` IDs are adopted
unchanged.

## Queue and exporter

`Queue.new(capacity)` creates a bounded, refcounted `Channel<Item>` plus mutex-protected
counters; `Queue.close` consumes the handle and drains its channel. `Queue.dropped()`,
`Queue.failed()`, and `Queue.last_error()` report enqueue drops, failed exports, and the
last concise failure message (never header values). `Queue.shutdown()` closes without
consuming so counters remain readable.

`Exporter(queue, min_level)` is a self-wrapping `std.Log` layer that queues events and spans
while forwarding every operation downstream. `drain_once` pops and exports one batch;
`run_worker` loops on the queue with flush/shutdown deadlines; `with_worker` forks a
worker, then shuts down, joins, and drains remaining items on the owner thread. Because
`provide` is lexical, install `Exporter` inside `body`:

```blood
provide { std.sys.Host, std.Log.Null, http.DnsLookup, http.ClientFetch(log.otlp.client_fetch_config(config.endpoint)), std.tasks.PoolTasks } {
    log.otlp.with_worker<u64>(queue, config, || -> u64 {
        provide { log.otlp.Exporter(queue, config.min_level) } {
            std.Log.info("hello")
            0u64
        }
    })
}
```

`http.Client.Live` uses the default HTTPS-only policy for remote collectors; providing
`http.ClientFetch(log.otlp.client_fetch_config(config.endpoint))` allows cleartext loopback
(and nothing else).

## Safety guards

- Re-entrancy: Blood's `provide` is lexically scoped, and inside a single `provide { ... }`
  distinct-service layers are topologically sorted (so a logging `http.Client` and `Exporter`
  in the *same* `provide { ... }` would wire the client to `Exporter` and recurse). Always put
  `std.Log.Null` and `http.Client` in an **enclosing outer** `provide { ... }` block, and
  `Exporter` in a **nested inner** `provide { Exporter(q, .Info) } { ... }` inside the
  `with_worker` body, NOT as siblings inside the same `provide { ... }`. In addition, each
  export batch runs under `provide { std.Log.Null }` inside `drain_once` / `run_worker`.
- `run_worker` takes `owner_tid` and returns immediately when an inline child `fork` runs on
  the owner thread, letting the owner drain after shutdown instead of blocking.
- Active spans are tracked per thread; spans that cross `fork` under `PoolTasks` need an
  explicit `std.Log.span_at` parent because thread-local tracking does not follow the child.
