# s3

> [!WARNING]
> **`s3`, `s3.sigv4`, `std.crypto`, and `pkg/tls` are early pre-alpha and unaudited. Do not use them in production.** APIs will change.
>
> - `s3` relies on `std.crypto` (SHA-256 directly and via `s3.sigv4`, plus HMAC-SHA-256 and `Wipe` via `s3.sigv4`), which has not undergone an independent security audit. It does **not** use `std.crypto.md5`.
> - `s3` inherits TLS from the caller-provided `http.Client`. The bundled `pkg/tls` client supports **TLS 1.3 only** (no TLS 1.2; see `#177`) and performs no OCSP/CRL revocation checks.
> - `s3` and `s3.sigv4` are **not** covered by BINSEC/Rel or `ctgrind` constant-time checks.
> - **Erasing secrets has limits.** Runtime traps skip `defer`, so best-effort wipes in `defer` do not run after a trap, and copies can remain in registers, spill slots, or caller stacks and buffers.
> - **`--dev` builds:** never use real secrets. Direct `--dev` backends compile `black_box` to a plain copy and skip constant-time guarantees.

Pure Blood S3-compatible object storage client (`namespace s3`) targeting AWS S3, Cloudflare R2, GCS XML/S3 interoperability, MinIO, RustFS, and LocalStack. Built strictly on `service http.Client`, `std.sys.Clock`, [`s3.sigv4`](./sigv4/), and [`xml`](../xml/) with zero FFI and zero `unsafe`.

## Capabilities

`s3` never opens sockets directly; it forwards requests to whichever `http.Client` layer the caller provides (for example `http.Client.Host`, `http.Client.Reactor`, `http.Client.Live`, or `http.Client.Stub` in offline tests). Its manifest mirrors `http`'s six declared capabilities (`.Clock`, `.Fs`, `.Net`, `.Process`, `.Random`, `.Scheduler`).

For pure zero-I/O SigV4 signing without `http` or `xml`, depend on [`s3.sigv4`](./sigv4/) (`caps: []`) directly.

## Core Operations

- `Client.new`, `Client.with_credentials`, `Client.wipe` (plus `std.crypto.Wipe` and redacted `std.Show`).
- `Client.get` — bounded buffered download (`GetOptions.max_bytes` defaults to `DEFAULT_MAX_OBJECT_BYTES`, 8 MiB).
- `Client.get_stream` — incremental streaming download returning the `linear struct ObjectStream` (`next_chunk`, `bytes_read`, `close`, `close_quiet`).
- `Client.put` — upload owned `Vec<u8>` bytes with optional metadata, conditional headers, `PayloadSigning` (`Signed` or `Unsigned`), and `Checksum` (`None`, `Sha256`, or precomputed `Sha256Digest`). When both `PayloadSigning.Signed` and `Checksum.Sha256` are selected, SHA-256 is computed once.
- `Client.head` — fetch `ObjectMeta` without reading a response body.
- `Client.delete` — delete an object (with optional `If-Match`).
- `Client.list_objects` — `ListObjectsV2` (`list-type=2`, `encoding-type=url`) parsed incrementally via `xml.Scanner`, returning one `ListPage` at a time.
- `Client.presign` / `Client.presign_at` — query-string presigned URLs for `GET`, `PUT`, `HEAD`, and `DELETE` (`presign_at` needs no capabilities; `presign` needs only `std.sys.Clock`).

## Example

```blood
pub fn roundtrip(secret: str, payload: Vec<u8>) -> Vec<u8>
    needs { http.Client, std.sys.Clock }
    fails { s3.Error, s3.sigv4.Error }
{
    let creds = s3.sigv4.Credentials.new("AKIAIOSFODNN7EXAMPLE", secret)?
    let client = s3.Client.new(s3.Config {
        endpoint: "https://s3.us-east-1.amazonaws.com",
        r#region: "us-east-1", // use "auto" for Cloudflare R2
        credentials: move creds,
    })?
    defer client.wipe()

    let _put = client.put("acme-reports", "2026/12/q4.json", move payload, s3.PutOptions {
        content_type: .Some("application/json"),
        metadata: [("author", "billing")],
        checksum: .Sha256,
    })?

    let obj = client.get("acme-reports", "2026/12/q4.json", s3.GetOptions {
        max_bytes: 16_777_216,
    })?
    move obj.body
}
```

