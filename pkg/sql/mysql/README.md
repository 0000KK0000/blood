# sql.mysql

> [!WARNING]
> **Blood's cryptography and TLS are early pre-alpha and unaudited. Do not use them in
> production.** APIs will change.
>
> `mysql_native_password` (SHA-1) and `caching_sha2_password` (SHA-256) authentication invoke
> `std.crypto` even without TLS. `sql.mysql` inherits that behavior via [`pkg/mysql`](../../mysql/README.md),
> and optional TLS 1.3 via `pkg/tls/io` and [Blood's TLS 1.3 implementation](../../tls/README.md)
> (no TLS 1.2 support — see `#177`; no CRL/OCSP revocation checks; plaintext TCP
> `caching_sha2_password` full-auth RSA-OAEP-SHA1 is pending `#435`). See the
> [security policy](../../../.github/SECURITY.md).

MySQL / MariaDB adapter implementing `sql.Db` and a bounded connection pool over `pkg/mysql` and
`pkg/pool` (`namespace sql.mysql`); zero FFI, zero `unsafe`. Keeps `pkg/sql` free of network and
driver dependencies.

## Layers

Every layer provides both `sql.Db` (reporting `sql.Dialect.Mysql`) and the MySQL peer service
`Mysql` (`begin_with`, `stats`, `last_server_error`, `clear_stmt_caches`):

- `Open(config: PoolConfig)` — bounded pooled layer owning its `Pool` (using system trust roots via
  `std.sys.TlsRoots` when TLS is negotiated) and closing it on `provide` exit.
- `OpenWithRoots(config: PoolConfig, move roots: tls.TrustStore)` — bounded pooled layer with an
  explicit `tls.TrustStore` (does not require `std.sys.TlsRoots`).
- `Pooled(pool: Pool)` — borrows an externally owned `Pool` without closing it on `provide` exit.
- `PooledWithRoots(pool: Pool)` — borrows an externally owned `Pool` opened via
  `Pool.open_with_roots` without requiring `std.sys.TlsRoots` and without closing `pool` on
  `provide` exit; fails with `sql.Error.Usage` if `pool` was not opened with explicit roots.

## Usage

```blood
@derive(sql.Row)
pub struct Item {
    pub id: u64,
    pub name: str,
    pub active: bool,
}

let pool = sql.mysql.Pool.open_url("mysql://alice:secret@127.0.0.1:3306/app?sslmode=prefer")?
defer pool.close()
provide { sql.mysql.Pooled(pool) } {
    sql.exec_script("CREATE TABLE IF NOT EXISTS items(id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT, name VARCHAR(64) NOT NULL, active TINYINT(1) NOT NULL)")?
    let name = "alpha"
    let active = true
    let _ = sql"INSERT INTO items(name, active) VALUES($name, $active)".exec()?
    let found = sql"SELECT id, name, active FROM items WHERE name = $name".query_one<Item>()?
    assert found.active
}
```

## Connection Pooling (`Pool`)

- Built directly on `pkg/pool.Pool` (LIFO idle reuse, `max_size`, `min_idle`, `idle_ttl_ns`,
  `max_lifetime_ns`, and linear `LeaseTicket` accounting) paired with `std.sync.Semaphore` for
  bounded acquire waits (`acquire_timeout_ms`).
- Connections are opened lazily on first `acquire` (call `Pool.warmup` or `Pool.warmup_with_roots`
  to pre-open up to `min_idle`). All dials, probes, resets, and closes execute outside the pool
  mutex.
- `acquire_timeout_ms = 0` performs an immediate non-blocking acquire and fails with
  `sql.Error.Busy` when full; non-zero timeouts fail with `sql.Error.Timeout`.
- **Checkout liveness:** every reused idle connection runs the zero-RTT `conn.check_idle()` probe
  (MySQL has no unsolicited server-to-client messages, so any readable byte, EOF, or socket error
  discards the connection). Optional `test_on_checkout: true` additionally runs `conn.ping()`
  (`COM_PING`) and discards failures.
- **Release & optional reset:** a connection is returned to the idle stack only when
  `!conn.is_closed() && conn.tx_status() is .Idle` and it has not exceeded `max_lifetime_ns`.
  Closed or `.InTx` connections are discarded immediately. Optional `reset_on_release: true` calls
  `conn.reset()` (`COM_RESET_CONNECTION`) before returning and discards on failure (off by default
  because `COM_RESET_CONNECTION` drops server-side prepared statements).
- Direct `Pool.acquire` / `Pool.acquire_with_roots` exposes a linear `Lease { pub conn, .. }` for
  direct `mysql.Conn` access (such as reading `ExecResult.last_insert_id`). Call `Pool.discard`
  after mutating session-scoped state when `reset_on_release` is `false`.
- `Pool.close` best-effort rolls back (`ROLLBACK AND NO CHAIN NO RELEASE`) and closes any
  uncommitted active transactions, drains idle and retired connections, and traps if an external
  `Lease` is still checked out.

## Prepared Statements and Proxies

- Reuses `mysql.Conn`'s bounded per-connection LRU prepared-statement cache (default
  `DEFAULT_STMT_CACHE_CAP = 64`; passing `Lru { cap: 0 }` fails with `sql.Error.Usage`).
- Behind transaction-pooling proxies (such as ProxySQL or Vitess) without statement multiplexing,
  set `PoolConfig { mysql: config, stmt_cache: .Off }` (or pass a `mysql.Config` with
  `prepare: .None` or `max_cached_stmts: 0`, which `PoolConfig` preserves fail-closed). Call
  `Mysql.clear_stmt_caches()` to clear cached statements across pooled connections on next checkout.

