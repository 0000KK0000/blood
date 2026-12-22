# std.crypto

> [!WARNING]
> **`std.crypto` is early pre-alpha and unaudited. Do not use it in production.** APIs will change.
> The automated checks below are not an independent audit.

## Using an audited native library

`std.crypto` is plain functions and types. There is no service to provide, so you can't swap its
implementation. To use an audited library such as AWS-LC or libsodium, bind it in your own package
with an `extern service` and an `ffi` block. [`pkg/bls`](../../pkg/bls/) (`blst`) and
[`pkg/secp256k1`](../../pkg/secp256k1/) (`libsecp256k1`) show the pattern; their Blood bindings are
unaudited too.

## Not for security

- **`md5` and `sha1`** have broken collision resistance and exist only for older formats and
  protocols that require them. Use `sha256` or `hmac_sha256` instead.
- **`Cfb8`** (AES-CFB8) has no integrity check: anyone can flip plaintext bits unnoticed. Use it only
  for a protocol that requires it, and an AEAD such as `AesGcmKey` for anything new.
- **`std.rand.Rng`** is a seeded, predictable generator. Take keys and other secrets from
  `std.sys.Random`, and follow each algorithm's own rules for nonces.

## What CI checks

| Check | What it does | Limits |
| --- | --- | --- |
| BINSEC/Rel | Looks for secret-dependent branches and memory addresses in the compiled code | Linux baseline `x86-64` (SSE2), `BLOOD_LTO=off`, hardware acceleration off, fixed public lengths |
| `ctgrind` | Runs the code under Valgrind with secrets marked | Linux `x86-64`, only the inputs it runs; `arm64` gets a static `udiv`/`sdiv` check |
| Wycheproof | Compares results with known test vectors | Skips cases with unsupported parameters |

[`pkg/tls/README.md`](../../pkg/tls/README.md#ci-verification-coverage) has the exact counts and gaps.

- **Argon2** is in none of these checks. It has unit tests, including the RFC 9106 vectors.
- **`Cfb8`** is in none of these checks either. It has unit tests against SP 800-38A and CAVP vectors
  and OpenSSL output.
- **Erasing secrets** has limits. Runtime traps skip `defer`, so a wipe in a `defer` does not run
  after a trap. Copies can also remain in registers, spill slots or a caller's stack.
- **`--dev` builds:** never use real secrets. The direct `--dev` backends compile `black_box` to a
  plain copy, and neither constant-time check covers them.
