# FFI, C ABI and WebAssembly

Declare FFI in the manifest: `extern service`, `@export`/`@c_fn` and `std.os.Libc` need `ffi: Ffi { symbols: [...] }` (exact names, or a trailing `*`). `symbols` also lists Objective-C selectors and classes (`"count"`, `"NSString"`), `"_Block_copy"` for `@objc_block`, and `"@indirect"`, which no `*` covers. With no C symbols of your own, `Ffi {}` is enough for `std.os.Libc`. An external package that uses FFI, or wraps one that does (`ui.app`), needs `Dep { allow_ffi: true }` or a root `Grant { via, allow_ffi: true }`; its callbacks go in `allow_callbacks`. With that flag on a direct dependency, `main` or a test can `provide` its service (`ui.WindowHost`) without an `ffi` field.

C code to build and link goes in the `Ffi` fields `common`, `macos`, `linux` and `windows`, each a `Link { ... }` with `c_sources`, `include_dirs`, `c_flags`, `libs`, `lib_dirs`, `frameworks` or `ld_flags`.

## Imports: `extern service`

`extern service Name { fn op(p: T) -> R = "c_symbol"; }`

- `[T]`/`mut [T]` pass `(ptr, size_t)`; `@ptr` is one pointer slot (flat `T`; `NULL` for `Option<[T]>`).
- `std.ffi.CStr`: NUL-terminated `const char *`; `c"..."` is static; `from_str`/`from_bytes` need `std.mem.Arena` and fail `std.Malformed` on NUL.
- `fails { std.os.Errno }`: negative result fails with the thread errno.
- `std.ffi.{Ptr, MutPtr}`: `from_raw`, `read`, `write` and arithmetic need `std.Unsafe`, which only a local `ffi` package can provide; `raw`, `null` and `is_null` don't. `CSize.from_u64`/`to_u64`.

## Exports: `@export`, `@c_fn`

`@export("nb_open") pub fn nb_open(title: [u8], mut err: [u8]) -> i32 { ... }`: non-generic, no `fails`, `needs` only `extern service`s without `@indirect`. Wire services with `provide { L }` in a needs-free local-FFI export (nest `provide { std.Unsafe }` if needed).

- Exported `[T]`/`mut [T]` pass `(ptr, size_t)`; `(NULL, 0)` is empty, `(NULL, n>0)` traps; `mut` regions disjoint. No slice returns: use `std.ffi.Ptr<u8>` + `mut u32`, or pack `u64`.
- `@c_fn` marks C callbacks. Only one marked `signal_safe: true` can be a signal handler; never install a plain `@export` or `@c_fn` as one.

## `abi.C`, `bind.Pack`

`@repr(C)` records/unions and `@repr(C, uN|iN)` payload enums are ABI shapes; `@repr(C, union)` members share offset 0.

```blood
@repr(C) @derive(abi.C, Copy)
pub struct Quad {
    rect: simd<f32, 4>
    color: u32
}
```

- `abi.C.c_decl(Option<Quad>.None)` emits C11; `abi.c_header("PROJECT_TYPES_H", [d1, d2])` assembles declarations.
- `@derive(abi.C)` on a non-generic `fn`/`extern service` generates `C_for_<name>() -> str`, which uses the C name from `@export`.
- `@derive(bind.Pack)`: `v.pack(mut out)`, `bind.reader(bytes)?`, `bind.Pack.unpack(bytes, mut r)?`, `bind.finished(bytes, r)?`.

## Builds

```sh
blood build PKG --emit cdylib --emit-header out.h -o libfoo.so
blood build PKG --emit staticlib --target ios-arm64 -o libfoo.a
blood build app.tick --dev --emit dylib --state-type app.State -o tick.dylib
```

- `cdylib`: a C-ABI shared library with its runtime hidden. `staticlib`: a `.a` for Apple arm64 (one per slice) or Linux x86-64/arm64, glibc or musl; not Android. `dylib`: a hot-reload image that uses the runtime of a host built with `--export-rt`.
- Apple targets: `ios-arm64`, `ios-sim-arm64`, `maccatalyst-arm64`, and `tvos`, `visionos` or `watchos` with `-arm64` or `-sim-arm64`. `BLOOD_IOS_SDK`, `BLOOD_XROS_SIMULATOR_SDK` etc. set the SDK path.
- `--emit-header` roots every `@export`; declares `blood_thread_enter`/`leave`, `blood_last_trap_code`/`msg`, `blood_cdylib_last_trap`; `--rt-prefix NAME` renames them.

## WebAssembly

```sh
blood build app.main --target wasm32-unknown-unknown -o app.wasm
blood build lib --target wasm32-unknown-unknown --emit cdylib -o lib.wasm
```

Use `wasm32-unknown-unknown`: `wasm32-wasip1` links only code that makes no system calls, so even printing fails. SIMD128 is on (`BLOOD_CPU=-mno-simd128` turns it off). Allowed `ld_flags`: `-pthread`, `--allow-undefined`, `--export-memory`, attached `-L<dir>`, `-Wl,-rpath,<dir>`. For any other linker flag, point `BLOOD_WASM_LD` at a script:

```sh
#!/bin/sh
exec /path/to/wasm-ld "$@" --allow-undefined-file=imports.txt
```

Blood links again when the script changes, not when `imports.txt` or the real `wasm-ld` does, so edit the script too.

- Host imports: `extern service` + `ffi.symbols`; Wasm-only `common: Link { ld_flags: ["--allow-undefined"] }` needs its own package. `--emit cdylib` passes `--export-memory`.
- Buffers: `[T]`/`mut [T]` or `Option<std.ffi.Ptr<T>>` / `Option<std.ffi.MutPtr<T>>` + `std.ffi.CSize`. JS sees `u32` as signed Number (`x >>> 0`), `u64` as `BigInt`; rebuild views after `memory.grow`.
- Scratch: `e.blood_alloc(n, 16) >>> 0` (0 fails), `e.blood_free(p, n)`; call `__wasm_call_ctors()` once if exported.

See also: `blood guide std`, `blood map --sig 'abi.*'`.