## Transactions, Savepoints, Batching, and Scripts

- `TxMode.Deferred` starts `START TRANSACTION` (session default isolation and access mode);
  `Immediate` sets `ISOLATION LEVEL READ COMMITTED, READ WRITE`; `Exclusive` sets
  `ISOLATION LEVEL SERIALIZABLE, READ WRITE`; `ReadOnly` sets
  `ISOLATION LEVEL READ COMMITTED, READ ONLY`. If either `SET TRANSACTION` or `START TRANSACTION`
  fails, the connection is discarded so one-shot characteristics cannot leak.
- `commit` emits `COMMIT AND NO CHAIN NO RELEASE`; `rollback` emits
  `ROLLBACK AND NO CHAIN NO RELEASE`. Plain raw `COMMIT`/`ROLLBACK` inside `TxScope.In(tx_id)` are normalized to
  `AND NO CHAIN NO RELEASE` (so server `completion_type=CHAIN` cannot silently chain); chaining,
  nested begin, `XA`, and executable-comment-masked boundaries (`BEGIN`, `START TRANSACTION`,
  `COMMIT AND CHAIN`, `ROLLBACK AND CHAIN`, `XA`, leading `/*!...*/`/`/*M!...*/`, or
  `COMMIT /*! ... */`) are rejected with `sql.Error.Usage` before dispatch. Stored procedures
  (`CALL`) and dynamic `EXECUTE` are assumed not to silently commit and re-open a new transaction
  (MySQL `STATUS_IN_TRANS` carries no transaction ID; if a `CALL` fails with a server error, the
  transaction is latched aborted, and the lease is discarded when finished). Because MySQL `ERR_Packet` carries
  no `status_flags`, whole-transaction abort errors (`1180`, `1181`, `1205`, `1206`, `1213`,
  `3100`, `3101`) or failing boundary-changing statements (`CALL`, `EXECUTE`, `/*!...*/`,
  `/*M!...*/`, DDL, etc.) latch the active transaction as aborted so subsequent statements and
  `commit` fail `sql.Error.Transaction` until `rollback` runs.
- Failed non-transactional operations (`TxScope.Auto` / `exec_script`) and statements that may
  mutate session state (`SET`, `USE`, `CREATE [OR REPLACE] TEMPORARY`, `LOCK`, `FLUSH`,
  `HANDLER`, `:=`, `INTO @var`, `GET_LOCK`, `CALL`, executable comments, etc.) clear the
  per-connection statement cache, disable caching for the rest of that transaction/batch, and
  discard the connection on release so uncertain transaction/session state never leaks.
- `BatchKind.Returning` fails with `sql.Error.Usage` (matching `Dialect.Mysql.caps().has_returning == false`).
- `Db.run_batch` executes operations sequentially on a single connection lease (non-atomic under
  `TxScope.Auto`; under `TxScope.In(tx_id)` stops with `sql.Error.Transaction` if an earlier op
  ended the transaction).
- `Db.exec_script` splits on top-level `;` outside MySQL string literals, backtick identifiers, and
  comments (`-- `, `#`, `/* ... */`), assuming default server quoting mode (`ANSI_QUOTES` and
  `NO_BACKSLASH_ESCAPES` off), stripping at most one leading UTF-8 BOM, preserving MySQL
  `/*!...*/` and MariaDB `/*M!...*/` executable comments, and keeping `CLIENT_MULTI_STATEMENTS`
  disabled. Compound routine/trigger bodies (`CREATE TRIGGER ... BEGIN ...; END;`) and `DELIMITER`
  directives are not supported.

## Placeholders, Values, and Errors

- **Placeholders:** numbered `?1`, `?2`, ... placeholders outside MySQL literals, backticks, and
  comments are rewritten to `?` with reordered/expanded `mysql.Param` vectors (including reuse).
  Mixed bare `?` advances past the highest seen index. Plain `?` SQL and parameterless SQL pass
  through unchanged. `?0`, overflow, out-of-range indices, or `> 65_535` expanded placeholders fail
  `sql.Error.Usage`; unterminated literals/comments fail `sql.Error.Syntax { at }`.
- **Values:** non-finite floats are rejected (`Usage` outbound, `Decode` inbound). `Uint` values
  `<= i64.MAX` decode to `Val.Int`; `Uint > i64.MAX` decodes to
  `Val.Ext { dialect: .Mysql, tag: TYPE_LONGLONG | TAG_UNSIGNED, binary: true, bytes: le8 }`
  (and round-trips back to `mysql.Param.Uint`). `Decimal`, `Json`, `Date`, `Time`, and `DateTime`
  decode to canonical UTF-8 `Val.Text`.
- **Errors:** native MySQL `code: u16` is checked before SQLSTATE (`1062`/`1169` ->
  `UniqueViolation`, `1216`/`1217`/`1451`/`1452` -> `ForeignKeyViolation`,
  `1048`/`1364`/`3819`/`4025` -> `Constraint`, `1213`/`1040`/`1203`/`1226`/`3572` -> `Busy`,
  `1205`/`1317`/`1969`/`3024` -> `Timeout`, `1064`/`1065`/`1149` -> `Syntax { at: 0 }`,
  `1305` -> `Usage` except `Transaction` inside `Db.run_savepoint`). The most recent
  `mysql.ServerError` from user/dial operations is retained on the pool via
  `Mysql.last_server_error` (raw untrusted server text; only `Config.Show` / `PoolConfig.Show`
  redact `password`).