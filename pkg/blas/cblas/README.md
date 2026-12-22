# `pkg/blas/cblas`

Thin native FFI bindings to LP64 CBLAS (`namespace blas.cblas`), providing `blas.cblas.Live` as a
native implementation of [`blas.Blas`](../) (`pkg/blas`).

## Native dependency setup

`pkg/blas/cblas/package.blood` bundles zero C sources and requires no C headers at compile time:

- **macOS:** links the system `Accelerate` framework (`frameworks: ["Accelerate"]`).
- **Linux:** links `-lopenblas` (`libs: ["openblas"]`, e.g. `libopenblas-dev` on Debian/Ubuntu,
  or point `LIBRARY_PATH` at a local LP64 `libopenblas.{a,so}`).
- **Windows and other targets:** not auto-linked by `package.blood`; link an LP64 CBLAS library
  externally (for example OpenBLAS via `LIB` / `PATH`). Pure WebAssembly without a linked CBLAS
  archive is not supported; use `blas.Ref` instead.

Type-checking and linting do not invoke the linker and work without a native BLAS library
installed. Running `blood test` links and executes against the native CBLAS library:

```sh
# Type-check and lint without a native library:
blood check pkg/blas/cblas/
blood lint pkg/blas/cblas/

# Run parity tests (macOS uses system Accelerate automatically; Linux needs libopenblas):
blood test pkg/blas/cblas/cblas_tests.blood
```

If using a non-system OpenBLAS build on Linux, pass `LIBRARY_PATH=/path/to/lib` (and
`LD_LIBRARY_PATH=/path/to/lib` for a shared library).

## Using `pkg/blas/cblas` from another package

Downstream packages must explicitly opt into native FFI on their dependency edge and declare
`ffi: Ffi {}` at the root that provides `blas.cblas.Sys`:

```blood
Package {
    name: "my_app"
    deps: [
        Dep { name: "blas" },
        Dep { name: "blas.cblas", allow_ffi: true },
    ]
    ffi: Ffi {}
}
```

```blood
provide { blas.cblas.Sys, blas.cblas.Live } {
    let a: [f64; 4] = [1.0, 2.0, 3.0, 4.0]
    let b: [f64; 4] = [5.0, 6.0, 7.0, 8.0]
    let c: [f64; 4] = [0.0; 4]
    blas.Blas.dgemm(.NoTrans, .NoTrans, 2, 2, 2, 1.0, a, 2, b, 2, 0.0, mut c, 2)?
}
```

## Trust boundaries and safety notes

- **Trusted native code (`allow_ffi: true`):** CBLAS runs as native C/Fortran code in the same
  process; Blood's capability system does not sandbox foreign libraries. `pkg/blas/cblas` declares
  `caps: []`, uses zero `std.Unsafe`, and restricts `ffi.symbols` to the exact 12 `cblas_*` entry
  points. All raw operations on `Sys` are `priv fn`.
- **LP64 ABI only (NOT ILP64):** `Sys` binds the standard 32-bit `int` CBLAS ABI (`cblas_*`
  without `$ILP64` / `64_` suffixes). Do **not** link an ILP64 (64-bit `int`) BLAS library under
  the un-suffixed symbol names. Every `u64` dimension, stride, and leading dimension is checked to
  be `<= 2_147_483_647` (`i32.MAX`) before calling CBLAS; larger values fail closed with
  `blas.Error.DimensionOverflow`.
- **Shared validation, zero-dimension, and `alpha` scaling safety:** `Live` checks `i32` bounds
  first, then reuses `blas.validate_*` from `pkg/blas` so stride, leading dimension, and
  buffer-length checks cannot drift from `blas.Ref`. Before crossing FFI:
  - When `n == 0` (Level 1), `m == 0 || n == 0` (Level 2/3), or `k == 0` (Level 3), `Live` handles
    any required `beta` scaling via `blas.scale_or_zero_*` and returns without calling CBLAS, so
    empty slice pointers are never passed across FFI.
  - When `alpha == 0.0`, `saxpy`/`daxpy` return early and `sgemv`/`dgemv`/`sgemm`/`dgemm` apply
    `beta` via `blas`'s shared `blas.scale_or_zero_*` helpers (matching `blas.Ref`, avoiding
    OpenBLAS `<= 0.3.34` `USE_SMALL_MATRIX_OPT` reading `A`/`B` and poisoning outputs with `NaN`,
    and avoiding Apple Accelerate writing `-0.0` for `alpha == 0.0, beta == -0.0`).
  - In `sscal`/`dscal`, `alpha == 1.0` returns early, and `alpha == 0.0` runs
    `x[i * incx] = alpha * x[i * incx]` directly in Blood so `0.0 * NaN` and `0.0 * ±Inf` remain
    `NaN` (matching `blas.Ref` and avoiding OpenBLAS `< 0.3.28` turning them into `0.0`).
  - In `snrm2`/`dnrm2`, `Live` delegates directly to CBLAS and falls back to `blas.Ref` only on the
    cold path where CBLAS returns `NaN`, so repeated `±Inf` elements without `NaN` return `+Inf`
    instead of `NaN` (avoiding OpenBLAS ARM/ARM64 `nrm2` `Inf / Inf` behavior while preserving
    `NaN` propagation).
- **Thread safety:** `Sys` is `shareable` because the bound routines only read caller-owned
  immutable slices and write disjoint caller-owned mutable slices.
