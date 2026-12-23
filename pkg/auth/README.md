# auth

> [!WARNING]
> **The Blood `pkg/auth` package is early pre-alpha and unaudited. Do not use it in production.** APIs will change.
> Automated test vectors are not an independent audit.

Pure-Blood password hashing and migration, signed double-submit CSRF tokens, and Fetch Metadata
(`Sec-Fetch-Site`) helpers (`caps: [.Random]`, zero FFI, zero `unsafe`), built directly on
`std.crypto`, `std.enc`, and `std.sys.Random`.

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

## Verification

Run type-checking, linting, normal tests, and allocator-scrubbed tests from the repository root:

```sh
blood check pkg/auth/
blood lint pkg/auth/
blood test --release pkg/auth/bcrypt_tests.blood pkg/auth/password_tests.blood pkg/auth/csrf_tests.blood
BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood test pkg/auth/bcrypt_tests.blood pkg/auth/password_tests.blood pkg/auth/csrf_tests.blood
```
