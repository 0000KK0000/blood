# Traps, Gotchas and Current Gaps

## CLI and refusals
- `blood --json check` prints `{ ok, diagnostics }`. Outside a project, `check`, `test` and `build` exit 2 (`no_project` in JSON): run them at or below `package.blood` or `workspace.blood`.
- `--frozen needs an accepted head`: run `blood check` first.

| Refusal | Fix |
|---|---|
| `untyped_literal` | Annotate/suffix: `let x: u64 = 5`, `5u64`. |
| `unbound_name`, `dot_call` | Typo; bare `Some(x)` fails as a value: write `.Some(x)`/`.None`. |
| `syntax_error` | No `/* */`; use `//`/`///`. `region` and `recur` are still keywords: write `r#region`. Parenthesize trailing-brace closures in `if`/`while`/`for` headers. |
| `loop_arity_mismatch`, `infinite_loop_without_type` | `continue(..)` passes all state; `loop` needs `break`/`return`. |
| `moved_read_param`, `region_escape_return` | Read params need `move`/clone; views cannot outlive `provide { std.mem.Arena }`. |
| `service_wiring` | Helpers need a `fn` clause: `fn f() needs { std.os.Libc }`; `provide` goes at the root or once the helper holds the service. |

## Runtime traps
A native `blood test` prints `blood trap: <code>` and exits 1. A built program exits 101 on a trap and 1 on an uncaught failure.
- `integer_overflow`: `+ - *` and unary `-` are checked. So are shift counts (`shift_out_of_bounds`) and division (`division_by_zero`). `@overflow(wrap)` wraps arithmetic and masks shift counts; dividing by zero and signed `MIN / -1` still trap.
- Integer conversions never trap; a value that doesn't fit wraps: with `let n: i64 = -4`, `n.to_u64()` is 18446744073709551612. Limit it first: `std.num.max(n, 0).to_u64()`, or `std.num.clamp(n, 0, 255).to_u8()`. A float stops at the type's limits instead, and NaN gives 0.
- `bounds_check` (use `v.get(i)?`); `requires_violation`/`ensures_violation` contracts; `assertion_failed` (in a native test: `blood failure: assert failed`); ownership: `empty_read`, `use_after_free`, `double_free`, `change_under_view`.
- `step_budget_exceeded`/`heap_budget_exceeded`/`buffer_copy_budget_exceeded` hit `max_steps`/`max_heap_allocs`/`max_buffer_copies`; put `@budget(max_heap_allocs: 0)` on a test wrapper, not a hot leaf.
- No guaranteed tail calls; use `loop` + `continue(...)`. `Map`, `Set` and `std.OrderedMap` hash without a seed, so hostile keys can make them crawl: use `std.SecureMap<K, V>`.

## Clone and ownership traps
| Clones | Prefer |
|---|---|
| `Vec.append_cloned(mut v, more)` | `append_move(mut v, move more)` / `append_copy` |
| `Vec.slice(v, a, b)` | `v.view_of()[a..b]` / `v.slice_mut(a, b)` |
| `v.get(i)`, `find(p)`, `filter(k)` | `v.get_view(i)` / `v[i]`; `find_index(p)`; `retain(k)` |
| `Map.get`, `get_str`, `lookup*`; `std.OrderedMap.get`, `*_at` | `get_view(k)`, `get_view_str(key)`, `key_view_at(i)`, `value_view_at(i)` |
| `Map.keys/values/entries` | `keys_view()`, `values_view()`, `for_each`, `into_entries()` |

- `std.buf.get<T>` borrows/traps; `Vec.get` and `std.json.Value.get`/`at` clone: use `get_view`/`at_view`. `to_str()` is owned; drop `.clone()`.
- Keep `: view str` on slice lets (`let tail: view str = s[a..b]`) else it may allocate.
- `for x in vec` borrows, `for x in move xs` owns. FIFO drain: `v.reverse()`, `v.pop()`; after `v[last]`, `v.truncate(last)`. No `move v[i]`: use `std.Vec.replace(mut v, i, move x)` / `std.Vec.take(mut v, i)`.

## Not here yet
- No imports: only `@prelude` items are bare; use full paths for `std`, `bind`, `cli`, `abi`, `ws`.
- No implicit sharing (`Box<T>` owns one value). No arithmetic operator overloading or `as` casts: `==`/`!=` use `std.Eq`, comparisons `std.Ord`; write `x.to_u8()`/`to_i64()`/`to_u64()`.
- No `Map.iter()` or `Vec.iter()`: use `for_each`, `Vec.map`/`filter`/`fold`.
- Closures are second-class (pass literals at calls) and cannot name failures; inline `Shared.with_mutex` callbacks may `fail`/`?` via `fails E`.
- No `String` or `Substring` type: use `str` or `std.bytes.Bytes`. For binary encoding, `@derive(bind.Pack)`.

See also: `blood guide effects`, `blood guide language`, `blood guide std`
