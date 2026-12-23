# Packages and First-Party Libraries

One `package.blood` per package; `workspace.blood` groups members. `blood show` and `blood map` cover `std`, every workspace member and the packages you've added.

## Manifest (`package.blood`)

```blood
Package {
    name: "app"
    entry: "app.main"
    deps: [
        Dep { name: "regex", source: .Blood }
        Dep { name: "http", source: .Blood, caps: [.Clock, .Fs, .Net, .Process, .Random, .Scheduler] }
    ]
    test_deps: [Dep { name: "verify", source: .Blood }]
    grants: [
        Grant { via: ["http", "schedule"], caps: [.Clock] }
        Grant { via: ["http", "tls"], caps: [.Fs] }
        Grant { via: ["http", "tls.io"], caps: [.Fs, .Net] }
    ]
}
```

Only `name` is required: up to 128 ASCII letters, digits, `_`, `-` and `.`, such as `app` or `ui.app`. Each part between dots starts with a letter or `_`.

- **Sources:** `.Blood` is one of Blood's own packages, fetched from its repository at the version that matches your compiler. `.Path { path: "../shared" }` is a workspace member's folder, relative to this one; with no `source`, the member is found by name. `.Git { url, tag | branch | rev, path? }` is a repository (`path` picks a subfolder). `package.lock` pins the exact contents.
- **Capabilities:** leave `caps` out and the package may use whatever its `needs` add up to. Set it to allow only some of `.Fs .Net .Process .Env .Stdio .Tty .Clock .Random .Db .Scheduler`; `[]` allows none. Tests here also get `test_caps`. For a workspace dependency, your `caps` and its `Dep.caps` must both cover what it declares and passes on.
- **External packages get nothing by default.** A direct dependency gets what its `Dep { caps }` lists. A package you don't depend on directly needs a `Grant` if it asks for access, and `via` starts at the package you added. `blood pkg add http` prints all of these lines, ready to paste. Then run `blood pkg lock`.
- **`grants`** go in `workspace.blood`, or in `package.blood` if there's no workspace. Those in a fetched package don't count, and its `test_deps` aren't fetched.
- **C code** needs `ffi`, `allow_ffi` or `allow_callbacks`: see `blood guide ffi`.
- **Other fields:** `trust`, `version`, `src`, `batches`, `unloaded`. A name can't be in both `deps` and `test_deps`.

## Workspace and tests

```blood
Workspace { members: ["app", "pkg/*"] }
```

`members` is required (`pkg/*` is one level, `pkg/**` all of them). A command covers every member unless you name what to check or test. Start with `blood new [PATH]` (`--lib`, `--workspace`), then `blood check && blood test && blood build app.main -o ./demo` (Clang 16+).

Put tests in a sibling `foo_tests.blood` (`*_spec.blood`, `tests.blood` and inline `test` also work). Without `batches`, test files go in their own batch that builds skip. With it, say so yourself: `Batch { name: "tests", marks: [.Test, .Leaf], include: [...], exclude: [...] }`. The first batch that matches a file claims it.

The batch name `workspace-only` reserves files for local builds, including ordinary program builds. Put it before any overlapping glob. Fetched `.Blood` and `.Git` dependencies omit those files, even with `allow_ffi: true`. A local package still needs `ffi` to use `std.Unsafe`.

## `blood pkg`

```sh
blood pkg add csv                      # one of Blood's own packages
blood pkg add github:owner/repo@v1.0.0 # a Git tag or 40-hex SHA
blood pkg add ../local-lib             # a workspace member
blood pkg remove NAME [--test] [--dry-run]
blood pkg update [NAME] [--dry-run] [--offline]
blood pkg lock [--offline]
blood pkg fetch [--offline]
blood pkg why NAME
blood pkg info NAME
```

`add` also takes `--name`, `--test`, `--path`, `--hash`, `--caps`, `--allow-ffi`, `--allow-callback IDENT`, `--dry-run` and `--offline`; a Git URL takes one of `--tag`, `--branch` or `--rev`.

**Publishing:** there's no central registry. Run `blood new mylib --lib`, push it to Git and tag it (`git tag v0.1.0 && git push --tags`). Others add `github:owner/mylib@v0.1.0`, with `--path` for a folder in a bigger repository.

**`std-store`** is the precompiled standard library beside `blood`. `$BLOOD_STD_STORE` points to another one; `=0` turns it off.

See also: `blood guide std`, `blood guide language`, `blood guide ui`. This list is [`pkg/README.md`](../../pkg/README.md):

<!-- include: pkg/README.md -->
