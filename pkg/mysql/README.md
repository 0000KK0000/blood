# mysql

> [!WARNING]
> **Blood's cryptography and TLS are early pre-alpha and unaudited. Do not use them in
> production.** APIs will change.
>
> `mysql_native_password` (SHA-1) and `caching_sha2_password` (SHA-256) authentication invoke
> `std.crypto` even without TLS, and optional TLS 1.3 upgrades use `pkg/tls` and `pkg/tls/io` (no
> TLS 1.2, no CRL/OCSP revocation checks). See [`std/crypto/README.md`](../../std/crypto/README.md)
> and the [security policy](../../.github/SECURITY.md).

Pure-Blood MySQL / MariaDB wire-protocol client (`namespace mysql`): zero FFI, zero `unsafe`.
Host I/O flows through `std.sys.{Net, Dns, Poll, Clock, Random, TlsRoots}` (plus `std.sys.Unix`
on `connect_unix` and `dial_unix`).

## Quick Start

```blood
let config = mysql.Config.from_url("mysql://alice:s3cr3t@db.internal:3306/app?sslmode=verify-full")?
let conn = mysql.connect(config)?
defer conn.close()

let res = conn.query(
    "SELECT id, name FROM accounts WHERE id = ? AND active = ?",
    [mysql.Param.uint(42), mysql.Param.bool(true)],
)?

let order_id = conn.tx { c =>
    let ins = c.exec(
        "INSERT INTO orders(account_id, cents) VALUES(?, ?)",
        [mysql.Param.uint(42), mysql.Param.int(1999)],
    )?
    c.savepoint("audit") { sc =>
        let _ = sc.exec("INSERT INTO audit(order_id) VALUES(?)", [mysql.Param.uint(ins.last_insert_id)])?
    }?
    ins.last_insert_id
}?
```

## Modules

- `protocol.blood` — wire constants, command bytes, security-first capability flags and
  `CLIENT_FORBIDDEN_MASK`, `negotiate_capabilities`, `TYPE_*` column type codes, field flags, and
  server status flags.
- `error.blood` — `ServerError` (`code: u16`, `sql_state: str`, `message: str`) with numeric-code
  predicates (`is_unique`, `is_foreign_key`, `is_not_null`, `is_check`, `is_deadlock`,
  `is_lock_timeout`, `is_invalid_password`) and `Error` (including structured `Error.Timeout`).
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
- `transport.blood` — linear `TcpTransport`, dual-stack IPv4/IPv6 `dial_tcp` with shared deadline,
  `dial_unix`, exact non-over-reading `HandshakeV10` packet reader, TLS 1.3 upgrade via
  `pkg/tls/io`, and zero-RTT idle health probing.
- `conn.blood` — linear `Conn`, `connect` / `connect_with_roots` / `connect_with_stream` /
  `connect_with_stream_roots` / `connect_unix`, `ping`, `use_database`, `reset`, `simple_query`,
  `exec` / `query` (with optional bounded LRU prepared-statement caching), explicit `PreparedStmt`
  (`prepare`, `exec_stmt`, `query_stmt`, `reset_stmt`, `close_stmt`), `check_idle`, and `close`.
- `tx.blood` — `Isolation`, `TxOptions`, and `@inline` scoped `Conn.tx`, `Conn.tx_with`, and
  `Conn.savepoint`.

## Connection, TLS, and Transaction Behavior

- **TLS 1.3 only (`#177`):** `pkg/tls` implements TLS 1.3 only (no TLS 1.2; MySQL 8.0.16+ and
  MariaDB 10.5+ support TLS 1.3). `tls.Rule.VersionDowngrade` and `tls.Alert.ProtocolVersion`
  (alert `70`) map to an `Error.Tls` naming TLS 1.3 and `#177`.
- **`SslMode` semantics (matching `pkg/pg`):**
  - `Disable` — never sends `SSLRequest`.
  - `Prefer` (default) — sends `SSLRequest` and upgrades to TLS 1.3 when the server advertises
    `CLIENT_SSL`; **never** downgrades to plaintext once `SSLRequest` is sent.
  - `Require` and `VerifyFull` — require `CLIENT_SSL` (failing `Error.Tls` without sending a
    password when absent). Both verify the server certificate chain and identity against
    `tls.TrustStore` because `pkg/tls` has no unverified or CA-only mode; `VerifyFull` additionally
    requires a DNS hostname rather than an IP literal.
  - During `HandshakeV10`, the client reads strictly `4 + payload_len` bytes per frame with zero
    speculative buffering so `tls.io.Handshake.client_manual` sees the first byte of TLS
    `ServerHello`.
- **Unix domain sockets (`connect_unix`):** kept separate from `connect` so TCP callers do not
  require `std.sys.Unix`. Sets `secure_channel = true` so `caching_sha2_password` full
  authentication (`AuthMoreData [0x04]`) succeeds without TLS. Never runs TLS over the Unix
  socket; `sslmode` must be `Disable` or `Prefer` (`Require` and `VerifyFull` fail with
  `Error.Unsupported`). `config.host` is still validated (e.g. `"localhost"`). Because
  `std.sys.Unix.connect` has no kernel connect timeout, `connect_timeout_ms` applies to the
  greeting and authentication exchange after connecting, not to `connect(2)`.
