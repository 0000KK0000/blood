# jni

Minimal, opt-in pure-Blood JNI 1.6 bindings (`namespace jni`).

The fetched API below needs a release that includes both the `workspace-only` loader rule and these package files. Blood 0.0.19 still loads the raw operations and refuses them.

With `Dep { name: "jni", source: .Blood, allow_ffi: true }` you get the constants, handles and `JValue` conversions in `jni.blood`. Fetched packages cannot hold `std.Unsafe`, even when the caller provides it.

## Raw constructors and JNI calls

For `JClass.from_raw` and the vtable wrappers in `calls.blood`, review and copy this directory into your workspace at `pkg/jni`. Include it in `workspace.blood` and use `Dep { name: "jni", allow_ffi: true }` in your app. Both packages must declare `ffi`; the app can use `ffi: Ffi {}` if it binds no symbols itself.

At a local FFI root, use `provide { std.Unsafe } { ... }` for raw constructors. For vtable calls, nest `provide { jni.JniCall } { ... }` inside that block.

- **Zero C sources:** declares `ffi: Ffi { symbols: ["@indirect"] }` and dispatches through `priv`-op `@indirect` calls on `JniCall` (since `std.ffi.CFn<F>` is held as data).
- **Types (64-bit little-endian):** transparent 64-bit handles (`JniEnv`, `JavaVm`, `JClass`, `JObject`, `JString`, `JByteArray`, `JMethodId`, `JFieldId`), linear owning refs (`LocalRef`, `GlobalRef`), little-endian 8-byte `JValue`, and `JniError`.
- **Safety boundaries:** checks null `JNIEnv*`, null required refs, negative/overflowing indices, embedded NUL bytes, and 4-byte supplementary UTF-8 (`>= 0xF0`, returning `JniError.InvalidUtf8` for JNI Modified UTF-8 safety) before reading the vtable. Callers must call `exception_check` / `exception_clear` after throwing JNI calls before making further JNI calls.
