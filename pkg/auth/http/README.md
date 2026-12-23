# auth.http

> [!WARNING]
> **The Blood `pkg/auth/http` package is early pre-alpha and unaudited. Do not use it in production.** APIs will change.
> Automated test vectors are not an independent audit.

Thin HTTP and TLS shell around `pkg/auth` (`namespace auth.http;`, zero FFI, zero `unsafe`).
Isolating `pkg/http` and `pkg/tls` into this nested subpackage keeps the core `pkg/auth` package
at `caps: [.Random]` without pulling `.Clock`, `.Fs`, `.Net`, `.Process`, or `.Scheduler` into
password-hashing or sans-I/O callers.

## Security Notice & Limits

- **Not audited or formally verified in CI:** `pkg/auth/http` is **not** in BINSEC/Rel, `ctgrind`,
  or Wycheproof CI checks. It relies on `pkg/auth`, `pkg/jwt`, `pkg/http`, `pkg/tls`, and
  `std.crypto`, and is covered by unit tests with standard cryptographic vectors and offline
  `http.Client.Stub` tests.
- **`--dev` builds:** never use real secrets. Direct `--dev` backends lower `black_box` to a plain
  copy and disable constant-time guarantees.
- **Erasing secrets has limits:** runtime traps skip `defer`, so wipes inside `defer` do not run
  after a trap. `oauth2.blood` wipes its local form-body buffers, `Authorization` header bytes,
  unwrapped `std.Redacted<str>` temporaries, response body buffers, and caught `ClientError`
  fields, but copies inside `http.Client` providers, caller stacks, or registers follow normal
  Blood memory lifetime.
- **Provide a single-hop `http.Client`:** `exchange_code`, `refresh_token`, `discover`, and
  `fetch_jwks` call `http.Client.open` directly (never following redirects) and reject every `3xx`
  response without reading its body. Do **not** wrap the `http.Client` passed into these calls with
  `http.Client.Redirects` (which would follow redirects and risk leaking `Authorization: Basic`,
  authorization codes, PKCE verifiers, or refresh tokens) or `http.Client.Retry` configured with
  `retry_non_idempotent`.
- **Single-flight refresh serialization:** `SharedJwksCache` releases its state mutex before
  network I/O so fresh cache hits are never blocked, and serializes concurrent refreshes behind a
  single-permit semaphore with double-checked lookup (plus a monotonic generation guard) so at most
  one refresh runs at a time and concurrent responses cannot reorder or reverse key revocation.
- **CSRF handler scope:** `verify_csrf_request` always verifies the cookie and submitted token when
  called (fail-closed). Invoke it on state-changing handlers (or guard safe methods explicitly with
  `auth.is_safe_method(http.method_name(req.method()))`).
- **Ecosystem gaps:** TLS 1.2-only IdPs, IPv6-only dial targets, automatic response decompression
  on JSON endpoints, and HTTP/SOCKS5 proxies are governed by the underlying `pkg/tls` and
  `pkg/http` packages.

## What It Provides

- **CSRF adapters (`csrf.blood`):**
  - `CsrfRequestOptions` (defaults: cookie `"__Host-csrf"`, header `"X-CSRF-Token"`, form field
    `.Some("_csrf")`, `fetch_metadata: .Some(auth.FetchMetadataPolicy {})`).
  - `csrf_cookie`: validates the cookie name as an RFC 6265 token, enforces RFC 6265bis
    case-insensitive `__Host-` (`secure: true`, `path == "/"`; `http.CookieOptions` emits no
    `Domain` attribute) and `__Secure-` (`secure: true`) prefixes plus `SameSite=None` + `Secure`,
    and delegates formatting to `http.Cookie.format`.
  - `check_request_fetch_metadata`: scans all request header lines on unsafe methods, fails closed
    on out-of-bounds/malformed header spans, non-UTF-8 `Sec-Fetch-Site`, or duplicate
    `Sec-Fetch-Site` / `Sec-Fetch-Mode` / `Sec-Fetch-Dest` headers, and delegates to
    `auth.check_fetch_metadata`.
  - `verify_csrf_request`: optionally runs `check_request_fetch_metadata`, scans **every** `Cookie`
    header line (rejecting duplicate occurrences of `cookie_name` both within a single header and
    across headers to prevent subdomain cookie shadowing), extracts the submitted token from
    `header_name` (rejecting duplicates) and optionally `form_field` strictly when `Content-Type`
    is `application/x-www-form-urlencoded` (with omitted or UTF-8/US-ASCII `charset`, rejecting
    duplicate `Content-Type`, bodies over 64 KiB, malformed percent-escapes, and duplicate form
    fields), rejects header/form disagreement with `TokenMismatch`, and verifies via
    `auth.csrf_verify`.
