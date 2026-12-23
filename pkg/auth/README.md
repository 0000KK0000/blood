# auth

> [!WARNING]
> **The Blood `pkg/auth` package is early pre-alpha and unaudited. Do not use it in production.** APIs will change.
> Automated test vectors are not an independent audit.

Pure-Blood password hashing and migration, signed double-submit CSRF tokens, Fetch Metadata
(`Sec-Fetch-Site`) helpers, and sans-I/O OAuth 2.0 PKCE / OIDC discovery, JWKS, cache, and
ID-token verification helpers (`caps: [.Random]`, zero FFI, zero `unsafe`), built directly on
`std.crypto`, `std.enc`, `std.json`, `std.url`, `std.sys.Random`, and `pkg/jwt`.

For HTTP client and `http.Request` integration (token exchange, discovery/JWKS fetching,
`SharedJwksCache`, and concrete `RS*`/`PS*`/`ES*`/`EdDSA` verification over `pkg/http` and
`pkg/tls`), see the follow-up `pkg/auth/http` package; keeping HTTP/TLS out of `pkg/auth` keeps
this package free of `.Net`, `.Fs`, `.Clock`, `.Process`, and `.Scheduler`.

## Security Notice & Limits

- **Not audited or formally verified in CI:** `pkg/auth` is **not** in BINSEC/Rel, `ctgrind`, or
  Wycheproof CI checks. It is covered only by unit tests against standard/reference vectors and
  cross-checks.
- **`--dev` builds:** never use real secrets. The direct `--dev` backends lower `black_box` to a
  plain copy and disable constant-time guarantees.
- **Erasing secrets has limits:** runtime traps skip `defer`, so a wipe inside a `defer` does not
  run after a trap. Copies can also remain in registers, spill slots, or a caller's stack, and
  `str` values returned by encoders follow normal Blood heap lifetime.
- **Algorithmic side channels:** **`bcrypt` is inherently cache-timing-sensitive due to
  password-dependent 4 KiB S-box lookups**, **`scrypt` uses data-dependent `ROMix` memory
  indexing**, `argon2d` uses data-dependent indexing throughout, and `argon2id` uses
  data-dependent indexing after the first two slices of the first pass. Prefer Argon2id
  (`hash_password`) for new password storage.

## What It Provides

- **Password hashing & PHC migration (`password.blood`):**
  - `hash_password` always emits Argon2id `v=19` PHC strings (`$argon2id$v=19$m=...,t=...,p=...$...`)
    with a 16-byte CSPRNG salt, 32-byte tag, and `Base64.StandardNoPad` encoding (defaulting to
    `Argon2Params.rfc9106_second()`: 64 MiB, `t=3`, `p=4`).
  - `verify_password` verifies `$argon2id$`, `$argon2i$`, `$argon2d$` (`v=19`), `$scrypt$`,
    `$pbkdf2-sha256$`, `$pbkdf2-sha512$`, optional `$pbkdf2-sha1$` (disabled by default via
    `PasswordPolicy.allow_legacy_pbkdf2_sha1`), and bcrypt `$2b$`/`$2a$`/`$2y$` under strict
    decoding and configurable DoS caps, returning `PasswordOutcome` (`Verified`,
    `VerifiedNeedsRehash`, or `Invalid`).
  - `password_needs_rehash` parses and validates a stored hash against `PasswordPolicy` without
    running a KDF.
- **OpenBSD bcrypt (`bcrypt.blood`):**
  - `bcrypt_hash` / `bcrypt_hash_with_salt` emit canonical 60-byte `$2b$` hashes and reject
    passwords longer than 72 bytes (`PasswordTooLong`) or containing interior `0x00` bytes
    (`InteriorNul`).
  - `bcrypt_verify` verifies `$2b$`, `$2a$`, and `$2y$` (rejecting `$2$` and `$2x$` with
    `UnsupportedVersion`), enforces strict canonical trailing bits in bcrypt's custom radix-64
    alphabet (`./A-Za-z0-9`), checks cost bounds before running Eksblowfish, and returns `false`
    for interior `0x00` or passwords over 72 bytes unless `allow_legacy_truncation` is enabled.
- **CSRF protection (`csrf.blood`):**
  - `CsrfKey` and `CsrfKeyRing` hold pre-keyed `HmacSha256` states with redacted `Show`, no `Eq`,
    and `std.crypto.Wipe` support for key rotation.
  - `CsrfToken` wraps `std.Redacted<str>` (`Show` prints `"<REDACTED>"`, no `Eq`, `.expose()`).
  - `csrf_generate` and `csrf_verify` produce and verify 87-byte `base64url(nonce32).base64url(tag32)`
    tokens with domain-separated HMAC-SHA-256 (`"blood-csrf-v1\0"` plus explicit presence tag for
    optional `session_id` binding) and non-short-circuiting key-ring checks. Pass `.Some(session_id)`
    on authenticated routes; unbound (`.None`) tokens are transferable across sessions sharing a key
    if cookies can be injected/shadowed (use `__Host-` cookies with `Secure`, `Path=/`, no
    `Domain`, and require strictly one occurrence of the expected CSRF cookie name across all
    `Cookie` headers, including repeated names within a single header).
  - `is_safe_method`, `parse_fetch_site`, `FetchMetadataPolicy`, and `check_fetch_metadata`
    implement `Sec-Fetch-Site` defense-in-depth checks.
