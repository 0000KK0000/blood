# objc

Objective-C interop handles, `MainThread` / main-queue dispatch helpers, and the compiler-emitted `blood_objc_try` exception guards for Darwin (macOS and Apple app targets including iOS; `Foundation`).

The fetched API below needs a release that includes both the `workspace-only` loader rule and these package files. Blood 0.0.19 still loads the raw operations and refuses them.

Use `Dep { name: "objc", source: .Blood, allow_ffi: true }` for the fetched package. It includes class registration, but adding methods, accessing ivar storage and borrowing an IMP receiver require `std.Unsafe`. Fetched packages cannot hold that service.

For those operations, review and copy this directory into your workspace at `pkg/objc`. Include it in `workspace.blood`, use `Dep { name: "objc", allow_ffi: true }` in your app, and declare `ffi` there. Provide `std.Unsafe` at a local FFI root.

## Files

- `objc.blood`, `retained.blood`, `block.blood` — Objective-C handles, retention, and blocks
- `cg.blood` — CoreGraphics 64-bit Darwin geometry types (`CgPoint`, `CgSize`, `CgRect`)
- `class_builder.blood` — runtime class registration
- `class_access.blood` — method installation, raw ivar access and `with_receiver` (workspace only)
- `main_thread.blood` — main-thread affinity and `libdispatch` main-queue helpers (`dispatch_get_main_queue`, `dispatch_async_f`, `dispatch_async_main_f`)
- `try.blood` — `NSException` guard bridge over compiler-emitted `blood_objc_try`
- `weak.blood` — address-stable zeroing weak references (`Weak<T>`, `WeakSys`, `weak_new`, `weak_upgrade`, `weak_drop`)

## Tests

```sh
blood check pkg/objc/
blood test pkg/objc/
```
