# `pkg/gpu/metal`

Native Apple Metal compute and buffer-copy backend (`namespace gpu.metal`), providing
`gpu.metal.Live` as a native implementation of [`gpu.Gpu`](../) (`pkg/gpu`) alongside the sealed
`gpu.metal.Metal` compute-extension service.

## Usage

Downstream packages must opt into native FFI on their dependency edge and declare `ffi: Ffi {}`
at the root that wires `gpu.metal.Sys`:

```blood
Package {
    name: "my_app"
    deps: [
        Dep { name: "gpu" },
        Dep { name: "gpu.metal", allow_ffi: true },
    ]
    ffi: Ffi {}
}
```

```blood
provide { gpu.metal.Sys, gpu.metal.Live } {
    let desc = gpu.BufferDesc {
        size: 16u64
        usage: gpu.BufferUsage.from_bits(gpu.BUF_COPY_DST | gpu.BUF_COPY_SRC)
        memory: .HostVisible
    }
    let buf = gpu.Gpu.create_buffer(desc)?
    defer gpu.Gpu.destroy_buffer(move buf)
    gpu.Gpu.write_buffer(mut buf, 0u64, [1u8, 2u8, 3u8, 4u8])?
}
```

Each `provide { gpu.metal.Sys, gpu.metal.Live }` scope allocates an isolated Metal device context
with a fresh `gpu.HostIssuer` and releases it when the scope exits.

## Scope and backend notes

- **Compute and buffer-copy only (v1):** textures and render passes on `gpu.Gpu` are out of scope
  and fail closed with `gpu.Error.InvalidDesc`.
- **Threadgroup size:** because MSL specifies threadgroup size at dispatch time rather than in the
  shader, `gpu.Gpu.dispatch(x, y, z)` dispatches `(x, y, z)` threadgroups with size
  `(min(pipe.maxTotalThreadsPerThreadgroup, 256), 1, 1)`. Use `Metal.dispatch_threadgroups` or
  `Metal.dispatch_threads` for explicit 1D/2D/3D threadgroup dimensions, and `Metal.set_bytes` /
  `Metal.set_threadgroup_memory_length` for inline push constants and `threadgroup` memory.
- **Bind-group mapping and alignment:** `set_compute_bind_group` accepts `index == 0` only and
  maps `binding` (`0..=30`) 1:1 to MSL `[[buffer(binding)]]`. `bind_buffer` enforces 256-byte
  offset alignment for `BUF_UNIFORM`, 4-byte offset alignment for `BUF_STORAGE`, and 4-byte size
  alignment.
- **Shaders:** `compile_shader` accepts `.Msl` (compiled with `MTLMathModeSafe` on macOS 15+,
  `fastMathEnabled = NO` on earlier releases, and `MTLLanguageVersion3_1` on macOS 14+) and
  `.Metallib`. Other `ShaderFormat` variants fail closed with `gpu.Error.InvalidShader`.
- **Private buffers:** `MemoryHint.DevicePrivate` maps to `MTLResourceStorageModePrivate`;
  `write_buffer` and `read_buffer` use a transient shared staging blit. `HostVisible` and
  `Readback` map to `MTLResourceStorageModeShared`.
- **Platform support:** `package.blood` compiles `mac/metal_gpu.m` (ARC) and links `Foundation`
  and `Metal` on macOS only. On non-Darwin targets, `Sys` calls are gated behind
  `@target(os: "macos")` and `std.os.target() is .MacOs`, so `Live` fails closed with
  `gpu.Error.NoDevice` without linking Metal.

## Trust boundaries and safety

- **Trusted native code (`allow_ffi: true`):** `mac/metal_gpu.m` and Apple's Metal framework run
  as native code with host process privileges. `pkg/gpu/metal` declares `caps: []`, uses zero
  `std.Unsafe`, and restricts `ffi.symbols` to the exact 36 `blood_gpu_metal_*` entry points.
- **No raw pointers in Blood:** handles across FFI are opaque generation-tagged 64-bit slot IDs
  (with bit 63 clear, never colliding with `Gpu.Sim`). Stale or unknown IDs fail closed with
  `gpu.Error.InvalidHandle`. Passing a `move`-consumed handle into another `Live` scope traps;
  passing a foreign handle by borrow returns `gpu.Error.InvalidHandle`.
