#!/bin/sh
# tools/ci-select-app-tests.sh - map changed files to affected apps/* and pkg/* test suites.
#
#   tools/ci-select-app-tests.sh [OPTIONS] BASE [HEAD]
#   tools/ci-select-app-tests.sh --all [OPTIONS] [HEAD]
#   tools/ci-select-app-tests.sh --files-for SUITE_DIR [HEAD]
#
# Maps edits between the merge base of BASE and HEAD (default HEAD) to the owning workspace
# packages under `apps/*` (one directory level, matching `workspace.blood`) and `pkg/**`
# (recursive). Non-test, non-Markdown edits inside a package also expand to transitive reverse
# `deps` dependents (not `test_deps`); test-only edits select only the owning package.
#
# Fails closed (exit 2) when any selected package still present in HEAD has zero tracked test
# files (unless listed in `NO_TESTS_ALLOWED`), when a tracked manifest or selected/changed path
# contains unsupported bytes (outside `[A-Za-z0-9._/-]`), or on invalid arguments/manifests.
# Compiler- and stdlib-only changes select nothing by default so PRs stay fast; pass `--widen`
# to widen them to every suite, or `--all` to select every suite in HEAD (for manual/nightly
# runs). Prints nothing and exits 0 when no suite is selected.
#
# Options:
#   --os linux|macos|windows|any   Target host OS for reporting required non-system native libs
#                                  declared in `package.blood` (or transitive `deps`). Default: any.
#   --no-rdeps                     Select only directly touched packages; skip reverse `deps`.
#   --include-covered              Keep suites already executed in full by `compiler-tests`
#                                  (`pkg/tls`, `pkg/tls/*`, `pkg/http/tls`) or `ui-preview`
#                                  (`pkg/ui*` except `pkg/ui/terminal`) as `run` instead of
#                                  `covered` when the diff triggers those jobs.
#   --widen                        Select every apps/* and pkg/* suite when a non-Markdown file
#                                  under `compiler/` or `std/` changes.
#   --all                          Select every apps/* and pkg/* suite in HEAD (no diff).
#   --format suites|files          Output format (default: suites).
#                                  `suites` emits LC_ALL=C-sorted tab-separated rows:
#                                    <suite_dir>\t<test_file_count>\t<reason>\t<host_req>\t<status>
#                                  reason:   direct | rdep | widen | all
#                                  host_req: none | comma-separated sorted native library names
#                                  status:   run | covered | no-tests
#                                  `files` emits sorted `.blood` test paths for `status=run`.
#   --files-for SUITE_DIR          Emit sorted `.blood` test paths belonging to SUITE_DIR in HEAD.
#   -h, --help                     Print this help text and exit.
set -eu
LC_ALL=C; export LC_ALL

# Space-separated packages under apps/* or pkg/** that intentionally carry zero Blood test files.
# If test files are later added to one, it runs normally (`status=run`).
NO_TESTS_ALLOWED="pkg/bsqlite/oracle/acid"

usage() { awk 'NR == 1 { next } !/^#/ { exit } { sub(/^# ?/, ""); print }' "$0"; }
die() { printf 'tools/ci-select-app-tests.sh: %s\n' "$*" >&2; exit 2; }
warn() { printf 'tools/ci-select-app-tests.sh: warning: %s\n' "$*" >&2; }

no_tests_allowed() {
  for _allowed in $NO_TESTS_ALLOWED; do
    if [ "$1" = "$_allowed" ]; then return 0; fi
  done
  return 1
}

validate_relpath() {
  case $1 in
    ''|.|..|./*|../*|*/.|*/..|*/./*|*/../*|/*|*/|*//*|-*|*[!A-Za-z0-9._/-]*)
      return 1 ;;
    *) return 0 ;;
  esac
}

is_doc_file() {
  case $1 in
    *.[Mm][Dd]|*.[Mm][Dd]\") return 0 ;;
    *) return 1 ;;
  esac
}

target_os=any
rdeps=1
include_covered=0
widen=0
select_all=0
format=suites
files_for=""