- **OAuth 2.0 token client (`oauth2.blood`):**
  - `ClientOptions` (`timeout: http.ClientTimeout`, `max_response_bytes`, capped at
    `auth.OAUTH_TOKEN_MAX_BYTES` = 256 KiB).
  - `exchange_code` and `refresh_token` (`needs { http.Client }`): reuse `auth.code_exchange_body`,
    `auth.refresh_token_body`, `auth.encode_basic_auth`, and `auth.parse_token_response`; issue a
    single-hop `POST` with `Content-Type: application/x-www-form-urlencoded`,
    `Accept: application/json`, and `Cache-Control: no-store`; read response bodies strictly
    bounded using wiping growth (so discarded buffers are wiped before release); wipe
    request/response buffers in `defer`; and map `http.ClientError` without echoing URLs, headers,
    secrets, or raw bodies.
- **OIDC discovery, JWKS & verification (`oidc.blood`):**
  - `discover` (`needs { http.Client }`): fetches `auth.discovery_url(issuer, ...)` via single-hop
    `GET`, rejects `3xx` and non-`200` responses without reading the body, bounds reads to
    `options.max_bytes`, and parses via `auth.parse_discovery`.
  - `fetch_jwks` (`needs { http.Client }`): strictly validates `jwks_uri` (`https://` unless
    `allow_insecure_http: true`, no userinfo/fragment/controls/backslashes), sends
    `Accept: application/jwk-set+json, application/json`, fetches via single-hop `GET`, parses via
    `auth.parse_jwks`, and computes `max_age_secs` across all `Cache-Control` and `Age` response
    headers (saturating overflow to `u64.MAX`, taking the minimum repeated valid `max-age`,
    subtracting the maximum valid `Age`, and mapping `no-store`/`no-cache` to `.Some(0)`;
    `verify_id_token_cached` additionally applies RFC 9111 §4.2.3 `Date` apparent age, monotonic
    response delay, and resident-time deduction).
  - `verify_id_token`: wraps `auth.verify_id_token_with` with `std.crypto.ed25519_verify_bytes`
    (`EdDSA`), `tls.rsa_key_ok` + `tls.rsa_pkcs1_verify` / `tls.rsa_pss_verify` (pre-hashed
    SHA-256/384/512; PSS uses `salt_len == hash_len` per RFC 7518 §3.5), and `tls.ec_point_valid` +
    minimal canonical P1363 `r || s` to ASN.1 DER conversion + `tls.ecdsa_verify` (`ES256`/`ES384`,
    pre-hashed SHA-256/384).
  - `SharedJwksCache` (`linear`, mutex-guarded around `auth.JwksCache` plus provenance/generation
    state) and `verify_id_token_cached` (`needs { http.Client, std.sys.Clock }`): validates
    `jwks_uri`, `issuer`, `client_id`, and `allowed_algorithms`, peeks and pre-checks the
    unverified JWS header (`alg` allowed, no `cty`, `typ` matching `required_typ` or
    `JWT`/`application/jwt`) before touching the cache, binds to the first validated
    `(issuer, jwks_uri)` pair (failing `InvalidConfig` on mismatch), releases the mutex before
    network I/O, serializes concurrent refreshes behind a single-permit semaphore with
    double-checked lookup (plus a monotonic generation guard), preserves `no-store` (never stored;
    evicts prior snapshot), `no-cache`/`max-age=0` (never reused without revalidation), and
    `must-revalidate` (no stale fallback after expiry), restricts stale fallback (both on error and
    during the resulting cooldown, bounded to `max_ttl_ms` past expiry) to transient failures
    (`408`/`425`/`429`/`500`/`502`/`503`/`504` and transport errors), disables stale reuse on
    permanent failures (`3xx`, non-retryable `4xx`/`5xx`, oversized, malformed JWKS), ignores
    superseded failure commits, and skips `record_failure` when a request is cancelled.

## Verification

```sh
blood check pkg/auth/ pkg/auth/http/
blood lint pkg/auth/http/
blood test pkg/auth/http/csrf_tests.blood pkg/auth/http/oauth2_tests.blood pkg/auth/http/oidc_tests.blood
BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood test pkg/auth/http/csrf_tests.blood pkg/auth/http/oauth2_tests.blood pkg/auth/http/oidc_tests.blood
```