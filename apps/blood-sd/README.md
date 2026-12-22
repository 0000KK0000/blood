# `blood-sd`

Find-and-replace CLI (`sd` ergonomics) over `std.bytes.find` SIMD search, `pkg/regex`, and atomic
temp-file rename (`std.sys.Fs.write`).

## Build & run

```sh
blood build blood_sd.main -o blood-sd
blood-sd [OPTION]... FIND REPLACE [FILE]...
```

With no `FILE`, or for `-` before `--`, standard input is read (use `-- -` for a literal `-`).

## Options

| Flag | Description |
|---|---|
| `-F`, `--fixed-strings` | Treat `FIND` and `REPLACE` as literal strings (no `$` expansion) |
| `-p`, `--preview` | Print a unified diff preview to stdout without modifying files |
| `-n`, `--max-replacements N` | Cap replacements per file (`0` = unlimited) |
| `-f`, `--flags FLAGS` | Regex flags: `c`, `e`, `i`, `m` (default), `s`, `w` |
| `-s`, `--stdin` | Read from standard input and write to standard output |
| `--json` | Print JSON summary (`files_scanned`, `files_changed`, `replacements`, optional `preview`) |
| `-h`, `--help` / `-V`, `--version` | Show help or version |

In regex mode, `$$` emits a literal `$`, `$0`/`${0}` expands the full match, and `$1`/`${1}`
expands numbered capture groups (1-based).

## Exit codes

- `0`: success (including `EPIPE`)
- `2`: usage, regex, capture, or I/O error