while [ $# -gt 0 ]; do
  case $1 in
    -h|--help) usage; exit 0 ;;
    --os)
      [ $# -ge 2 ] || die "--os requires an argument"
      target_os=$2
      shift 2
      ;;
    --os=*)
      target_os=${1#--os=}
      shift
      ;;
    --no-rdeps) rdeps=0; shift ;;
    --include-covered) include_covered=1; shift ;;
    --widen) widen=1; shift ;;
    --all) select_all=1; shift ;;
    --format)
      [ $# -ge 2 ] || die "--format requires an argument"
      format=$2
      shift 2
      ;;
    --format=*)
      format=${1#--format=}
      shift
      ;;
    --files-for)
      [ $# -ge 2 ] || die "--files-for requires an argument"
      files_for=$2
      shift 2
      ;;
    --files-for=*)
      files_for=${1#--files-for=}
      shift
      ;;
    --) shift; break ;;
    -*) usage >&2; exit 2 ;;
    *) break ;;
  esac
done

case $target_os in
  any|linux|macos|windows) ;;
  *) die "invalid --os value: $target_os (expected any, linux, macos, or windows)" ;;
esac
case $format in
  suites|files) ;;
  *) die "invalid --format value: $format (expected suites or files)" ;;
esac
if [ -n "$files_for" ] && [ "$select_all" -eq 1 ]; then
  die "--files-for cannot be combined with --all"
fi

