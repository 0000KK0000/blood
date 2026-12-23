# dns

Pure sans-I/O RFC 1035/2782/3596/6891 DNS wire codec, typed `Response` extractors, and
`resolv.conf` / `hosts` parsers (`namespace dns`). Requires no capabilities (`caps: []`), no FFI,
and no host I/O.

Live transport layers (`client.blood` and the optional `Stub` layer in `stub.blood`) follow in a
subsequent change once typed UDP sockets and cancellable DNS land in `std.sys`.

## API overview

- **Types (`types.blood`):** `RecordType` (`wire_code`, `from_wire_code`), `RecordData`, `Record`,
  `Question`, `Response`, `SrvRecord`, `MxRecord`, `QueryOptions`, `Error`, `CLASS_IN`,
  `MAX_NAME_WIRE_LEN`, and `MAX_LABEL_LEN`.
- **Wire codec (`wire.blood`):** `encode_query_into`, `encode_query`, `decode_response`,
  `join_txt`, `Response.addrs`, `Response.srv`, `Response.mx`, `Response.txt_bytes`,
  `Response.txt_utf8`, and `Response.matches_query`.
- **Config parsers (`resolv.blood`):** `ResolvConfig`, `parse_resolv_conf`, and `parse_hosts`
  (callers supply file contents directly; `parse_hosts` expects trusted local input because
  `std.Map` uses unseeded hashing).

## Wire-safety invariants & scope

- **Restricted label subset:** names allow printable ASCII `0x21..=0x7e` excluding literal `.`
  (including `_` and `-` for `SRV`), rather than arbitrary RFC 2181 binary or UTF-8 DNS-SD
  instance labels, avoiding ambiguous dotted-string spoofing.
- `encode_query_into` validates the entire name before mutating or reserving on `out`. It strips
  at most one trailing `.`, accepts root `.`, enforces 1..=63 bytes per label and `<= 255` total
  wire bytes, and emits an 11-byte EDNS0 `OPT` record when `udp_payload_size > 512` (clamped to
  `4096`).
- `decode_response` requires `12..=65535` bytes, `QR=1`, `OPCODE=0` (`QUERY`), bounded section
  pre-allocation, exact `RDATA` lengths (rejecting trailing bytes inside `RDATA` and empty `TXT`
  records), at most one `OPT` record in `additionals` with an uncompressed `0x00` owner byte and
  valid EDNS option TLV framing, and zero trailing bytes after the final section. Multiple
  questions (`QDCOUNT > 1`) are kept in `Response.questions` for inspection; callers matching
  queries should use `Response.matches_query`, which requires `QDCOUNT == 1`.
- Compression pointers reject reserved tag bits (`0b01`/`0b10`), truncated 1-byte pointers,
  targets `< 12` or `>= packet.len()`, targets that are not prior decoded name-component offsets
  (covering typed records, RFC 1035 / RFC 3597 section 4 well-known name-bearing RR types, and
  uncompressed `RRSIG`/`NSEC`/`SVCB`/`HTTPS` stored as `Unknown`; pointers into other unmapped
  RR types are rejected),
  forward/self/overlapping jumps, more than 64 jumps (a resource-bounding policy beyond RFC 1035),
  and decoded wire lengths above 255 bytes. Decoded `SRV` targets use the same bounded decoder.
- `Response.rcode` stores the 4-bit header `RCODE` (`flags & 0x000f`). `Record` does not store the
  wire `CLASS` field (including an `OPT` record's advertised UDP payload size); `OPT` records stay
  in `additionals` as `RecordData.Unknown { qtype: 41, .. }` with raw `ttl` (upper 8-bit extended
  `RCODE` in `ttl >> 24`) and raw `rdata`.