- **Prepared statements & caching:**
  - `exec` and `query` default to `stmt_id: u64 = 0, prepare: PrepareMode = .Auto`. Parameterless
    calls with `stmt_id == 0` use `COM_QUERY` in 1 RTT. When `params` is empty and `stmt_id != 0`,
    `ER_UNSUPPORTED_PS` (`1295`) falls back to `COM_QUERY` without caching; calls with non-empty
    `params` never fall back to `COM_QUERY`.
  - When `prepare` and `Config.prepare` are `Auto`, `max_cached_stmts > 0`, and `stmt_id != 0`,
    statements are kept in an O(1) bounded LRU cache keyed by `stmt_id` and verified against exact
    `sql` (hash collisions run uncached without evicting the cached entry). Evictions and
    `clear_stmt_cache` queue `COM_STMT_CLOSE` and flush them before the next outbound command. A
    cached hit failing with `ER_NEED_REPREPARE` (`1615`, SQLSTATE `HY000`) on its initial
    response packet (before resultset metadata, excluding `CALL` and executable comments) is
    re-prepared and retried once. Switching schemas or session settings via `use_database`, `USE`,
    `SET` (other than `SET TRANSACTION`), `DEALLOCATE`, `EXECUTE`, `CALL`, or MySQL/MariaDB
    executable comments clears the cache, and `ER_MAX_PREPARED_STMT_COUNT_REACHED` (`1461`) evicts one LRU entry and
    retries `COM_STMT_PREPARE` once (including in explicit `Conn.prepare`).
  - Explicit `PreparedStmt` handles carry `(conn_id, reset_epoch)`. Passing a handle from another
    connection or after `Conn.reset` (`COM_RESET_CONNECTION`) fails locally with `Error.Codec`
    without sending a stale statement ID.
- **Scoped transactions (`tx`, `tx_with`, `savepoint`):**
  - `tx_with` emits `SET TRANSACTION ...` before `START TRANSACTION` only when `isolation` is
    `Some` or `read_only` is `true`. If `START TRANSACTION` fails after `SET TRANSACTION`, `Conn`
    is marked closed so one-shot isolation characteristics cannot leak onto a pooled reuse.
  - Commits and rollbacks emit `COMMIT AND NO CHAIN NO RELEASE` and `ROLLBACK AND NO CHAIN NO
    RELEASE` so server `completion_type` cannot silently chain or disconnect the session.
    Whole-transaction rollback errors (such as deadlock `1213`, lock-table full `1206`, and lock
    wait timeout `1205`) or failed `CALL`/`EXECUTE` statements inside
    a scoped transaction latch an abort flag that rejects subsequent commands in the callback,
    prevents a no-op commit, and still issues an explicit `ROLLBACK` on unwind (in case the error
    code was synthesized via `SIGNAL`). `savepoint` requires an active transaction (`TxStatus.InTx`).
  - Errors trigger automatic `ROLLBACK` (or `ROLLBACK TO SAVEPOINT` followed by `RELEASE SAVEPOINT`
    since MySQL keeps the savepoint after rolling back to it); rollback failures mark `Conn` closed
    without masking the original error.
- **Fail-closed stream synchronization & `check_idle`:** any I/O, timeout, EOF, framing, sequence,
  `max_packet_bytes`, row-decode, `LOCAL INFILE` (`0xFB`), or unexpected multi-result error marks
  `Conn` closed so subsequent calls fail immediately with `Error.Closed`. `check_idle` performs a
  non-blocking zero-RTT poll and marks `Conn` closed whenever stray buffered/readable bytes, EOF,
  or `POLLERR`/`POLLHUP` are observed (absorbing complete TLS 1.3 post-handshake control records
  such as `NewSessionTicket`).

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
  `password` only after all non-secret fields validate. Authentication digest intermediates,
  outbound handshake/auth buffers, and TLS handshake seeds are wiped via `std.mem.volatile_zero`,
  `Bytes.zeroize`, and `Sha1`/`Sha256.wipe` in `defer` blocks (runtime traps skip `defer`).
- **UTF-8 collation invariant:** `validate_config` and `encode_handshake_response41` restrict
  connection collations to `is_utf8_collation` (`utf8mb4_general_ci` = 45, `46`, `224`, `255`,
  `33`, `83`), blocking multibyte encodings such as GBK/SJIS that could break backtick quoting in
  `quote_ident`.
- **Pre-4.1 & legacy auth refusal:** `decode_handshake_v10` rejects protocol versions other than
  `10` and servers missing `CLIENT_PROTOCOL_41`, and surfaces early `0xFF` `ERR_Packet` replies as
  `Error.Server`. Only `mysql_native_password` and `caching_sha2_password` are accepted;
  `caching_sha2_password` full-auth cleartext (`AuthMoreData [0x04]`) fails closed when
  `secure_channel` is `false`.