if [ "$(git rev-parse --is-inside-work-tree 2>/dev/null || printf false)" = true ]; then
  if [ -n "${GIT_DIR:-}" ]; then
    GIT_DIR=$(git rev-parse --absolute-git-dir)
    export GIT_DIR
  fi
  repo_root=$(git rev-parse --show-toplevel) || die "cannot determine git repository root"
  CDPATH='' cd -- "$repo_root" || die "cannot enter repository root $repo_root"
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/ci-select-app.XXXXXX")
cleanup() {
  trap '' HUP INT TERM
  trap - EXIT
  rm -rf "$tmp"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Fast path: emit sorted test files owned by a single suite in HEAD.
if [ -n "$files_for" ]; then
  [ $# -le 1 ] || die "too many arguments for --files-for"
  if [ $# -eq 1 ] && [ -z "$1" ]; then die "unknown head "; fi
  validate_relpath "$files_for" || die "invalid suite path: $files_for"
  case $files_for in
    apps/*/*) die "invalid app suite path (expected apps/<name>): $files_for" ;;
    apps/*|pkg/*) ;;
    *) die "suite path must be under apps/ or pkg/: $files_for" ;;
  esac
  head=$(git rev-parse --verify -q "${1:-HEAD}^{commit}") || die "unknown head ${1:-HEAD}"
  git -c core.quotePath=true ls-tree -r "$head" -- "$files_for" > "$tmp/ls"
  awk -F '\t' -v suite="$files_for" '
    function is_bad_path(p) {
      return p ~ /[^A-Za-z0-9._\/-]/ || p ~ /(^|\/)\.\.?(\/|$)/ || p ~ /\/\// || p ~ /^\// || p ~ /\/$/
    }
    {
      split($1, m, " ")
      if (m[2] != "blob" || m[1] == "120000") next
      p = $2
      if (p == suite "/package.blood") { has_manifest = 1; next }
      if (p ~ /^"?pkg\/.*\/package\.blood"?$/) {
        if (is_bad_path(p)) { bad_path = p; exit 3 }
        sub_dir = p
        sub(/\/package\.blood$/, "", sub_dir)
        if (index(sub_dir, suite "/") == 1) nested[sub_dir] = 1
        next
      }
      if (p ~ /\/(package|workspace)\.blood"?$/) next
      if (p ~ /(_tests|_test|_spec)\.blood"?$/ || p ~ /\/tests\.blood"?$/ || p ~ /\/tests\/.*\.blood"?$/) {
        if (is_bad_path(p)) { bad_path = p; exit 3 }
        tests[++nt] = p
      }
    }
    END {
      if (bad_path != "") {
        printf "tools/ci-select-app-tests.sh: refusing path with unsupported characters: %s\n", bad_path > "/dev/stderr"
        exit 2
      }
      if (!has_manifest) {
        printf "tools/ci-select-app-tests.sh: unknown suite (missing %s/package.blood): %s\n", suite, suite > "/dev/stderr"
        exit 2
      }
      for (i = 1; i <= nt; i++) {
        p = tests[i]
        owned = 1
        cur = p
        sub(/\/[^\/]+$/, "", cur)
        while (length(cur) > length(suite)) {
          if (cur in nested) { owned = 0; break }
          if (!sub(/\/[^\/]+$/, "", cur)) break
        }
        if (owned) print p
      }
    }
  ' "$tmp/ls" > "$tmp/suite_files.raw"
  sort -u "$tmp/suite_files.raw" > "$tmp/suite_files"
  if [ ! -s "$tmp/suite_files" ]; then
    if no_tests_allowed "$files_for"; then
      exit 0
    fi
    die "expected test suite '$files_for' selected 0 test files"
  fi
  cat "$tmp/suite_files"
  exit 0
fi

# Resolve BASE/HEAD (or HEAD only for --all).
base=""
from=""
if [ "$select_all" -eq 1 ]; then
  [ $# -le 1 ] || die "too many arguments for --all"
  if [ $# -eq 1 ] && [ -z "$1" ]; then die "unknown head "; fi
  head=$(git rev-parse --verify -q "${1:-HEAD}^{commit}") || die "unknown head ${1:-HEAD}"
  : > "$tmp/all_changed"
else
  [ $# -ge 1 ] && [ -n "$1" ] || { usage >&2; exit 2; }
  [ $# -le 2 ] || die "too many arguments"
  if [ $# -eq 2 ] && [ -z "$2" ]; then die "unknown head "; fi
  base=$(git rev-parse --verify -q "$1^{commit}") || die "unknown base $1 (fetch it first)"
  head=$(git rev-parse --verify -q "${2:-HEAD}^{commit}") || die "unknown head ${2:-HEAD}"
  if from=$(git merge-base "$base" "$head" 2>/dev/null); then
    :
  elif git cat-file commit "$head" | sed -n '/^$/q; s/^parent //p' | grep -qx "$base"; then
    from=$base
  else
    warn "no merge base of $base and $head; comparing trees"
    from=$base
  fi
  git -c core.quotePath=true diff --name-only --no-renames "$from" "$head" > "$tmp/all_changed"
fi

# Filter changed files for apps/, pkg/, and (when --widen) compiler/, std/.
: > "$tmp/scoped_changed"
widen_hit=0
ui_preview_runs=0
tls_covered_pkg=0
tls_covered_http=0
if [ "$select_all" -eq 0 ]; then
  while IFS= read -r f; do
    [ -n "$f" ] || continue
    case $f in
      apps/*|pkg/*|\"apps/*|\"pkg/*)
        if is_doc_file "$f"; then continue; fi
        validate_relpath "$f" || die "refusing path with unsupported characters: $f"
        printf '%s\n' "$f" >> "$tmp/scoped_changed"
        case $f in
          pkg/ui/*) ui_preview_runs=1 ;;
          pkg/tls/*.blood) tls_covered_pkg=1 ;;
          pkg/http/tls/*.blood) tls_covered_http=1 ;;
        esac
        ;;
      compiler/*|std/*|\"compiler/*|\"std/*)
        if [ "$widen" -eq 1 ] && ! is_doc_file "$f"; then
          widen_hit=1
        fi
        ;;
    esac
  done < "$tmp/all_changed"
  if [ ! -s "$tmp/scoped_changed" ] && [ "$widen_hit" -eq 0 ]; then
    exit 0
  fi
fi

# Enumerate workspace packages (apps/*, pkg/**) and their tracked test files at HEAD.
git -c core.quotePath=true ls-tree -r "$head" -- apps pkg > "$tmp/ls_tree"
awk -F '\t' -v out_pkgs="$tmp/pkgs" -v out_manifests="$tmp/manifests" -v out_tests="$tmp/tests" '
  function is_bad_path(p) {
    return p ~ /[^A-Za-z0-9._\/-]/ || p ~ /(^|\/)\.\.?(\/|$)/ || p ~ /\/\// || p ~ /^\// || p ~ /\/$/
  }
  {
    split($1, m, " ")
    if (m[2] != "blob" || m[1] == "120000") next
    p = $2
    if (p ~ /^"?apps\/[^\/]+\/package\.blood"?$/ || p ~ /^"?pkg\/.*\/package\.blood"?$/) {
      if (is_bad_path(p)) { bad_path = p; exit 3 }
      d = p
      sub(/\/package\.blood$/, "", d)
      print d > out_pkgs
      print p > out_manifests
      next
    }
    if (p ~ /\/(package|workspace)\.blood"?$/) next
    if (p ~ /(_tests|_test|_spec)\.blood"?$/ || p ~ /\/tests\.blood"?$/ || p ~ /\/tests\/.*\.blood"?$/) {
      if (is_bad_path(p)) { bad_path = p; exit 3 }
      print p > out_tests
    }
  }
  END {
    if (bad_path != "") {
      printf "tools/ci-select-app-tests.sh: refusing path with unsupported characters: %s\n", bad_path > "/dev/stderr"
      exit 2
    }
  }
' "$tmp/ls_tree"
: >> "$tmp/pkgs"
: >> "$tmp/manifests"
: >> "$tmp/tests"
sort -u "$tmp/pkgs" -o "$tmp/pkgs"
sort -u "$tmp/manifests" -o "$tmp/manifests"
sort -u "$tmp/tests" -o "$tmp/tests"

if [ ! -s "$tmp/pkgs" ]; then
  exit 0
fi

# Extract and parse all package.blood manifests at HEAD to build name, deps, and ffi.libs tables.
mkdir -p "$tmp/m"
xargs -n 200 sh -c 'h=$1; d=$2; t=$3; shift 3; git archive --format=tar "$h" -o "$t" -- "$@" && tar -xf "$t" -C "$d"' _ "$head" "$tmp/m" "$tmp/batch.tar" < "$tmp/manifests" || exit 2

cat > "$tmp/parse_manifests.awk" <<'AWK'
function fail(msg) {
  printf "tools/ci-select-app-tests.sh: %s: %s\n", cur_file, msg > "/dev/stderr"
  bad = 1
  exit 2
}
function is_word_start(c) { return c ~ /[A-Za-z_]/ }
function is_word(c) { return c ~ /[A-Za-z0-9_]/ }
function finish_file() {
  if (cur_file == "") return
  if (in_block_comment) fail("unterminated block comment")
  if (depth != 0) fail("unbalanced delimiters in manifest")
  if (pkg_name == "") fail("missing Package name")
  printf "P\t%s\t%s\n", cur_dir, pkg_name
}
function emit(kind, tok) {
  if (depth == 1 && kind == "punct" && tok == ":" && p1_kind == "word" && p1 != "ffi") {
    want_ffi = 0
  }
  if (in_ffi && kind == "punct" && tok == ":" && p1_kind == "word" && p1 != "common" && p1 != "linux" && p1 != "macos" && p1 != "windows") {
    want_link_os = ""
  }

  if (in_dep && depth == dep_depth && dep_src_state > 0) {
    if (dep_src_state == 3) {
      if (kind == "punct" && tok == ".") { dep_src_state = 2 }
      else { dep_ext = 1; dep_src_state = 0 }
    } else {
      if (kind == "word" && tok == "Workspace") { dep_ext = 0 }
      else { dep_ext = 1 }
      dep_src_state = 0
    }
  } else if (in_dep && depth == dep_depth && p2_kind == "word" && p1_kind == "punct" && p1 == ":") {
    if (p2 == "name" && kind == "str" && dep_name == "") {
      dep_name = tok
    } else if (p2 == "source") {
      if (kind == "punct" && tok == ".") { dep_src_state = 2 }
      else if (kind == "word" && tok == "DepSource") { dep_src_state = 3 }
      else { dep_ext = 1 }
    }
  } else if (in_pkg && depth == 1 && p2_kind == "word" && p1_kind == "punct" && p1 == ":") {
    if (p2 == "name" && kind == "str" && pkg_name == "") {
      pkg_name = tok
    } else if (p2 == "deps" && kind == "punct" && tok == "[") {
      want_deps = 1
    } else if (p2 == "ffi") {
      want_ffi = 1
    }
  } else if (in_ffi && link_os == "" && p2_kind == "word" && p1_kind == "punct" && p1 == ":") {
    if (p2 == "common" || p2 == "linux" || p2 == "macos" || p2 == "windows") {
      want_link_os = p2
    }
  } else if (link_os != "" && depth == link_depth && p2_kind == "word" && p1_kind == "punct" && p1 == ":") {
    if (p2 == "libs" && kind == "punct" && tok == "[") {
      want_libs = 1
    }
  }

  if (in_libs && depth == libs_depth && kind == "str") {
    if (tok !~ /^optional=/) {
      if (tok == "" || tok ~ /^-/ || tok ~ /[^A-Za-z0-9._+-]/) {
        fail("unsupported ffi library name: " tok)
      }
      printf "L\t%s\t%s\t%s\n", cur_dir, link_os, tok
    }
  }

  if (kind == "punct" && (tok == "{" || tok == "[" || tok == "(")) {
    depth++
    if (tok == "{") {
      if (depth == 1 && p1_kind == "word" && p1 == "Package") {
        in_pkg = 1
      } else if (in_deps && depth == deps_depth + 1 && !in_dep) {
        in_dep = 1; dep_depth = depth; dep_name = ""; dep_ext = 0; dep_src_state = 0
      } else if (want_ffi) {
        in_ffi = 1; ffi_depth = depth; want_ffi = 0
      } else if (want_link_os != "") {
        link_os = want_link_os; link_depth = depth; want_link_os = ""
      }
    } else if (tok == "[") {
      if (want_deps) { in_deps = 1; deps_depth = depth; want_deps = 0 }
      else if (want_libs) { in_libs = 1; libs_depth = depth; want_libs = 0 }
    }
  } else if (kind == "punct" && (tok == "}" || tok == "]" || tok == ")")) {
    if (in_dep && depth == dep_depth) {
      if (dep_name != "" && !dep_ext) {
        printf "D\t%s\t%s\n", cur_dir, dep_name
      }
      in_dep = 0
    }
    if (in_deps && depth == deps_depth) in_deps = 0
    if (in_libs && depth == libs_depth) in_libs = 0
    if (link_os != "" && depth == link_depth) link_os = ""
    if (in_ffi && depth == ffi_depth) in_ffi = 0
    if (in_pkg && depth == 1) in_pkg = 0
    depth--
    if (depth < 0) fail("unbalanced closing delimiter")
  }

  if (depth == 1 && want_ffi && kind == "punct" && (tok == "," || tok == "}")) {
    want_ffi = 0
  }
  if (in_ffi && want_link_os != "" && kind == "punct" && (tok == "," || tok == "}")) {
    want_link_os = ""
  }

  p2_kind = p1_kind; p2 = p1
  p1_kind = kind; p1 = tok
}
BEGIN { bad = 0; cur_file = "" }
FNR == 1 {
  finish_file()
  cur_file = FILENAME
  cur_dir = FILENAME
  sub(/\/package\.blood$/, "", cur_dir)
  depth = 0; in_block_comment = 0; in_pkg = 0; pkg_name = ""
  want_deps = 0; in_deps = 0; deps_depth = 0
  in_dep = 0; dep_depth = 0; dep_name = ""; dep_ext = 0; dep_src_state = 0
  want_ffi = 0; in_ffi = 0; ffi_depth = 0
  want_link_os = ""; link_os = ""; link_depth = 0
  want_libs = 0; in_libs = 0; libs_depth = 0
  p1_kind = ""; p1 = ""; p2_kind = ""; p2 = ""
}
{
  line = $0
  n = length(line)
  i = 1
  while (i <= n) {
    c = substr(line, i, 1)
    d = (i < n) ? substr(line, i + 1, 1) : ""
    if (in_block_comment) {
      if (c == "*" && d == "/") { in_block_comment = 0; i += 2; continue }
      i++; continue
    }
    if (c == "/" && d == "/") break
    if (c == "/" && d == "*") { in_block_comment = 1; i += 2; continue }
    if (c == " " || c == "\t" || c == "\r") { i++; continue }
    if (c == "\"") {
      i++
      s = ""
      closed = 0
      while (i <= n) {
        sc = substr(line, i, 1)
        if (sc == "\\") {
          if (i < n) s = s substr(line, i + 1, 1)
          i += 2
          continue
        }
        if (sc == "\"") { closed = 1; i++; break }
        s = s sc
        i++
      }
      if (!closed) fail("unterminated string literal")
      emit("str", s)
      continue
    }
    if (is_word_start(c)) {
      j = i + 1
      while (j <= n && is_word(substr(line, j, 1))) j++
      emit("word", substr(line, i, j - i))
      i = j
      continue
    }
    if (index("{}[]():,.", c) > 0) {
      emit("punct", c)
    }
    i++
  }
}
END {
  if (bad) exit 2
  finish_file()
  if (bad) exit 2
}
AWK

(CDPATH='' cd -- "$tmp/m" && xargs awk -f "$tmp/parse_manifests.awk") < "$tmp/manifests" > "$tmp/graph" || exit 2

# Compute affected suites, reverse deps, host_req libs, test file counts, and output.
cat > "$tmp/select.awk" <<'AWK'
function is_test(p) {
  if (p ~ /\/(package|workspace)\.blood$/) return 0
  return (p ~ /(_tests|_test|_spec)\.blood$/ || p ~ /\/tests\.blood$/ || p ~ /\/tests\/.*\.blood$/)
}
function is_system_lib(os, lib) {
  if (os == "linux") {
    return (lib == "c" || lib == "m" || lib == "dl" || lib == "rt" || lib == "pthread" || lib == "gcc_s" || lib == "util" || lib == "resolv")
  }
  if (os == "macos") {
    return (lib == "System" || lib == "c" || lib == "m" || lib == "pthread" || lib == "objc")
  }
  if (os == "windows") {
    return (lib == "kernel32" || lib == "user32" || lib == "gdi32" || lib == "shell32" || lib == "ole32" || lib == "oleaut32" || lib == "uuid" || lib == "advapi32" || lib == "ws2_32" || lib == "bcrypt" || lib == "ntdll" || lib == "d3d12" || lib == "dxgi" || lib == "dwrite" || lib == "dcomp" || lib == "dwmapi" || lib == "imm32" || lib == "dxguid" || lib == "secur32" || lib == "crypt32")
  }
  return 0
}
function lib_applies(os, link_os) {
  if (os == "any") return 0
  return (link_os == "common" || link_os == os)
}
function owner_of(p,   cur) {
  cur = p
  while (sub(/\/[^\/]+$/, "", cur)) {
    if (cur in is_pkg) return cur
  }
  return ""
}
function is_covered(d) {
  if (include_covered || select_all) return 0
  if (tls_covered_pkg && (d == "pkg/tls" || index(d, "pkg/tls/") == 1)) return 1
  if (tls_covered_http && (d == "pkg/http/tls" || index(d, "pkg/http/tls/") == 1)) return 1
  if (ui_preview_runs && (d == "pkg/ui" || index(d, "pkg/ui/") == 1) && d != "pkg/ui/terminal" && index(d, "pkg/ui/terminal/") != 1) return 1
  return 0
}
function add_lib(d, lib) {
  if (!((d SUBSEP lib) in has_lib)) {
    has_lib[d SUBSEP lib] = 1
    pkg_libs[d] = (pkg_libs[d] == "" ? lib : pkg_libs[d] "\n" lib)
    return 1
  }
  return 0
}
BEGIN {
  FS = "\t"
  bad = 0
  na = split(no_tests_allowed_list, aa, " ")
  for (i = 1; i <= na; i++) {
    if (aa[i] != "") no_tests_ok[aa[i]] = 1
  }
}
FILENAME == f_pkgs {
  if ($0 == "") next
  is_pkg[$0] = 1
  pkgs[++np] = $0
  test_count[$0] = 0
  next
}
FILENAME == f_tests {
  if ($0 == "") next
  o = owner_of($0)
  if (o != "") {
    test_count[o]++
    all_tests[++nt] = $0
    test_owner[nt] = o
  }
  next
}
FILENAME == f_graph {
  if ($1 == "P") {
    if ($3 in dir_of) {
      printf "tools/ci-select-app-tests.sh: duplicate package name \047%s\047 in %s and %s\n", $3, dir_of[$3], $2 > "/dev/stderr"
      bad = 1
      exit 2
    }
    dir_of[$3] = $2
  } else if ($1 == "D") {
    dep_cnt[$2]++
    dep_raw[$2 SUBSEP dep_cnt[$2]] = $3
  } else if ($1 == "L") {
    if (lib_applies(target_os, $3) && !is_system_lib(target_os, $4)) {
      add_lib($2, $4)
    }
  }
  next
}
FILENAME == f_changed {
  if ($0 == "") next
  o = owner_of($0)
  if (o == "") next
  if (!(o in reason)) reason[o] = "direct"
  if (!is_test($0)) api_changed[o] = 1
  next
}
END {
  if (bad) exit 2
  # Resolve dep/rdep edges and propagate required native libs along deps.
  for (i = 1; i <= np; i++) {
    d = pkgs[i]
    for (k = 1; k <= dep_cnt[d]; k++) {
      dn = dep_raw[d SUBSEP k]
      if (dn in dir_of) {
        dd = dir_of[dn]
        if (dd != d) {
          edge_cnt[d]++
          edge_to[d SUBSEP edge_cnt[d]] = dd
          rdep_cnt[dd]++
          rdep_to[dd SUBSEP rdep_cnt[dd]] = d
        }
      }
    }
  }
  if (target_os != "any") {
    changed_flag = 1
    while (changed_flag) {
      changed_flag = 0
      for (i = 1; i <= np; i++) {
        d = pkgs[i]
        for (k = 1; k <= edge_cnt[d]; k++) {
          dd = edge_to[d SUBSEP k]
          if (pkg_libs[dd] != "") {
            nl = split(pkg_libs[dd], la, "\n")
            for (j = 1; j <= nl; j++) {
              if (add_lib(d, la[j])) changed_flag = 1
            }
          }
        }
      }
    }
  }

  # Expand selection.
  if (select_all) {
    for (i = 1; i <= np; i++) reason[pkgs[i]] = "all"
  } else {
    if (rdeps) {
      qh = 1; qt = 0
      for (d in api_changed) {
        q[++qt] = d
        seen_r[d] = 1
      }
      while (qh <= qt) {
        cur = q[qh++]
        for (k = 1; k <= rdep_cnt[cur]; k++) {
          nxt = rdep_to[cur SUBSEP k]
          if (!(nxt in seen_r)) {
            seen_r[nxt] = 1
            q[++qt] = nxt
            if (!(nxt in reason)) reason[nxt] = "rdep"
          }
        }
      }
    }
    if (widen_hit) {
      for (i = 1; i <= np; i++) {
        d = pkgs[i]
        if (!(d in reason)) reason[d] = "widen"
      }
    }
  }

  # Verify every selected package has test files (fail closed unless allowlisted) and emit.
  missing_cnt = 0
  for (i = 1; i <= np; i++) {
    d = pkgs[i]
    if (!(d in reason)) continue
    c = test_count[d] + 0
    if (c == 0) {
      if (d in no_tests_ok) {
        st = "no-tests"
      } else {
        printf "tools/ci-select-app-tests.sh: expected test suite \047%s\047 selected 0 test files\n", d > "/dev/stderr"
        missing_cnt++
        continue
      }
    } else if (is_covered(d)) {
      st = "covered"
    } else {
      st = "run"
      run_suite[d] = 1
    }
    if (format == "suites") {
      req = "none"
      if (pkg_libs[d] != "") {
        nl = split(pkg_libs[d], la, "\n")
        for (a = 1; a <= nl; a++) {
          for (b = a + 1; b <= nl; b++) {
            if (la[b] < la[a]) { t = la[a]; la[a] = la[b]; la[b] = t }
          }
        }
        req = la[1]
        for (a = 2; a <= nl; a++) req = req "," la[a]
      }
      printf "%s\t%d\t%s\t%s\t%s\n", d, c, reason[d], req, st
    }
  }
  if (missing_cnt > 0) exit 2
  if (format == "files") {
    for (i = 1; i <= nt; i++) {
      if (test_owner[i] in run_suite) print all_tests[i]
    }
  }
}
AWK

awk \
  -v f_pkgs="$tmp/pkgs" \
  -v f_tests="$tmp/tests" \
  -v f_graph="$tmp/graph" \
  -v f_changed="$tmp/scoped_changed" \
  -v no_tests_allowed_list="$NO_TESTS_ALLOWED" \
  -v target_os="$target_os" \
  -v rdeps="$rdeps" \
  -v include_covered="$include_covered" \
  -v select_all="$select_all" \
  -v widen_hit="$widen_hit" \
  -v ui_preview_runs="$ui_preview_runs" \
  -v tls_covered_pkg="$tls_covered_pkg" \
  -v tls_covered_http="$tls_covered_http" \
  -v format="$format" \
  -f "$tmp/select.awk" \
  "$tmp/pkgs" "$tmp/tests" "$tmp/graph" "$tmp/scoped_changed" > "$tmp/out"

cat "$tmp/out"
