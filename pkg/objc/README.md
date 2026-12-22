# objc

Objective-C interop handles, `MainThread` / main-queue dispatch helpers, and the compiler-emitted `blood_objc_try` exception guards for Darwin (macOS and Apple app targets including iOS; `Foundation`).

## Files

- `objc.blood`, `retained.blood`, `block.blood` — Objective-C handles, retention, and blocks
- `cg.blood` — CoreGraphics 64-bit Darwin geometry types (`CgPoint`, `CgSize`, `CgRect`)
- `class_builder.blood` — runtime class registration
- `main_thread.blood` — main-thread affinity and `libdispatch` main-queue helpers (`dispatch_get_main_queue`, `dispatch_async_f`, `dispatch_async_main_f`)
- `try.blood` — `NSException` guard bridge over compiler-emitted `blood_objc_try`
- `weak.blood` — address-stable zeroing weak references (`Weak<T>`, `WeakSys`, `weak_new`, `weak_upgrade`, `weak_drop`)

## Tests

```sh
blood check pkg/objc/
blood test pkg/objc/
```