- **OAuth 2.0 PKCE (`oauth2.blood`, sans-I/O):**
  - `pkce_generate` (32–96 CSPRNG bytes -> 43–128 chars) and `pkce_challenge` (`S256` only; no
    `plain`), plus `random_state` and `random_nonce` (256-bit unpadded base64url wrapped in
    `std.Redacted<str>`).
  - `OAuthConfig` (including `OAuthConfig.from_discovery`), `ClientAuth` (`Public`, `Basic`,
    `FormBody`), and `authorize_url`: requires `https://` unless `allow_insecure_http: true`,
    rejects userinfo, fragments, control/whitespace bytes, and reserved, duplicate, or colliding
    parameters (including `request`/`request_uri` and pre-populated query parameters on
    `authorization_endpoint`, `token_endpoint`, and `redirect_uri`), and encodes scopes with `%20`.
    `AuthorizeParams`, `CallbackResult`, and `OAuthError` implement redacted `std.Show`.
  - `encode_basic_auth` (RFC 6749 §2.3.1 `application/x-www-form-urlencoded` encoding of both
    `client_id` and `client_secret` prior to standard Base64), `code_exchange_body`, and
    `refresh_token_body` (omitting `client_id`/`client_secret` from the body for `ClientAuth.Basic`).
  - `parse_callback` and `verify_callback`: strict duplicate-key, fragment, control-byte, and
    percent-decoding checks, plus constant-time `state` verification on **both** `Code` and
    `Error` callbacks.
  - `parse_token_response`: 256 KiB cap, `3xx` redirect rejection, bounded RFC 6749 §5.2
    `Provider` errors on non-`200` (falling back to `HttpStatus` without raw body bytes), strict
    duplicate-key and type validation on `200`, and `std.Redacted<str>` wrapping for
    `access_token`, `refresh_token`, and `id_token`.
- **OIDC discovery, JWKS, cache & ID-token verification (`oidc.blood`, sans-I/O):**
  - `JwsAlg` and `JwsAlgSet` permit **only asymmetric** algorithms (`EdDSA`, `RS256/384/512`,
    `PS256/384/512`, `ES256/384`); `none` and symmetric `HS*` are excluded. `ES256`/`ES384`
    signatures are raw IEEE P1363 `r || s` (64 / 96 bytes), not ASN.1 DER.
  - `discovery_url` (OIDC Discovery 1.0 §4.1, stripping at most one trailing `/`) and
    `parse_discovery` (exact byte-for-byte `issuer` match, required non-empty
    `id_token_signing_alg_values_supported` containing `"RS256"` per OIDC Discovery 1.0 §3,
    strict `https://` unless `allow_insecure_http: true`, duplicate-key and size caps).
  - `parse_jwks` produces a HashDoS-safe `Vec`-backed `Jwks` (default cap 64 raw entries),
    skipping `kty: "oct"`, non-`"sig"` `use`, `key_ops` without `"verify"`, unknown `kty`,
    unsupported curves/algorithms, and mismatched `kty`/`alg`, while rejecting duplicate keys,
    private-key fields on recognized asymmetric key types (even on skipped entries), duplicate
    `key_ops` or `use`/`key_ops` conflicts, malformed Base64urlUInt (leading zeros), RSA keys
    outside `2048..=8192` bits or odd `65537 <= e < 2^33`, and wrong-length EC/Ed25519
    coordinates. Note: `parse_jwks` checks **structure only** (no EC on-curve/subgroup checks);
    `verify_sig` must perform strict cryptographic key import and verification.
  - `JwksCache` is a pure monotonic-clock (`now_ns: u64`) TTL and refresh-cooldown state machine
    with overflow-safe ceiling-millisecond cooldown reporting, `max_ttl_ms` clamping, rollback
    guards, and stale-snapshot retention on failure.
  - `verify_id_token_with` wraps `pkg/jwt.verify_with` (passing `jwt.AlgorithmSet.empty()`) with a
    caller-supplied asymmetric signature verifier callback (concrete crypto + HTTP caching live in
    the follow-up `pkg/auth/http` package). Rejects `crit`/`b64`/`zip`/`enc`/`cty`/`jwk`/`jku`/
    `x5u`/`x5c` headers (`x5t`/`x5t#S256` remain allowed), enforces strict `kid` matching (missing
    `kid` requires exactly one compatible key; duplicate compatible matches fail `AmbiguousKey`;
    unpinned RSA keys require at most one RSA algorithm in `allowed_algorithms`, and conflicting pins on identical RSA `(n, e)` are rejected per RFC 8725 §3.1), rejects explicit non-`JWT` `typ` headers (such as `at+jwt` or `logout+jwt`) when `required_typ` is `.None`,
    checks exact signature lengths, and validates `iss`, non-empty printable-ASCII `sub`
    (`<= 255` bytes), `exp`, `nbf`, `iat`, `aud` (rejecting untrusted additional audiences not
    listed in `trusted_additional_audiences` per OIDC Core §3.1.3.7) and `azp`, constant-time
    `nonce`, constant-time `at_hash` (SHA-256/384/512; `EdDSA` uses SHA-512), and overflow-safe
    `max_auth_age_secs`.

## Verification

Run type-checking, linting, normal tests, and allocator-scrubbed tests from the repository root:

```sh
blood check pkg/auth/
blood lint pkg/auth/
blood test pkg/auth/bcrypt_tests.blood pkg/auth/password_tests.blood pkg/auth/csrf_tests.blood pkg/auth/oauth2_tests.blood pkg/auth/oidc_tests.blood
BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood test pkg/auth/bcrypt_tests.blood pkg/auth/password_tests.blood pkg/auth/csrf_tests.blood pkg/auth/oauth2_tests.blood pkg/auth/oidc_tests.blood
```
