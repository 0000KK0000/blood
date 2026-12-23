# s3.sigv4

> [!WARNING]
> **`s3.sigv4` and the `std.crypto` primitives it calls are early pre-alpha and unaudited. Do not use them in production.** APIs will change.
>
> - `s3.sigv4` relies on `std.crypto` (SHA-256, HMAC-SHA-256, `Wipe`), which has not undergone an independent security audit.
> - `s3.sigv4` is **not** included in BINSEC/Rel or `ctgrind` constant-time checks.
> - **Erasing secrets has limits.** Runtime traps skip `defer`, so best-effort wipes in `defer` do not run after a trap, and copies can remain in registers, spill slots, or caller stacks and buffers.
> - **`--dev` builds:** never use real secrets. Direct `--dev` backends compile `black_box` to a plain copy and skip constant-time guarantees.

Pure, zero-I/O AWS Signature Version 4 (`AWS4-HMAC-SHA256`) request signer and query-string presigned URL builder in pure Blood (`namespace s3.sigv4`, `caps: []`, zero FFI, no `http` or `tls` dependency).

## Features

- Header-based signing (`sign`) producing the `Authorization` header, `amz_date`, `credential_scope`, `signed_headers`, `content_sha256`, `signature`, `canonical_request`, and `string_to_sign`.
- Query-string presigned URLs (`presign`) with bounded expiration (`1..=604_800` seconds), case-insensitive rejection of caller-supplied reserved `X-Amz-*` parameters, and `X-Amz-Signature` placed last.
- Static and STS session credentials (`Credentials.new`, `Credentials.session`) wrapped in `std.Redacted<str>`, omitting `Eq`, redacting `Show`, and implementing best-effort `Credentials.wipe` and `std.crypto.Wipe`.
- `Signed` and `Presigned` custom `Show` implementations omit `authorization`, `url`, `signature`, `canonical_request`, and `string_to_sign` so secrets, presigned URLs, and sensitive headers do not leak through formatting or `dbg`.
- Two path modes:
  - `PathMode.NormalizeEncode` (default, standard non-S3 AWS SigV4): collapses `//` and RFC 3986 dot segments (`.` / `..`), then URI-encodes once keeping `/`. For an already wire-encoded path such as `/documents%20and%20settings/`, this yields the AWS SigV4 double-encoded canonical URI `/documents%2520and%2520settings/` while leaving the emitted presigned URL path single-encoded.
  - `PathMode.Literal` (S3, via `SignOptions.s3` / `PresignOptions.s3`): uses the caller's already single-encoded path verbatim (empty becomes `/`, missing leading `/` is prepended) with no dot-segment collapse or double-encoding.
- Private signing-key derivation that pre-sizes `"AWS4" + secret` and wipes the seed, all four 32-byte intermediate HMAC keys (`k_date`, `k_region`, `k_service`, `k_signing`), and the raw 32-byte signature buffer in place via `defer` and `std.crypto.Wipe`.
- Strict validation and bounded input sizes (`LimitExceeded`) for credentials, scope, method, host (including structural IPv6 parsing via `std.sys.Ipv6Addr.parse_bytes` and canonical port numbers without leading zeros), path (RFC 3986 `pchar`/`/` grammar and valid `%XX` escapes for `PathMode.Literal` and `presign`), headers, and query parameters.

## Example

```blood
pub fn sign_s3_get(secret: str, now: std.time.Timestamp) -> s3.sigv4.Signed fails { s3.sigv4.Error } {
    let creds = s3.sigv4.Credentials.new("AKIAIOSFODNN7EXAMPLE", secret)?
    defer creds.wipe()

    let req = s3.sigv4.Request {
        method: "GET",
        host: "examplebucket.s3.amazonaws.com",
        path: "/test.txt",
        headers: [("Range", "bytes=0-9")],
    }
    s3.sigv4.sign(creds, req, s3.sigv4.SignOptions.s3("us-east-1", now))?
}
```

Note: because `region` is a reserved keyword in Blood `v0.0.19`, struct literals for `SignOptions` and `PresignOptions` spell the field `r#region` (or use `SignOptions.s3` / `PresignOptions.s3`).

## Wire contract & security notes

- **Payload defaults (`PayloadHash.Auto`):** `Request.payload` defaults to `PayloadHash.Auto`, which resolves to `EMPTY_SHA256_HEX` for `sign` and generic `presign`, and to `UNSIGNED-PAYLOAD` when `PresignOptions.default_unsigned_payload` is `true` (set by `PresignOptions.s3`). An explicit `PayloadHash.Sha256` is never silently overridden; when `default_unsigned_payload` is `true`, `presign` requires a matching `x-amz-content-sha256` header to accompany any explicit `PayloadHash.Sha256` digest (otherwise failing `InvalidHeader`).
- **Object keys vs request paths:** `uri_encode(key, false)` encodes a key's segments without guaranteeing a leading slash. For virtual-hosted S3, construct `let path: str = "/${s3.sigv4.uri_encode(key, false)}"` so keys `"report.pdf"` (`"/report.pdf"`) and `"/report.pdf"` (`"//report.pdf"`) remain distinct. Both `PathMode.Literal` and `presign` reject malformed `%XX` escapes and bytes outside RFC 3986 `pchar`/`/`.
- **Matching wire requests:** callers must send the exact signed method, request path (without client-side normalization of repeated slashes or dot segments), authority (`Host`, preserving case and any non-default port; avoid leading-zero ports or redundant default ports in `presign` if a client normalizes URLs), and every caller-supplied signed header with a canonically equivalent value. For `sign`, also send `Authorization`, `x-amz-date`, `x-amz-content-sha256` (when included), and `x-amz-security-token` (when using temporary credentials). Duplicate caller-supplied managed singleton headers (`Host`, `X-Amz-Date`, `X-Amz-Content-Sha256`) are rejected. For `presign`, recipients must also supply any extra headers you included in `req.headers` (URL-only presigned requests should leave `req.headers` empty).
- **Sensitive outputs:** treat `Presigned.url` as a bearer credential until expiration, even with static credentials. Treat both `canonical_request` fields as sensitive because they can contain session tokens, caller-supplied header values (such as SSE-C encryption keys), and query parameters. Custom `Show` redaction does not protect direct field reads or copies.
- **Credential wiping limits:** `Credentials.wipe` volatile-zeroes the backing heap buffer for heap-backed strings (longer than 23 bytes, including standard 40-character AWS secret keys and STS session tokens). Because `std.Redacted<str>` does not yet expose a mutable in-place `Wipe` operation, short inline strings (23 bytes or fewer) have their struct slot overwritten non-volatilely via `std.mem.replace` before `std.text.zeroize` volatile-zeroes the extracted local. Also zeroize any owned secret strings you retain after constructing `Credentials`.
