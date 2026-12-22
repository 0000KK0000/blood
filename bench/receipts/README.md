# Benchmark Receipts & Doc Sync

Tables and lines between `bench:begin` and `bench:end` markers in tracked docs are generated from the JSON receipts in this directory by `blood-dev bench-render-docs`. Other numbers in the docs, including the CLI tool READMEs (`apps/bgrep`, `apps/bfd`, `apps/bjq` and others), are not backed by a receipt here and must state their own version, machine and run conditions.

## Files

| Path | Suite | Purpose |
| --- | --- | --- |
| `bench/receipts/bvr41.json` | `bvr41` | 41-program single-core suite vs Rust |
| `bench/receipts/build.json` | `build` | Compiler and suite build wall times |
| `bench/receipts/csv.json` | `csv` | CSV parsing benchmark (`pkg/csv`) |
| `bench/receipts/repo-stats.json` | `repo-stats` | Tracked file, package, and app counts from `git ls-files` |
| `bench/receipts/tools/<tool>.json` | `<tool>` | Individual CLI tool benchmarks *(planned; none committed yet)* |

## Schema v1

Every `*.json` file under `bench/receipts/` must be a JSON object with these required top-level fields:

| Field | Type | Constraint |
| --- | --- | --- |
| `schema_version` | integer | `1` |
| `suite` | string | Non-empty |
| `commit` | string | 40 lowercase hex characters (`^[0-9a-f]{40}$`) |
| `date_utc` | string | ISO-8601 UTC (`YYYY-MM-DDTHH:MM:SSZ`) |
| `machine` | object | Hardware/OS description (public info only) |
| `toolchains` | object | Compiler and tool versions |
| `watch_paths` | string[] | Repo-relative path prefixes (e.g. `["std/", "compiler/llvm/", "bench/bvr/"]`); no leading `/` or `:`, and no `.` or `..` segments |
| `results` | object | Suite-specific measured results |
| `caveats` | string[] | Methodology caveats (may be empty) |

Optional top-level fields:

- `rivals_commit`: 40 lowercase hex characters.
- `notes`: string.
- `status`: `"verified"`.
- `historical` (`bvr41` only): non-empty string without newlines. It marks the receipt as a dated record that no longer supports current performance conclusions and says why. `bvr41-compiler-bullet` and `readme-perf-table` then render a dated note built from `results.configs[0]` and this text instead of `compiler_bullet` and `readme_rows`; `bvr41-summary` and `bvr41-metrics` still render the recorded values, so pages using them must carry their own historical context. The `results` stay as recorded. Remove the field when a like-for-like rerun replaces the receipt.

Canonical top-level receipt files (`bvr41.json`, `build.json`, `csv.json`, `repo-stats.json`) must use the matching `suite` name. Each file must contain a single RFC 8259 JSON object (no concatenated JSON documents), and rendered string fields must not contain newlines.

### Suite-specific `results` shapes

- **`bvr41`**:
  - `configs`: non-empty array of `{ label, vs_std, vs_crates, vs_crates_mi, wall_blood_vs_mi }` (non-empty strings).
  - `metrics`: non-empty array of `{ label, text }` (non-empty strings).
  - `compiler_bullet`: non-empty string (bullet body without a leading `- `).
  - `readme_rows`: non-empty array of `{ workload, baseline, result, notes }` (non-empty strings; `notes` may be empty).
- **`build`**:
  - `rows`: non-empty array of `{ step, wall, notes }` (`step` and `wall` non-empty strings; `notes` string).
- **`csv`**:
  - `rows`: non-empty array of `{ baseline, wall, ratio, wins }` (non-empty strings).
  - `baseline_header`: optional non-empty string (defaults to `"Baseline"`).
  - `readme_row`: `{ workload, baseline, result, notes }`.
- **`repo-stats`**:
  - Non-negative integers: `tracked_files`, `blood_files`, `std_blood_files`, `compiler_blood_files`, `pkg_count` (`pkg/*/package.blood`), `app_count` (`apps/*/package.blood`).

### Privacy

Never store private hostnames, tailnet domains, home directory paths, or usernames in any receipt. `blood-dev bench-check-receipts` scans both raw file text and decoded JSON keys/strings, rejecting private path prefixes, tailnet domains, SSH key/session markers, and any extra locally configured leak patterns.

## Doc markers

Wrap generated sections in standalone HTML comments:

```markdown
<!-- bench:begin repo-stats-line -->
...generated content...
<!-- bench:end -->
```

Rules:

- Markers inside fenced code blocks (`` ``` `` or `~~~`) are ignored.
- Unclosed `begin`, stray `end`, nested `begin`, malformed markers, or unknown IDs exit with status `2` and print `file:line`.
- If a document references a block ID whose required receipt file is missing, `blood-dev bench-render-docs` exits with status `2`.
- Surrounding prose, file permissions, and trailing newline behavior are preserved verbatim; unchanged files are not rewritten.

### Supported block IDs

| Block ID | Required receipt(s) | Output |
| --- | --- | --- |
| `bvr41-summary` | `bvr41.json` | 5-column Markdown table from `results.configs` |
| `bvr41-metrics` | `bvr41.json` | Bullet list (`- **label:** text`) from `results.metrics` |
| `bvr41-compiler-bullet` | `bvr41.json` | Single bullet from `results.compiler_bullet`, or the dated `historical` note |
| `build-times` | `build.json` | 3-column Markdown table from `results.rows` |
| `csv-summary` | `csv.json` | 4-column Markdown table from `results.rows` |
| `readme-perf-table` | `bvr41.json`, `csv.json` | 4-column table combining `readme_rows` and `readme_row`; with `historical`, only `readme_row` followed by the dated note |
| `repo-stats-line` | `repo-stats.json` | Single-line count summary (e.g. `3,313 .blood files across 43 packages and 33 apps`) |

## Commands

Build the checkout’s renderer with `blood build --dev bdev.main -o ./blood-dev` and use that binary for the commands below. The copy bundled with an older compiler may predate changes to the receipt format. Neither rendering nor validation needs `jq`. Their tests are `apps/bdev/bench/receipts_tests.blood` and `apps/bdev/bench/receipts_live_tests.blood`.

```sh
./blood-dev bench-render-docs
./blood-dev bench-render-docs --check
./blood-dev bench-render-docs --list-ids
./blood-dev bench-check-receipts
./blood-dev bench-check-receipts --freshness
./blood-dev bench-check-receipts --strict-freshness
./blood-dev bench-check-receipts --update-repo-stats
```

By default `blood-dev bench-check-receipts` validates all receipts and runs `bench-render-docs --check`, without failing when unrelated PRs add or remove `.blood` files. Pass `--check-repo-stats` to enforce exact `repo-stats.json` counts against `git ls-files`.