Note: because `region` is a reserved keyword in Blood, `Config` spells the field `r#region`.

## Wire & Safety Invariants

- **Exact stored bytes:** `get` and `get_stream` always send (and sign) `Accept-Encoding: identity` so running `s3` under a decompressing `http.Client` middleware never inflates gzip-stored S3 objects.
- **Byte ranges & response status:** request ranges use `RequestedRange` (`Inclusive`, `From`, `Suffix`), distinct from `http.ByteRange`'s resolved half-open interval. When a range is requested, `get` and `get_stream` require `206 Partial Content` with a single `Content-Range` header satisfying the requested interval (including a numeric total length for `From`, `Suffix`, and end-of-object clipped `Inclusive`) and verify the total received byte count at EOF. Full-object `200` downloads reject any `Content-Range` header. `put` requires `200`, `delete` accepts `204` or `200`, and `head`/`list_objects` require `200`; unexpected `2xx` statuses return an unclassified `Error.Service` without reading or parsing the body.
- **Signed/wire parity:** `s3` never inserts `Host`, `Content-Length`, `Transfer-Encoding`, or `User-Agent` into `ClientRequest.headers`. It computes the wire `Host` with `http.default_port` and passes it to `s3.sigv4.sign`. Non-empty `put` requests always set an explicit `Content-Type` (defaulting to `application/octet-stream`), while empty `put` requests send `http.ClientBody.Empty`.
- **Addressing:** `Addressing.Auto` selects virtual-hosted style only when the endpoint host contains `.`, is not an IP literal, is not `localhost` and does not end with `.local` or `.internal` (case-insensitive), has a root endpoint path `/`, and the bucket is a valid single-label RFC 1123 name (`3..=63`, `[a-z0-9-]`, no dots or leading/trailing hyphen). Otherwise it uses path style. `Addressing.VirtualHosted` is strict and never falls back to path style.
- **Bounded reads & cleanup:** all HTTP calls go through `http.Client.open`, checking `Content-Length` upfront (rejecting malformed or conflicting duplicates) and enforcing byte caps and declared lengths through EOF. Non-2xx error bodies are capped at `Config.max_error_bytes` (default 64 KiB), and `http.BodyHandle` is closed on every error and early return. Under the buffering `http.ClientFetch` backend (which buffers during `open` and reports `status: 0` on `BodyTooLarge`), `get_stream` defaults its `open` buffer cap to `DEFAULT_MAX_OBJECT_BYTES` (8 MiB) when `max_bytes` is `.None`, and oversized error bodies can surface as `LimitExceeded`; prefer `http.Client.Live` or `http.Client.Reactor` for true incremental streaming and status-preserving error capping.
- **XML safety:** `<Error>` and `<ListBucketResult>` are parsed with bounded `xml.Scanner` depth (including empty tags), token, and field limits. `<!DOCTYPE>` and other XML declarations are rejected, duplicate singleton fields are rejected, `ListBucketResult` requires `<IsTruncated>` (and `<NextContinuationToken>` when truncated), non-empty `<Key>`, and `<Size>`, entry count is bounded by `max_keys` (default 1,000), unknown entities such as `&xxe;` are never expanded, and `NextContinuationToken` is never URL-decoded even when `<EncodingType>url</EncodingType>` is returned.
- **Diagnostic redaction:** `ServiceError` and `Error` implement manual `std.Show` that emits only single-line printable ASCII, restricts service codes to recognized S3 codes (else `<other>`), bounds and filters `request_id` (else `<redacted>`), and omits `message`, `host_id`, ETags, and raw header/query names.
- **Cleartext & loopback endpoints:** `http.Client` owns TLS and SSRF policy. For local MinIO or LocalStack over HTTP, configure `http.ClientReactorConfig.default().with_allow_http(true).with_allow_private_ips(true)` (or equivalent) at the call site.
- **Known transport limitations:** TLS 1.2 (`#177`), IPv6 dialing (`#178`), and HTTP/SOCKS5 proxies (`#495`) are tracked in `pkg/tls` and `pkg/http`.
