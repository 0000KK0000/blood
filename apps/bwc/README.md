# `bwc`

A streaming `wc` in pure Blood: newlines, words, bytes, UTF-8 characters and the longest display
line, from 256 KiB reads over SIMD fast paths (`0` `unsafe`, no C files). It
follows GNU `wc` except where [Compatibility with GNU `wc`](#compatibility-with-gnu-wc) lists a
difference.

## Run

`bwc` has no release archives yet. Build it from a checkout of this repository with
`blood build bwc.main -o bwc`, then:

```sh
bwc [OPTION]... [FILE]...
```

## Options

| Flag | Description |
|---|---|
| `-l`, `--lines` | Count newlines |
| `-w`, `--words` | Count whitespace-separated words |
| `-c`, `--bytes` | Count bytes |
| `-m`, `--chars` | Count UTF-8 characters |
| `-L`, `--max-line-length` | Longest display line |
| `-h`, `--help` / `-V`, `--version` | Help and version |

The default is `-l -w -c`. With no `FILE`, or for `-` before `--`, standard input is read; `-- -`
reads a literal file named `-`. Multiple files are followed by a `total` row.

## How it counts

- **Streaming, one pass.** Counts survive chunk boundaries: an open word, the current column, and a
  half-decoded scalar. A block-wide count loads one 64-byte vector and reads its lanes as bitmasks;
  invalid UTF-8 blocks fall back to a scalar walker that re-syncs on the next byte, so a truncated
  lead never swallows the byte after it. An encoding error is no character and no column, but `-w`
  counts it as a word byte, as GNU `wc` does.
- **`-c` on a regular file never reads it.** The size comes from `fstat` (verified via `fstatfs`
  on Linux when `st_blocks` is zero so pseudo-filesystems are still read), and a seekable standard
  input is seeked to its end so the answer still consumes the stream. `-m` (alone or with `-c`) in
  the single-byte locale is the byte count and takes the same `fstat` shortcut.
- **Large regular files use parallel striped `read_at` reads, not `mmap`.** On non-Windows
  systems, regular file operands of at least 8 MiB whose `fstat` size holds are split into up to
  four contiguous stripes (clamped to the worker pool width) when counting UTF-8 characters
  (`-m`, `-lm`, `-cm`, `-lcm`) or lines (`-l`, `-lc`). Each stripe scans its slice in 512 KiB
  positioned reads (`read_at` / `pread`) without moving the file offset. Every UTF-8 character
  belongs to the stripe containing its lead byte: an open sequence at a stripe boundary reads ahead
  up to its remaining continuation bytes (up to three for standard UTF-8, or up to five on Linux for
  glibc's 5- and 6-byte extended sequences, clamped to EOF) and stops at the first non-continuation
  byte, while the next stripe starts fresh and skips those leading continuations as stray bytes, so
  bytes and newlines are never double-counted. Any short read (such as concurrent truncation) or
  `Errno` falls back cleanly to the sequential 256 KiB streaming loop from byte zero. Runs
  requesting `-w` or `-L` (or other non-additive flag sets) on non-Windows regular files of at
  least 8 MiB also scan concurrently when `cpus > 1`, `Tasks.width() > 1`, and `plan_newline_cuts`
  places verified `'\n'`-aligned interior cuts (`count_stripes_nl_cuts` / `count_stripes_nl`),
  falling back sequentially if any cut fails or `fstat` changes. Standard input, Windows, files
  under 8 MiB, and single-worker runs stream sequentially through one 256 KiB buffer.
- **The locale decides what a character is.** `LC_ALL`, then `LC_CTYPE`, then `LANG`; an explicit
  `.UTF-8`/`.utf8` codeset means UTF-8, and anything else — including unset, `C` or `POSIX` — means
  the single-byte locale, where every byte is a character and only printable ASCII has width.
- **Print width is settled before reading,** from the total size of the regular inputs and raised to
  seven when any input is not a regular file, exactly as GNU `wc` right-aligns its columns.

## Compatibility with GNU `wc`

Counts and exit status are checked against GNU `wc` 9.12 over ASCII, CRLF, tab-indented,
unterminated, multi-megabyte and mixed-script UTF-8 input, in `C`, `C.UTF-8` and `en_US.UTF-8`,
and across every chunk boundary. A word is a run of bytes or scalars that are not white space, which
is what GNU `wc` 9.5 and later count: under `LC_ALL=C` a high byte, a C0 control, NUL or DEL words,
and U+2028/U+2029 separate words. These differences remain:

- **`-- -`** reads a file literally named `-`; GNU `wc` reads standard input. Write `-` for stdin.
- **Unassigned codepoints** use the UAX #11 default width: one column for U+0378 and two in
  default-wide ideographic ranges. GNU `wc` with glibc gives them no columns because `iswprint`
  rejects them. This affects `-L`.
- **Options:** GNU's `--files0-from`, `--total` and `--debug` are rejected as invalid flags;
  see [Options](#options) for what is accepted.
- **`POSIXLY_CORRECT`** is ignored: in UTF-8 word counts, U+00A0, U+2007, U+202F and U+2060
  always separate words, as in GNU `wc`'s default behavior.
