# bgrep

A recursive line-oriented searcher written in Blood with ripgrep-compatible human and `--json`
output (suitable for OpenCode's `OPENCODE_RG_BIN` seam). Plain literals normally take the SIMD
path, and regex patterns compile through `pkg/regex`. `bgrep` and every package it builds from
compile zero C sources and have no `unsafe` blocks. It reaches the OS through `std` and one
`pkg/walk` FFI symbol, Darwin's `getattrlistbulk(2)`.

## Drop-in for `rg`, not GNU `grep`

bgrep parses its command line with **ripgrep**'s (`rg`) flags and meanings, so it targets `rg`
command lines and not GNU `grep`: the same letters are ripgrep's flags. A few `rg` flags are not
implemented (`--pre`, `--pre-glob`, `--generate`, `--debug`, `--trace` and others; they exit `2`),
and some cases deviate; see the [compatibility matrix](#ripgrep-compatibility-matrix-v019). A grep
command line that leans on `-E`, `-r` or `-G` therefore does not mean what grep means, and the fix
is to write the ripgrep spelling:

| grep spelling | what bgrep does with it | write instead |
|---|---|---|
| `grep -E '^al' f` | `-E ENC` is `--encoding=ENC`: `bgrep: error parsing flag -E: unknown encoding '^al'`, exit 2 | `bgrep '^al' f`: patterns are already regex |
| `grep -rlE PAT DIR` | `-r` is `--replace` and takes `lE` as its replacement text, so each match prints as a rewritten line instead of a file name | `bgrep -l PAT DIR`: a directory operand is walked recursively and `-l` prints file names |
| `grep -G PAT f` | `-G GLOB` is `--glob-not=GLOB` (matching ripgrep 16), not grep's basic-regexp mode, so `PAT` is treated as an exclusion glob instead of a regex pattern | `bgrep PAT f`: there is only the regex dialect below |

Invoking bgrep through a `grep` symlink or alias changes nothing. bgrep follows ripgrep's flag
conventions, with some differences in behavior: see the
[omissions](#intentional-omissions--not-supported) and [known
deviations](#known-deviations).

## Run

Install it with `brew install anomalyco/tap/bgrep`, `yay -S bgrep-bin` on Arch, or an archive from
[Anomaly Releases](https://anoma.ly/release/bgrep/cli/stable.json), then:

```sh
bgrep "fn [a-z_]+\(" compiler
bgrep -F "fn main" compiler
bgrep -t rust -T lock "unsafe" src/
bgrep -r '[$1]' 'f(oo)' src/
bgrep -i --json --hidden --glob='!**/.git/**' -- "needle" .
bgrep -C 2 -w -m 3 --color=always "pattern" src/
```

### Repeat directory searches

`bgrep --cache TODO src` builds a small local index as it searches. Use `BGREP_CACHE=1`
to opt in for a shell, `--no-cache` to skip it for one run, or `BGREP_NO_CACHE=1` to
disable it even when a command specifies `--cache`. The default does no cache I/O.

On Linux and macOS, unsorted searches of one directory can reuse a local index, so repeated
selective searches read fewer files. It lives under `$BGREP_CACHE_DIR` (if absolute), `$XDG_CACHE_HOME/bgrep` or
`~/.cache/bgrep`, and stores file names, metadata, selected two-byte search prefixes and hashed
fragment bitsets. Delete it
at any time. Before skipping a file, bgrep checks its identity, size and timestamps. A missing,
damaged or unwritable cache falls back to a normal scan, and so do searches the index does not
support. Windows always uses the normal scanner.

### Output defaults

- **TTY stdout:** line numbers on (`-n`) except when searching stdin alone; `--column` implies line
  numbers unless `-N`; `--heading` on only when file names are shown; auto colour on when
  `NO_COLOR` is unset, `CLICOLOR` is not `0`, and `TERM` is set and not `dumb` on Unix (unset
  `TERM` is allowed on Windows); line-buffered flushing.
- **Piped / redirected stdout:** line numbers off unless `-n` (or `--column`, unless `-N`),
  `--no-heading` unless `--heading`, colour off unless `--color=always` or `--color=ansi` (even with `CLICOLOR_FORCE`),
  64 KiB block flushing.
- **Single explicit file or stdin:** filename prefix omitted unless `-H` (`-c` prints `N` rather than
  `path:N`).
- **Implicit stdin:** inspects `fstat(0)` and reads stdin only when fd 0 is a pipe/FIFO, regular file
  or socket. `bgrep pat </dev/null` searches `.` instead of empty stdin.

### Flags

- **Search:** `-e PATTERN`/`--regexp=PATTERN` (repeatable), `-F`/`--fixed-strings`,
  `-i`/`--ignore-case`, `-s`/`--case-sensitive`, `-S`/`--smart-case`, `-v`/`--invert-match`,
  `-w`/`--word-regexp`, `-x`/`--line-regexp`, `-a`/`--text`, `--binary`,
  `-E ENC`/`--encoding=ENC` (`auto`, `none`, `utf-8`, `utf-16`, `utf-16le`, `utf-16be`, `latin1`,
  `windows-1252`), `--no-encoding` (resets to `auto`),
  `--crlf` (`\r\n` line terminator in `$` matching and output without leaving trailing `\r`),
  `-m N`/`--max-count=N`, `-j N`/`--threads=N` (`0` = auto),
  `--mmap`/`--no-mmap` (which of `rg`'s two NUL checks a named file gets; see Known deviations),
  `--sort=none|path|modified|accessed|created` (`none` is the default unsorted parallel stream;
  `path` gives deterministic path order; timestamp sorts collect paths first, with `created` using
  `st_ctim` on Linux where birth time is absent), `--sortr=none|path|modified|accessed|created`
  (the same, descending).
- **Filter:** `-g G`/`--glob=G` (repeatable, `!G` excludes), `-G G`/`--glob-not=G` (repeatable,
  toggles a leading `!`, so `-G '!G'` re-includes),
  `--iglob=G` (repeatable case-insensitive glob, `!G` excludes),
  `--glob-case-insensitive` (all `-g`/`--glob` and `-G`/`--glob-not` patterns match case-insensitively),
  `-t TYPE`/`--type=TYPE` (repeatable) and `-T TYPE`/`--type-not=TYPE` (repeatable; the later matching flag wins),
  `--type-list` (prints built-in file types and exits `0`), `-.`/`--hidden`,
  `-d N`/`--max-depth=N`, `-L`/`--follow` (follows symlinks with ancestor `(dev, ino)` loop detection),
  `--max-filesize=SIZE` (`K`/`M`/`G` suffixes, case-insensitive; skips walked files strictly larger than `SIZE`),
  `--no-ignore`, `--no-ignore-vcs`, `--no-ignore-parent`, `--no-require-git`,
  `--no-ignore-dot`, `--no-ignore-exclude`, `--no-ignore-global`, `--no-ignore-files`,
  `--ignore-file=PATH` (repeatable), `--one-file-system` (stay on the root's file system),
  `-u`/`--unrestricted` (repeatable: `-u` = `--no-ignore`, `-uu` = `+ --hidden`, `-uuu` = `+ --binary`),
  and `--`.
- **Output:** `-c`/`--count`, `--count-matches`, `-l`/`--files-with-matches`,
  `--files-without-match`, `--files`, `--json`, `--vimgrep`, `--stats`, `--passthru`,
  `-o`/`--only-matching`,
  `-r TEXT`/`--replace=TEXT` (`$0`, `${0}`, `$1`, `$name`, `${name}`, `$$`), `-q`/`--quiet`,
  `--heading`, `--no-heading`, `-H`/`--with-filename`, `-I`/`--no-filename`,
  `-n`/`--line-number`, `-N`/`--no-line-number`, `--column`/`--no-column`,
  `-b`/`--byte-offset`/`--no-byte-offset`, `-0`/`--null`, `-M N`/`--max-columns=N` (`0` disables),
  `-A N`/`--after-context=N`, `-B N`/`--before-context=N`, `-C N`/`--context=N`,
  `--trim`, `--context-separator=SEP`, `--no-context-separator`,
  `--color=never|always|auto|ansi`, `--colors=SPEC` (accepted), `--line-buffered`, `--block-buffered`,
  `--field-match-separator=SEP`, `--no-messages`, `--no-config`, `-h`/`--help`, `-V`/`--version`.

## Ripgrep compatibility matrix (v0.1.9)

The tests cover selected ripgrep compatibility cases. See [known deviations](#known-deviations).
bgrep uses its own error wording and `bgrep:` prefix, and `--json` output contains timings.

### Supported

| Area | Flags |
|---|---|
| Everyday search | pattern/`-e`, `PATH...`, `-F`, `-i`, `-s`, `-S`, `-w`, `-x`, `-v`, `-a`, `--binary` |
| Counting and listing | `-c`, `--count-matches`, `--include-zero`, `-l`, `--files-without-match`, `--files`, `-q` |
| Output shape | `-o`, `-r`, `-A`, `-B`, `-C`, `-m`, `--passthru`, `-b`, `-0`, `-M`, `--trim`, `--stats`, `--json`, `--vimgrep`, `--heading`, `-H`/`-I`, `-n`/`-N`, `--column` |
| Filtering | `-t`, `-T`, `--type-add`, `--type-clear`, `--type-list`, `-g`, `-G`, `--iglob`, `--glob-case-insensitive`, `-d`, `--max-filesize` |
| Ignores | `.gitignore`/`.ignore`/`.rgignore`/`.git/info/exclude`, `--no-ignore`, `--no-ignore-vcs`, `--no-ignore-parent`, `--no-require-git`, `--ignore-file` (leading-`/` anchoring on POSIX **and** Windows roots), `-.`/`--hidden` |
| Multiline and text form | `-U`, `--multiline-dotall`, `--null-data`, `--crlf`, `--path-separator` |
| Ordering | `--sort`/`--sortr` over `path`, `modified`, `accessed`, `created` |
| Regex | default engine (Unicode 16.0: `\pL`, `\p{Script=…}` across 170 scripts, `\b{start}`/`\b{end}`, `\A`/`\z`, lazy quantifiers, inline flags), `-P`/`--pcre2` (lookaround, backreferences, possessive quantifiers, `\K`, `(?>…)`, `(?|…)` branch reset), `--auto-hybrid-regex`, `--engine`, `--no-unicode` |
| Compression | `-z`/`--search-zip`: pure-Blood zero-fork `.gz`/`.zst`, with `bz2`/`xz`/`lz4`/`Z` fallback |
| Config | `BGREP_CONFIG_PATH`, `RIPGREP_CONFIG_PATH`, `--no-config` |
| Targets | `linux-x64`, `linux-x64-baseline`, `linux-arm64`, `macos-arm64`, `windows-x64` |

### Intentional omissions — not supported

| Area | What | Behavior |
|---|---|---|
| Legacy encodings | `Shift_JIS`, `EUC-JP`, `GBK`, `Big5` | rejected by `-E` with a diagnostic and exit `2` |
| Exotic PCRE2 | `(*SKIP)`/`(*PRUNE)` verbs, `(?1)` subroutines, `\g<…>` subroutine calls | refused at compile time with the refusal span, exit `2` |
| Hooks | `--pre`, `--pre-glob` | not implemented (flag is unrecognized, exit `2`) |
| Introspection | `--generate`, `--debug`, `--trace` | not implemented (unrecognized flag, exit `2`) |
| Byte limits | `--max-bytes` | not implemented (unrecognized flag, exit `2`) |

### Known deviations

- A NUL past the first 64 KiB of a named file follows how `rg` reads that file, at any size.
  Outside macOS, `rg` memory-maps regular files by default when given at most ten of them; `--mmap`
  asks for it regardless. `rg` does not memory-map on macOS.
  A mapped file is text until the first printed line (match or context) that holds a NUL, which
  ends output with `binary file matches`. A file `rg` reads with `--no-mmap`, on macOS, or behind
  a UTF-8 byte-order mark ends output at the 64 KiB read that receives the NUL. A multiline (`-U`)
  match block that holds the NUL ends output the same way in both. bgrep still differs from `rg`
  for UTF-16 or `-E` decoded files; for `-A`/`-B`/`-C`, `--passthru` and `--json` after a
  read-buffer NUL; for `-U` with context, `--json`, `--passthru`, `-v` or `-m`; for walked files
  under `--mmap` with `-c`, `--count-matches`, `-l`, `--files-without-match`, `-q` or `-U`; and, in a file of 2 MiB or more, for a read-buffer NUL
  after a line longer than 64 KiB.
- Other legacy non-BOM encodings (`-E shift_jis`, etc.) are not implemented. Non-UTF-8 `.gitignore`
  lines are matched byte-tolerantly without exiting `2`, and non-UTF-8 directory entry names are
  handled as raw bytes and printed losslessly in human, `--heading` and `-U` output, with `--json`
  spelling them as base64 `bytes`.

### Config file

`BGREP_CONFIG_PATH` — or, when it is unset or empty, `RIPGREP_CONFIG_PATH` — names a ripgrep-style
config file: one argument per line, surrounding whitespace trimmed, blank lines and `#` comments
skipped, and an optional UTF-8 BOM accepted. Its arguments are prepended before the command line, so
a later CLI flag still wins, and `--no-config` skips the file entirely. An unreadable path prints a
diagnostic naming the variable and continues, matching `rg`.

### Regex engine and exit codes

Default is regex. Plain literals normally take the SIMD path; `-F` treats patterns literally.
Anchored literals (`^lit`, `lit$`, `^lit$`, `\Alit`, `lit\z`) scan newline-augmented needles via
SIMD probes (matching `rg`'s LF/EOF semantics, without matching before `\r\n`). `pkg/regex` uses
pinned UCD 16.0.0 tables and supports `\A`/`\z` text anchors, `\b`/`\B` word boundaries, lazy
quantifiers (`*?`, `+?`, `??`), inline flags `(?i)`/`(?-u)`/`(?m)`/`(?U)`, Unicode general
categories/scripts (`\p{...}`), and numbered/named capture groups for `-r`. Under `-P`, a bare
script name uses Unicode `Script_Extensions` (so `\p{Greek}` includes combining marks shared with
Greek, like PCRE2), while `\p{Script=Greek}` keeps the plain `Script` set.

The default engine rejects lookbehind, backreferences, positive lookahead, negative lookahead
longer than one symbol, `\Z`, `\y` and `\Y`. Unsupported syntax and patterns that exceed the
regex budget exit `2` and point at the problem.

Unknown flags print `bgrep: unrecognized flag '<flag>'` and exit `2`; unknown `-t`/`-T` file types
print `bgrep: unrecognized file type: <type>` and exit `2`. Otherwise `bgrep` exits `0` on match
(including `-q` when a match is found despite an earlier path error), `1` on no match, `2` on
usage, regex or I/O errors. On POSIX a closed output pipe normally ends bgrep with `SIGPIPE`; if
that signal is ignored it reports the error and exits `2`.

## Build notes

- **CPU target:** the default Linux x86-64 build requires an x86-64-v3 (AVX2) CPU; install the `linux-x64-baseline` build on older x86-64 machines.
- **Binary size:** the uncompressed `0.1.9` executables are 4.25 MiB on Linux x86-64 and 3.82 MiB on macOS arm64.

## Behavior notes

- **BOM auto-transcoding (`-E auto` default, `-E none` disables):** strips a UTF-8 BOM and
  transcodes UTF-16LE or UTF-16BE to UTF-8 before matching.
- **Binary detection:** files with a NUL in the first 64 KiB are skipped when walked, or report
  `binary file matches` on a match when named explicitly; `-a` disables NUL skipping. For NULs past
  64 KiB, see [known deviations](#known-deviations).
- **Reading and streaming:** searches read in 256 KiB chunks. Early-exit modes (`-q`, `-l`,
  `--files-without-match`, `-m1`) can start in 64 KiB blocks, and large files may switch to mapping
  or parallel reads.
- **Unicode:** `-w` uses Unicode word boundaries, and `-i` uses Unicode simple case folding.
  `(?-u)` and `--no-unicode` select ASCII behavior.
- **JSON:** `--json` emits NDJSON with `begin`, `match`, `context`, `end` and `summary` records,
  including optional replacements under `-r` and `binary_offset` on `end`; invalid UTF-8 spans are
  base64 `bytes`.
