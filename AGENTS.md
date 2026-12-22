# Blood

Self-hosting systems language written in Blood (native host bindings where needed). **Goal:** seconds from edit to complete verdict (types, ownership, reaching tests), through Blood only.

## Route

- **Write Blood (syntax, idioms, CLI, stdlib & `pkg/`):** [skills/blood/SKILL.md](skills/blood/SKILL.md)
- **Compiler/stdlib/pkg workflow:** [docs/compiler-workflow.md](docs/compiler-workflow.md)
- **Style, naming, UI & build DSLs:** [Blood style guide](docs/blood-style.md) (packages, visibility, tests, [build DSLs](docs/blood-style.md#build-dsls-from-ordinary-functions), lint), [Blood Lexicon](docs/lexicon.md) (naming, folders), [native and terminal UI](docs/guide/ui.md).
- **Visibility today:** write `pub` on exported items and exported `pub struct` fields, and `priv` on hidden items and fields; never leave new helpers bare. Before changing an existing `priv`, check the [planned visibility rules](docs/blood-style.md#visibility).
- **Defaults & trust boundaries:** [docs/blood-defaults.md](docs/blood-defaults.md)
- **Profiling & speed:** [docs/guide/perf.md](docs/guide/perf.md)
- **Releasing:** [docs/releasing.md](docs/releasing.md)
- **Security:** [.github/SECURITY.md](.github/SECURITY.md)
- **Open work:** GitHub Issues (`pain`, `debt`)
- **Doc freshness:** query live symbols/docs via `blood map` / `blood show` (do not copy inventories into markdown); keep `AGENTS.md` <= 8 KiB, zero `file:line` refs or broken paths, and tag slim invariant docs `Status: normative` in lines 1-5.
- **Package-local guides:** `compiler/llvm/AGENTS.md`, `pkg/ui/AGENTS.md`, `pkg/ui/linux/AGENTS.md`, `pkg/terminal/AGENTS.md`

## Workflow

Iterate with `blood test` (auto-syncs default branch unless `--frozen`; piped output is compact). Run `blood check` and `blood lint` once at the end (plus `blood build` for binaries):

```sh
blood load .                                          # once; .blood/store else .blood/store-main (--db / $BLOOD_DB)
blood test -k 'name' path/to/file_tests.blood         # inner loop; --help / --help-all for all verbs
blood check compiler/own/ && blood lint compiler/own/ # finish gate (once at end; covers untested code)
blood build --dev blood.drive.main -o /tmp/blood-dev  # omit --dev for a release self-build
```

Set `BLOOD_STD_STORE=0` (or empty) to disable mounting the sealed `std-store`; an invalid explicit path fails closed.

## Docs in the code

`blood map compiler/own --docs` lists what a directory holds, and `blood show --docs std.Vec.get` prints one definition's docs. Change `///` comments, `Note` text and CLI behavior in the same commit as the code, along with any version or table a drift test compares.

## Invariants

- **Language & tooling:** write compiler, stdlib, packages, apps, and new repo tooling/config in Blood (or data-in-Blood like `package.blood`), not new `.sh`, `.ps1`, `.py`, or heavy `.yml` (keep Actions YAML thin). Rust is confined to `bench/wasm/rust/`, `bench/1brc/rust_1brc.rs`, and `bench/scheduler-eval/rust/`; Go to `bench/scheduler-eval/go/` (excluded test oracles stay out of the public export); Python is forbidden outside `tools/kaizen-check --strict`.
- **Pre-alpha, zero back-compat [remove when cutting Blood 1.0]:** no `@deprecated`, compat layers, legacy wrappers, or dead enums (syntax, internal APIs, CLI flags, `B2_*` env vars, wire codecs). Delete the old path, retarget tests, and sweep callers, docs, `tools/`, and `.github/workflows/` in one commit. Keep JSON `schema_version: 1`; bump binary on-disk headers only when old local caches would misread bytes.
  - *Allowed exceptions (`tools/kaizen-check`):* external OS/protocol/RFC/UCD parity (`kaizen:allow-compat`), or a real seed/cutover blocker (`compat: expires: YYYY-MM-DD`, <=30d, plus a GitHub `debt` issue `#N` and concrete deletion trigger on the same line — never rewrite a met trigger into vague prose).
  - *Live in-tree exceptions:* `retired_verb_hint` messages for retired verbs (`edit`, `status`, `forge`, `key`, excluded from `VERB_SPECS` and rejected as `UnknownCommand`; legacy `B2_*` fallback was retired after the `v0.0.16` seed pin).
- **One canonical thing:** one type, API, knob, and flag per concept; never put an unimplemented CLI flag in `--help` (remove when retiring, re-add when implemented).
- **Eval-gated DX:** test formatting, diagnostic, or syntax/DX changes on agent evals; keep one canonical AST and pick hard-reject vs. warn-and-normalize by measured eval friction vs. compiler cost.
- **Measure first:** profile with `blood profile` before optimizing, climb explicit checks (`@budget`) only at measured hotspots, and add no speculative heuristics. Keep `--against` for a rival command (`profile`-only today) and `--compare` for a saved baseline (`bench` offers `--compare`, `--save`, `--twin`; see `VERB_SPECS` in `compiler/drive/cli_parse.blood`).
- **Effects & honest boundaries:** never add undeclared `needs` on a `trait` `impl`; do not widen `Host` or `std.os.Libc` (use granular `std.sys.*`). Never oversell boundaries (`allow_ffi: true` is trusted native code, `requires`/`ensures` are runtime contracts, Windows `x86_64` is experimental in `0.x`, `pkg/tls` is unaudited).
- **Names & env vars:** use plain names (`blood-dev` over `bdev`, `--seeds` over `--shuttle`); keep internal codenames and legacy prefixes out of paths, flags, and user-facing text. Env vars use `BLOOD_*`; `BLOOD_JOBS` is RAM-aware with no arbitrary cap. Respect CI's peak-RAM ceiling.
- **Zero `unsafe`:** none in `.blood`; clone heap owners explicitly with `.clone()` (no `/// hand:` boilerplate stamps; log systemic gaps as GitHub `pain` issues).
- **Outside judges & drift:** verify LLVM emitter changes with real `clang` / `wasm-ld`, parser changes on the full repo, and runtime/allocator changes under `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`. Run `compiler/drive/skill_drift_tests.blood` and `skills/blood/check-examples` when changing a verb, diagnostic code, or taught form.
- **Ledgers & grep safety:** file a GitHub `pain` issue before working around Blood friction or duplication; note deletion triggers inline with `compat: expires: YYYY-MM-DD (#N)` (and a `debt` issue) when adding temporary migration glue. Never run unignored `grep -r` from repo root without excluding `target/` (prefer `rg` or name `std/ compiler/ pkg/ apps/`).
