# threads-poc

Proof of concept for the opt-in `wasm32-threads` target
(`wasm32-unknown-unknown-threads`): the existing `std.tasks.PoolTasks` API on real
WebAssembly threads hosted by Node `worker_threads`.

`main.blood` is ordinary portable Blood using `std.tasks` / `std.sync`. `run.mjs` is the
JS host: it creates one shared `WebAssembly.Memory`, answers `blood_wasm_thread_spawn`
with Node Workers, gives each Worker instance a private stack and TLS block, and calls the
compiler-exported `blood_wasm_worker_entry` (an i64 function, so JS passes a BigInt).

```sh
# from the repository root, with a compiler that knows wasm32-threads
blood build wt.wt_par_sum --target wasm32-threads --emit cdylib \
    -o bench/wasm/threads-poc/wt.wasm
cd bench/wasm/threads-poc
WT_THREADS=4 node run.mjs
WT_THREADS=8 node run.mjs
```

Native `blood test bench/wasm/threads-poc/` runs the same helpers; plain
`--target wasm32-unknown-unknown` builds keep the local exported memory, no imports and
`Tasks.width() == 1` (`PoolTasks` inline).

## Host contract

- Imported shared memory `env.memory` (module declares initial 17 pages, max 4096 pages =
  256 MiB; the host creates `new WebAssembly.Memory({ shared: true, maximum: 4096 })`).
- Imports: `env.blood_wasm_worker_count() -> i32` (total participants, caller included),
  `env.blood_wasm_monotonic_ns() -> i64` (BigInt), `env.blood_wasm_thread_spawn(slot, stackTop, tlsPtr) -> i32`.
- Exports for the host: `__wasm_call_ctors` (call once on the main instance),
  `__stack_pointer`, `__wasm_init_tls`, `__tls_base`, `__tls_size`, `__tls_align`, and
  `blood_wasm_worker_entry(slot: i64) -> i64` (automatic alias of the hidden runtime hook
  `blood_rt_pool_entry` on this target).
- Each Worker instantiates the module with the same memory/imports, sets
  `__stack_pointer.value = stackTop`, calls `__wasm_init_tls(tlsPtr)`, then calls
  `blood_wasm_worker_entry(BigInt(slot))`.

## Proof-of-concept scope

- Verified here: `Tasks.width()`, `run_workers`, `par_map`, `Atomic.fetch_add`, `Mutex.with`,
  lazy worker spawn up to the host count, shared allocator lock, atomic wait/notify lowering
  and host monotonic clock.
- The pool's `blood_rt_pool_entry` is the only runtime payload that crosses to the host for
  workers; no user wrapper is required.
- Still rough: worker traps have no in-process unwind recovery (wasm has no `_longjmp`),
  pool `OffPoolTasks`/trap-scope metadata/watchdog paths stay disabled, timed wait guards in
  a few `std.sync` helpers remain wasm-single-threaded, and the allocator serialization lives
  around `rt_alloc_host`/`rt_free_host` in `std.rt.mem` rather than inside the freestanding
  allocator IR. Browser hosts need COOP/COEP and must run the entry off the main thread.
- Bootstrap note: the new `wasm_threads` intrinsic means the previous release compiler cannot
  build the updated `std.rt` sources directly; this tree was built in two stages (stage 1
  compiler from the target work without std runtime calls, then stage 2 from the full tree).
