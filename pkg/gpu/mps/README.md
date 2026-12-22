# `pkg/gpu/mps`

Generic Apple Metal Performance Shaders (MPS) matrix multiplication (`namespace gpu.mps`),
encoding row-major 2D and batched 3D GEMM (`C := alpha * op(A) * op(B) + beta * C`) directly onto
[`gpu.metal`](../metal/) `gpu.Encoder` command buffers and `gpu.Buffer` allocations with zero
intermediate copies or extra synchronization.

## Usage

```blood
Package {
    name: "my_app"
    deps: [
        Dep { name: "gpu" },
        Dep { name: "gpu.metal", allow_ffi: true },
        Dep { name: "gpu.mps", allow_ffi: true },
        Dep { name: "blas" },
    ]
    ffi: Ffi {}
}
```

```blood
provide { gpu.metal.Sys, gpu.metal.Live, gpu.mps.Sys, gpu.mps.Live } {
    let enc = gpu.Gpu.begin_encoder()?
    gpu.mps.Mps.gemm(mut enc, a, b, mut c, gpu.mps.GemmDesc { m: 64u32, n: 64u32, k: 64u32 })?
    let cmd = gpu.Gpu.finish(move enc)?
    let fence = gpu.Gpu.submit(move cmd)?
    gpu.Gpu.wait_fence(fence)?
}
```

Because `Mps.gemm` encodes into the same `MTLCommandBuffer` as `gpu.metal`, Metal compute passes,
buffer copies/fills, and MPS GEMMs can be interleaved freely inside a single `gpu.Encoder` and
submitted once.

## Supported types and constraints

- **Data types (`DType`):** `F32 -> F32`, `F16 -> F16`, `F16 -> F32` (via cached
  `MPSMatrixMultiplication`), and `Bf16 -> Bf16`, `Bf16 -> F32` (via cached
  `MPSNDArrayMatrixMultiplication` with `preferPackedRows = YES`; requires macOS 15.0+). Because
  `MPSNDArrayMatrixMultiplication` ignores `alpha != 1.0` when `sourceCount == 2`, the `Bf16`
  path uses `sourceCount == 3` whenever `beta != 0.0 || alpha != 1.0` (with `beta = 0.0` still
  omitting `C`).
- **Layout and scaling:** row-major. For `F32` and `F16`, optional `lda`/`ldb`/`ldc` and
  `a_stride`/`b_stride`/`c_stride` (`0` = tight packed; ignored when `batch == 1`) are
  supported. Because `MPSMatrixMultiplication` ignores non-packed `matrixBytes`, custom batch
  strides encode one 2D GEMM per slice onto the same command buffer. `Bf16` requires tightly packed
  leading dimensions and batch strides (non-packed strides fail closed with
  `gpu.Error.InvalidDesc`). `beta == 0.0` skips reading `C` (even when `C` holds `NaN`/`Inf`);
  `alpha == 0.0` still runs through MPS, so `NaN`/`Inf` in `A` or `B` can propagate as `NaN`.
- **Usage and bounds:** `a`, `b`, and `c` must carry `gpu.BUF_STORAGE`, belong to the active
  `gpu.metal.Live` scope, have offsets aligned to their element width, and fit the full matrix
  span without `u64` overflow.
- **Platform support:** compiles `mac/mps_gemm.m` (ARC) and links `Foundation`, `Metal`, and
  `MetalPerformanceShaders` on macOS only. On non-Darwin targets, `Sys` calls are gated behind
  `@target(os: "macos")` and `std.os.target() is .MacOs`, so `Mps.gemm` fails closed with
  `gpu.Error.NoDevice` without linking MPS.

## Trust boundaries and safety

- **Trusted native code (`allow_ffi: true`):** `mac/mps_gemm.m` and Apple's MPS framework execute
  as native code with host process privileges. `pkg/gpu/mps` declares `caps: []`, uses zero
  `std.Unsafe`, and restricts `ffi.symbols` to `blood_gpu_mps_gemm`.
- **No raw pointers in Blood:** `Live` obtains opaque generation-tagged `(context_id, id)` pairs
  from `gpu.metal.Metal` and resolves them under `gpu.metal`'s device mutex through
  `mac/metal_interop.h`.
