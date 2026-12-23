# mysql

> [!WARNING]
> **Blood's cryptography and TLS are early pre-alpha and unaudited. Do not use them in
> production.** APIs will change.
>
> `mysql_native_password` (SHA-1) and `caching_sha2_password` (SHA-256) authentication invoke
> `std.crypto` even without TLS. See [`std/crypto/README.md`](../../std/crypto/README.md) and the
> [security policy](../../.github/SECURITY.md).

Pure-Blood MySQL / MariaDB wire-protocol core (`namespace mysql`): `caps: []`, zero FFI, zero
`unsafe`. This package currently provides the zero-I/O framing, codec, configuration, and
authentication layer; TCP/Unix transport, optional TLS 1.3 (`SSLRequest`) upgrades via `pkg/tls/io`,
`Conn`, and scoped transactions follow in the connection PR.

## Modules

- `protocol.blood` — wire constants, command bytes, security-first capability flags and
  `CLIENT_FORBIDDEN_MASK`, `negotiate_capabilities`, `TYPE_*` column type codes, field flags, and
  server status flags.
- `error.blood` — `ServerError` (`code: u16`, `sql_state: str`, `message: str`) with numeric-code
  predicates (`is_unique`, `is_foreign_key`, `is_not_null`, `is_check`, `is_deadlock`,
  `is_lock_timeout`, `is_invalid_password`) and `Error`.
- `config.blood` — `SslMode`, `PrepareMode`, `Config` (manual `std.Show` always redacting
  `password` as `"<REDACTED>"`), `validate_config`, and `Config.from_url` for `mysql://` URIs.
- `types.blood` — `Date`, `Time`, and `DateTime` (preserving MySQL zero dates `0000-00-00` and
  negative/multi-day `TIME`, validating on `Date.from_ymd`, `Date.to_std`, and
  `DateTime.to_timestamp_utc`), `Value`, and `Param`.
- `codec.blood` — overflow-free `encode_lenenc_int` / `decode_lenenc_int` and length-encoded byte
  helpers, `encode_binary_params`, `decode_text_row`, `decode_binary_row`, and backtick
  `quote_ident`.
- `wire.blood` — packet framing (`encode_packets`, `decode_packet_header`, `decode_packets`),
  `HandshakeV10`, `SSLRequest`, `HandshakeResponse41`, `OK` / `ERR` / `EOF` / `ColumnDesc` decoders
  with `0xFE` disambiguation helpers, `COM_*` encoders, and `COM_STMT_PREPARE_OK` decoding.
- `auth.blood` — `native_password_response`, `caching_sha2_fast_response`,
  `encode_cleartext_password`, `AuthSwitchRequest` and `AuthMoreData` decoders, and the pure
  `AuthState` / `AuthStep` helper (capping plugin switches at `MAX_AUTH_SWITCHES = 2` and wiping
  intermediate digests via `defer`).

## Protocol & Security Invariants

- **Disabled dangerous capabilities:** `negotiate_capabilities` never requests and
  `encode_handshake_response41` rejects `CLIENT_LOCAL_FILES`, `CLIENT_MULTI_STATEMENTS`,
  `CLIENT_MULTI_RESULTS`, `CLIENT_PS_MULTI_RESULTS`, and `CLIENT_QUERY_ATTRIBUTES`
  (`encode_ssl_request` also masks them off). `CLIENT_COMPRESS`, zstd compression,
  `CLIENT_CONNECT_ATTRS`, and `CLIENT_SESSION_TRACK` are never requested.
- **Bounded, overflow-free decoding:** every cursor advance uses subtraction bounds checks
  (`n - pos < needed`), so malicious `lenenc_int` values up to `u64.MAX` fail before allocating.
- **Multi-packet framing:** `encode_packets` splits logical payloads at `0xFFFFFF` (16,777,215)
  bytes with a wrapping `u8` sequence ID, appends a trailing zero-length packet whenever
  `len > 0 && len % 0xFFFFFF == 0`, and emits one zero-length packet for empty payloads.
- **Secret handling:** `Config`'s `std.Show` always renders `password` as `"<REDACTED>"`.
  `Config.from_url` rejects duplicate query parameters, never interpolates arbitrary URL text,
  userinfo, password, or unrecognized schemes/keys/values into error messages, and decodes
  `password` only after all non-secret fields validate. `native_password_response` and `caching_sha2_fast_response` wipe
  intermediate SHA-1/SHA-256 stack digests via `std.mem.volatile_zero` and `Sha1`/`Sha256.wipe` in
  `defer` blocks (note that runtime traps skip `defer`).
- **UTF-8 collation invariant:** `validate_config` and `encode_handshake_response41` restrict
  connection collations to `is_utf8_collation` (`utf8mb4_general_ci` = 45, `46`, `224`, `255`,
  `33`, `83`), blocking multibyte encodings such as GBK/SJIS that could break backtick quoting in
  `quote_ident`.
- **Pre-4.1 & legacy auth refusal:** `decode_handshake_v10` rejects protocol versions other than
  `10` and servers missing `CLIENT_PROTOCOL_41`, and surfaces early `0xFF` `ERR_Packet` replies as
  `Error.Server`. Only `mysql_native_password` and `caching_sha2_password` are accepted;
  `caching_sha2_password` full-auth cleartext (`AuthMoreData [0x04]`) fails closed when
  `secure_channel` is `false`.