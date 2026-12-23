#!/bin/sh
# tools/ci-select-app-tests-test.sh - deterministic unit tests for tools/ci-select-app-tests.sh.
#
#   sh tools/ci-select-app-tests-test.sh
set -eu
LC_ALL=C; export LC_ALL
GIT_CONFIG_NOSYSTEM=1; export GIT_CONFIG_NOSYSTEM
GIT_CONFIG_GLOBAL=/dev/null; export GIT_CONFIG_GLOBAL
unset CDPATH GIT_CONFIG GIT_CONFIG_SYSTEM GIT_CONFIG_PARAMETERS GIT_CONFIG_COUNT \
  GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR GIT_SHALLOW_FILE \
  GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_TEMPLATE_DIR

repo=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
script=$repo/tools/ci-select-app-tests.sh
test_sh=${CI_SELECT_SH:-sh}

tmp=$(mktemp -d "${TMPDIR:-/tmp}/ci-select-app-tests-test.XXXXXX")
cleanup() { rm -rf "$tmp" || :; }
trap cleanup EXIT
trap 'cleanup; trap - HUP EXIT; kill -HUP $$' HUP
trap 'cleanup; trap - INT EXIT; kill -INT $$' INT
trap 'cleanup; trap - TERM EXIT; kill -TERM $$' TERM

pass=0
fail=0
out=$tmp/out
err=$tmp/err
want=$tmp/want

init_repo() {
  d=$tmp/$1
  rm -rf "$d"
  mkdir -p "$d"
  git -C "$d" init --quiet --template= -b main
  git -C "$d" config user.name "Test User"
  git -C "$d" config user.email "test@example.com"
  git -C "$d" config commit.gpgsign false
  git -C "$d" config core.autocrlf false
}

put_file() {
  d=$tmp/$1; p=$2; body=$3
  mkdir -p "$d/$(dirname -- "$p")"
  printf '%s\n' "$body" > "$d/$p"
}

commit_all() {
  git -C "$tmp/$1" add -A
  git -C "$tmp/$1" commit --quiet --no-gpg-sign -m "$2"
  git -C "$tmp/$1" rev-parse HEAD
}

ok() { pass=$((pass + 1)); printf 'ok   %s\n' "$1"; }
ko() { fail=$((fail + 1)); printf 'FAIL %s: %s\n' "$1" "$2" >&2; }

check_cmd() {
  d=$tmp/$1; label=$2; want_rc=$3; shift 3
  cat > "$want"
  rc=0
  (CDPATH='' cd -- "$d" && "$test_sh" "$script" "$@") > "$out" 2> "$err" || rc=$?
  if [ "$rc" -ne "$want_rc" ]; then
    ko "$label" "exit $rc, want $want_rc"
    sed 's/^/  err: /' "$err" >&2
    return 0
  fi
  if ! diff -u "$want" "$out" > "$tmp/diff"; then
    ko "$label" "stdout mismatch"
    sed 's/^/  /' "$tmp/diff" >&2
    return 0
  fi
  ok "$label"
}

check_fail() {
  d=$tmp/$1; label=$2; want_err=$3; shift 3
  rc=0
  (CDPATH='' cd -- "$d" && "$test_sh" "$script" "$@") > "$out" 2> "$err" || rc=$?
  if [ "$rc" -ne 2 ]; then
    ko "$label" "exit $rc, want 2"
    sed 's/^/  err: /' "$err" >&2
    return 0
  fi
  if ! grep -Fq -- "$want_err" "$err"; then
    ko "$label" "stderr missing '$want_err'"
    sed 's/^/  err: /' "$err" >&2
    return 0
  fi
  ok "$label"
}

# Build a shared fixture repo with apps, nested pkgs, deps, test_deps, external deps, covered pkgs, and FFI libs.
init_repo r
put_file r apps/README.md "# apps"
put_file r pkg/README.md "# pkg"
put_file r compiler/main.blood "fn main() {}"
put_file r compiler/README.md "# compiler"
put_file r std/vec.blood "pub struct Vec {}"

put_file r pkg/core/package.blood 'Package { name: "core" }'
put_file r pkg/core/lib.blood "pub fn x() -> u32 { 1 }"
put_file r pkg/core/core_tests.blood 'test "a" {}'
put_file r pkg/core/tests/helper.blood "fn h() {}"
put_file r pkg/core/tests/workspace.blood "// ignored manifest data"

put_file r pkg/mid/package.blood 'Package { name: "mid", deps: [Dep { name: "core" }] }'
put_file r pkg/mid/lib.blood "pub fn y() -> u32 { 2 }"
put_file r pkg/mid/mid_spec.blood 'test "b" {}'
put_file r pkg/mid/mid_test.blood 'test "b2" {}'
put_file r pkg/mid/notests.blood "fn n() {}"

put_file r pkg/ws_user/package.blood 'Package { name: "ws_user", deps: [Dep { name: "core", source: .Workspace }] }'
put_file r pkg/ws_user/tests.blood 'test "w" {}'

put_file r pkg/ext_user/package.blood 'Package { name: "ext_user", deps: [Dep { name: "core", source: .Registry }, Dep { name: "mid", source: DepSource.Git }] }'
put_file r pkg/ext_user/ext_tests.blood 'test "e" {}'

put_file r pkg/testonly_user/package.blood 'Package { name: "testonly_user", test_deps: [Dep { name: "core" }] }'
put_file r pkg/testonly_user/u_tests.blood 'test "u" {}'

put_file r apps/app1/package.blood 'Package { name: "app1", deps: [Dep { name: "mid" }], ffi: Ffi {} }'
put_file r apps/app1/main.blood "fn main() {}"
put_file r apps/app1/README.md "# app1"
put_file r apps/app1/testdata/in.txt "hello"
put_file r apps/app1/testdata/package.blood 'Package { name: "fixture_not_a_member" }'
put_file r apps/app1/app1_tests.blood 'test "a1" {}'
put_file r apps/app1/tests/sub/deep.blood 'test "a2" {}'
put_file r apps/app1/tests/package.blood "// ignored manifest data"
put_file r apps/app1/tests/workspace.blood "// ignored manifest data"

put_file r pkg/tls/package.blood 'Package { name: "tls", batches: [Batch { name: "t", include: ["pkg/tls/*.blood"] }] }'
put_file r pkg/tls/tls.blood "pub fn t() {}"
put_file r pkg/tls/cert.pem "PEM"
put_file r pkg/tls/tls_tests.blood 'test "t" {}'

put_file r pkg/tls/io/package.blood 'Package { name: "tls.io", deps: [Dep { name: "tls" }] }'
put_file r pkg/tls/io/io_tests.blood 'test "ti" {}'

put_file r pkg/http/package.blood 'Package { name: "http", deps: [Dep { name: "tls" }] }'
put_file r pkg/http/h1.blood "pub fn h1() {}"
put_file r pkg/http/http_tests.blood 'test "h" {}'

put_file r pkg/http/tls/package.blood 'Package { name: "http.tls", deps: [Dep { name: "http" }] }'
put_file r pkg/http/tls/conn.blood "pub fn c() {}"
put_file r pkg/http/tls/ht_tests.blood 'test "ht" {}'

put_file r pkg/quic/package.blood 'Package {
  name: "quic"
  ffi: Ffi {
    linux: Link { libs: ["ssl", "ngtcp2", "crypto", "optional=foo", "m"] }
    macos: Link { libs: ["ssl", "ngtcp2", "crypto"] }
  }
}'
put_file r pkg/quic/conn.blood "pub fn q() {}"
put_file r pkg/quic/q_tests.blood 'test "q" {}'

put_file r pkg/http/h3/package.blood 'Package { name: "http.h3", deps: [Dep { name: "http" }, Dep { name: "quic" }] }'
put_file r pkg/http/h3/h3.blood "pub fn h3() {}"
put_file r pkg/http/h3/h3_tests.blood 'test "h3" {}'

put_file r pkg/bls/package.blood 'Package { name: "bls", ffi: Ffi { common: Link { libs: ["blst"] } } }'
put_file r pkg/bls/bls_tests.blood 'test "bl" {}'

put_file r pkg/cblas/package.blood 'Package { name: "cblas", ffi: Ffi { linux: Link { libs: ["openblas"] }, macos: Link { frameworks: ["Accelerate"] } } }'
put_file r pkg/cblas/c_tests.blood 'test "cb" {}'

put_file r pkg/abi/package.blood 'Package { name: "abi" }'
put_file r pkg/abi/a.blood "pub fn a() {}"
put_file r pkg/abi/a_tests.blood 'test "a" {}'

put_file r pkg/ui/tokens/package.blood 'Package { name: "ui.tokens" }'
put_file r pkg/ui/tokens/t.blood "pub fn tk() {}"
put_file r pkg/ui/tokens/t_tests.blood 'test "tk" {}'

put_file r pkg/ui/package.blood 'Package {
  name: "ui"
  deps: [Dep { name: "abi" }, Dep { name: "ui.tokens" }]
  ffi: .Some { value: Ffi { linux: Link { libs: ["m", "optional=wayland-client"] } } }
}'
put_file r pkg/ui/u_tests.blood 'test "ui" {}'

put_file r pkg/ui/terminal/package.blood 'Package {
  name: "ui.terminal"
  deps: [Dep { name: "ui.tokens" }]
  ffi: Ffi { linux: Link { libs: ["rt", "pthread"] } }
}'
put_file r pkg/ui/terminal/term_tests.blood 'test "ut" {}'

put_file r pkg/noneffi/package.blood 'Package {
  name: "noneffi"
  ffi: .None
  meta: Meta { linux: Link { libs: ["should_not_leak"] } }
}'
put_file r pkg/noneffi/n.blood "pub fn n() {}"
put_file r pkg/noneffi/n_tests.blood 'test "n" {}'

put_file r pkg/bsqlite/oracle/acid/package.blood 'Package { name: "bsqlite.acid" }'
put_file r pkg/bsqlite/oracle/acid/main.blood "fn main() {}"

put_file r apps/doomed/package.blood 'Package { name: "doomed" }'
put_file r apps/doomed/doomed_tests.blood 'test "d" {}'

base=$(commit_all r "base")

make_branch() {
  git -C "$tmp/r" checkout -q -B "b_$1" "$base"
}

# 1. Empty diff.
check_cmd r "empty diff" 0 "$base" "$base" </dev/null

# 2-4. Compiler/std changes: default vs --widen vs doc-only.
make_branch comp
put_file r compiler/main.blood "fn main() { let _ = 1 }"
c_comp=$(commit_all r "comp")
check_cmd r "compiler edit skipped by default" 0 "$base" "$c_comp" </dev/null
rc=0
(CDPATH='' cd -- "$tmp/r" && "$test_sh" "$script" --widen "$base" "$c_comp") > "$out" 2> "$err" || rc=$?
if [ "$rc" -eq 0 ] && [ "$(wc -l < "$out" | tr -d ' ')" -eq 21 ] && grep -qx "$(printf 'apps/app1\t2\twiden\tnone\trun')" "$out"; then
  ok "compiler edit widens with --widen"
else
  ko "compiler edit widens with --widen" "rc=$rc lines=$(wc -l < "$out" | tr -d ' ')"
fi

make_branch compdoc
put_file r compiler/README.md "# updated"
put_file r apps/app1/README.md "# updated"
put_file r apps/app1/CHANGELOG.MD "# changelog"
put_file r apps/README.md "# updated"
put_file r pkg/README.md "# updated"
c_doc=$(commit_all r "docs")
check_cmd r "doc-only edits skipped even with --widen" 0 --widen "$base" "$c_doc" </dev/null

# 5. Direct app edit + fixture edit + nested testdata/package.blood ignored as member.
make_branch app1
put_file r apps/app1/testdata/in.txt "world"
c_app1=$(commit_all r "app1 fixture")
check_cmd r "app non-md fixture selects app suite" 0 "$base" "$c_app1" <<'EOF'
apps/app1	2	direct	none	run
EOF

# 6. Reverse deps expansion (deps + .Workspace, excluding test_deps and external sources).
make_branch core
put_file r pkg/core/lib.blood "pub fn x() -> u32 { 2 }"
c_core=$(commit_all r "core")
check_cmd r "transitive deps rdeps skip test_deps and external" 0 "$base" "$c_core" <<'EOF'
apps/app1	2	rdep	none	run
pkg/core	2	direct	none	run
pkg/mid	2	rdep	none	run
pkg/ws_user	1	rdep	none	run
EOF
check_cmd r "--no-rdeps selects direct only" 0 --no-rdeps "$base" "$c_core" <<'EOF'
pkg/core	2	direct	none	run
EOF

# 7. Test-only edit does NOT expand to rdeps.
make_branch coretest
put_file r pkg/core/tests/helper.blood "fn h() { let _ = 1 }"
c_coretest=$(commit_all r "core test helper")
check_cmd r "test-only edit does not expand to rdeps" 0 "$base" "$c_coretest" <<'EOF'
pkg/core	2	direct	none	run
EOF

# 8. Nested package ownership and --files-for.
make_branch h3
put_file r pkg/http/h3/h3.blood "pub fn h3() { let _ = 1 }"
c_h3=$(commit_all r "h3")
check_cmd r "nested pkg owns its files and inherits native libs" 0 --os linux "$base" "$c_h3" <<'EOF'
pkg/http/h3	1	direct	crypto,ngtcp2,ssl	run
EOF
check_cmd r "--files-for excludes nested packages" 0 --files-for pkg/http "$base" <<'EOF'
pkg/http/http_tests.blood
EOF
check_cmd r "--files-for app includes tests/sub and excludes testdata" 0 --files-for apps/app1 "$base" <<'EOF'
apps/app1/app1_tests.blood
apps/app1/tests/sub/deep.blood
EOF

# 9. Covered-suite dedup and --format files.
make_branch tls
put_file r pkg/tls/tls.blood "pub fn t() { let _ = 1 }"
c_tls=$(commit_all r "tls")
check_cmd r "tls edit marks pkg/tls* covered but keeps http/tls rdep runnable" 0 --os linux "$base" "$c_tls" <<'EOF'
pkg/http	1	rdep	none	run
pkg/http/h3	1	rdep	crypto,ngtcp2,ssl	run
pkg/http/tls	1	rdep	none	run
pkg/tls	1	direct	none	covered
pkg/tls/io	1	rdep	none	covered
EOF
check_cmd r "--format files omits covered suites" 0 --format files "$base" "$c_tls" <<'EOF'
pkg/http/h3/h3_tests.blood
pkg/http/http_tests.blood
pkg/http/tls/ht_tests.blood
EOF
check_cmd r "--include-covered promotes covered to run" 0 --include-covered --no-rdeps "$base" "$c_tls" <<'EOF'
pkg/tls	1	direct	none	run
EOF

make_branch tlspem
put_file r pkg/tls/cert.pem "PEM2"
c_tlspem=$(commit_all r "tlspem")
check_cmd r "non-blood edit in pkg/tls is not marked covered" 0 --no-rdeps "$base" "$c_tlspem" <<'EOF'
pkg/tls	1	direct	none	run
EOF

make_branch httptls
put_file r pkg/http/tls/conn.blood "pub fn c() { let _ = 1 }"
c_httptls=$(commit_all r "httptls")
check_cmd r "direct pkg/http/tls blood edit is covered" 0 "$base" "$c_httptls" <<'EOF'
pkg/http/tls	1	direct	none	covered
EOF

make_branch uitok
put_file r pkg/ui/tokens/t.blood "pub fn tk() { let _ = 1 }"
c_uitok=$(commit_all r "uitok")
check_cmd r "ui.tokens marks pkg/ui* covered except pkg/ui/terminal" 0 --os linux "$base" "$c_uitok" <<'EOF'
pkg/ui	1	rdep	none	covered
pkg/ui/terminal	1	rdep	none	run
pkg/ui/tokens	1	direct	none	covered
EOF

make_branch abi
put_file r pkg/abi/a.blood "pub fn a() { let _ = 1 }"
c_abi=$(commit_all r "abi")
check_cmd r "pkg/abi rdep runs pkg/ui when ui-preview did not trigger" 0 --os linux "$base" "$c_abi" <<'EOF'
pkg/abi	1	direct	none	run
pkg/ui	1	rdep	none	run
EOF

# 10. Host native lib filtering (OS-specific, common, any, ffi: .None).
make_branch libs
put_file r pkg/bls/bls_tests.blood 'test "bl2" {}'
put_file r pkg/cblas/c_tests.blood 'test "cb2" {}'
put_file r pkg/noneffi/n.blood "pub fn n() { let _ = 1 }"
c_libs=$(commit_all r "libs")
check_cmd r "host_req on linux" 0 --os linux "$base" "$c_libs" <<'EOF'
pkg/bls	1	direct	blst	run
pkg/cblas	1	direct	openblas	run
pkg/noneffi	1	direct	none	run
EOF
check_cmd r "host_req on macos omits linux-only openblas" 0 --os macos "$base" "$c_libs" <<'EOF'
pkg/bls	1	direct	blst	run
pkg/cblas	1	direct	none	run
pkg/noneffi	1	direct	none	run
EOF
check_cmd r "host_req on any is none" 0 --os any "$base" "$c_libs" <<'EOF'
pkg/bls	1	direct	none	run
pkg/cblas	1	direct	none	run
pkg/noneffi	1	direct	none	run
EOF

# 11. Allowlisted zero-test package and adding tests to it.
make_branch acid
put_file r pkg/bsqlite/oracle/acid/main.blood "fn main() { let _ = 1 }"
c_acid=$(commit_all r "acid")
check_cmd r "allowlisted zero-test pkg emits no-tests" 0 "$base" "$c_acid" <<'EOF'
pkg/bsqlite/oracle/acid	0	direct	none	no-tests
EOF
check_cmd r "--files-for allowlisted zero-test pkg is empty" 0 --files-for pkg/bsqlite/oracle/acid "$base" </dev/null
put_file r pkg/bsqlite/oracle/acid/acid_tests.blood 'test "ok" {}'
c_acid2=$(commit_all r "acid tests")
check_cmd r "allowlisted pkg runs once tests are added" 0 "$base" "$c_acid2" <<'EOF'
pkg/bsqlite/oracle/acid	1	direct	none	run
EOF

# 12. Fail closed on zero test files (new pkg or deleted test file).
make_branch notest
put_file r apps/newapp/package.blood 'Package { name: "newapp" }'
put_file r apps/newapp/main.blood "fn main() {}"
c_notest=$(commit_all r "newapp")
check_fail r "fail closed on new pkg with 0 test files" "expected test suite 'apps/newapp' selected 0 test files" "$base" "$c_notest"
check_fail r "--files-for fails closed on 0 test files" "expected test suite 'apps/newapp' selected 0 test files" --files-for apps/newapp "$c_notest"

make_branch deltest
rm "$tmp/r/pkg/abi/a_tests.blood"
c_deltest=$(commit_all r "del test")
check_fail r "fail closed when last test file is deleted" "expected test suite 'pkg/abi' selected 0 test files" "$base" "$c_deltest"

# 13. Deleted package vs deleted source in surviving package.
make_branch delpkg
rm -rf "$tmp/r/apps/doomed"
c_delpkg=$(commit_all r "delpkg")
check_cmd r "deleted package produces empty output" 0 "$base" "$c_delpkg" </dev/null

make_branch delsrc
rm "$tmp/r/pkg/abi/a.blood"
c_delsrc=$(commit_all r "delsrc")
check_cmd r "deleted source in surviving pkg selects pkg" 0 "$base" "$c_delsrc" <<'EOF'
pkg/abi	1	direct	none	run
pkg/ui	1	rdep	none	run
EOF

# 14. Symlink test files and symlink package.blood are ignored.
make_branch sym
ln -s a.blood "$tmp/r/pkg/abi/link_tests.blood"
mkdir -p "$tmp/r/apps/symapp"
ln -s ../app1/package.blood "$tmp/r/apps/symapp/package.blood"
c_sym=$(commit_all r "sym")
check_cmd r "symlinks are ignored for counts and manifests" 0 "$base" "$c_sym" <<'EOF'
pkg/abi	1	direct	none	run
EOF

# 15. Invalid paths rejected (spaces and non-ASCII); non-ASCII .md ignored.
make_branch badspace
put_file r "apps/app1/bad name.blood" "fn b() {}"
c_badspace=$(commit_all r "badspace")
check_fail r "refuses path with space" "refusing path with unsupported characters" "$base" "$c_badspace"

make_branch badutf8
utf_name=$(printf 'apps/app1/caf\303\251.blood')
put_file r "$utf_name" "fn b() {}"
c_badutf8=$(commit_all r "badutf8")
check_fail r "refuses quoted non-ASCII path" "refusing path with unsupported characters" "$base" "$c_badutf8"

make_branch okutf8md
utf_md=$(printf 'apps/app1/caf\303\251.md')
put_file r "$utf_md" "# cafe"
c_okutf8md=$(commit_all r "okutf8md")
check_cmd r "ignores quoted non-ASCII markdown" 0 "$base" "$c_okutf8md" </dev/null

# 16. Invalid CLI args.
rc=0
(CDPATH='' cd -- "$tmp/r" && "$test_sh" "$script" --no-rdeps) > "$out" 2> "$err" || rc=$?
if [ "$rc" -eq 2 ] && grep -Fq "BASE" "$err"; then ok "missing base exits 2"; else ko "missing base exits 2" "rc=$rc"; fi
check_fail r "unknown base" "unknown base" nonexistent "$base"
check_fail r "unknown head" "unknown head" "$base" nonexistent
check_fail r "invalid --os" "invalid --os" --os plan9 "$base" "$base"
check_fail r "invalid --format" "invalid --format" --format yaml "$base" "$base"
check_fail r "--files-for with --all" "cannot be combined" --files-for apps/app1 --all "$base"
check_fail r "--files-for unknown suite" "unknown suite" --files-for apps/nope "$base"
check_fail r "--files-for nested app path" "invalid app suite path" --files-for apps/app1/sub "$base"
check_fail r "--files-for traversal" "invalid suite path" --files-for apps/../pkg/abi "$base"

# 17. Malformed manifests fail closed with exit 2.
init_repo rbad
put_file rbad apps/a/package.blood 'Package { }'
put_file rbad apps/a/a_tests.blood 'test "t" {}'
b1=$(commit_all rbad "missing name")
check_fail rbad "missing Package name fails" "missing Package name" --all "$b1"

put_file rbad apps/a/package.blood 'Package { name: "a"'
b2=$(commit_all rbad "unbalanced")
check_fail rbad "unbalanced brace fails" "unbalanced delimiters" --all "$b2"

put_file rbad apps/a/package.blood 'Package { name: "a", ffi: Ffi { linux: Link { libs: ["-evil"] } } }'
b3=$(commit_all rbad "bad lib")
check_fail rbad "leading-dash ffi lib fails" "unsupported ffi library name" --all "$b3"

put_file rbad apps/a/package.blood 'Package { name: "a" }'
put_file rbad pkg/b/package.blood 'Package { name: "a" }'
put_file rbad pkg/b/b_tests.blood 'test "t" {}'
b4=$(commit_all rbad "dup name")
check_fail rbad "duplicate package name fails" "duplicate package name" --all "$b4"

rm -rf "$tmp/rbad/pkg"
put_file rbad apps/a/package.blood 'Package { name: "unterminated }'
b5=$(commit_all rbad "unterminated str")
check_fail rbad "unterminated string fails" "unterminated string literal" --all "$b5"

# 18. Shallow 2-parent merge commit (no merge-base).
init_repo rsh
put_file rsh apps/a/package.blood 'Package { name: "a" }'
put_file rsh apps/a/main.blood "fn main() {}"
put_file rsh apps/a/a_tests.blood 'test "t" {}'
s_base=$(commit_all rsh "base")
git -C "$tmp/rsh" checkout -q -b feat "$s_base"
put_file rsh apps/a/main.blood "fn main() { let _ = 1 }"
s_feat=$(commit_all rsh "feat")
git -C "$tmp/rsh" checkout -q main
git -C "$tmp/rsh" merge --quiet --no-ff --no-gpg-sign feat -m "merge"
s_merge=$(git -C "$tmp/rsh" rev-parse HEAD)
# Graft base and feat as root commits so merge-base is absent (simulating shallow CI checkout).
printf '%s\n%s\n' "$s_base" "$s_feat" > "$tmp/rsh/.git/shallow"
check_cmd rsh "shallow 2-parent merge succeeds without warning" 0 "$s_base" "$s_merge" <<'EOF'
apps/a	1	direct	none	run
EOF
if [ -s "$err" ]; then ko "shallow 2-parent merge quiet stderr" "$(cat "$err")"; else ok "shallow 2-parent merge quiet stderr"; fi

# 19. Live-repo validation.
rc=0
(CDPATH='' cd -- "$repo" && "$test_sh" "$script" --os linux --all HEAD) > "$out" 2> "$err" || rc=$?
if [ "$rc" -ne 0 ]; then
  ko "live repo --all HEAD" "exit $rc: $(cat "$err")"
else
  total_suites=$(wc -l < "$out" | tr -d ' ')
  sum_run=$(awk -F '\t' '$5 == "run" { s += $2 } END { print s + 0 }' "$out")
  bgrep_count=$(awk -F '\t' '$1 == "apps/bgrep" { print $2 }' "$out")
  files_out=$tmp/live_files
  (CDPATH='' cd -- "$repo" && "$test_sh" "$script" --os linux --all --format files HEAD) > "$files_out"
  files_total=$(wc -l < "$files_out" | tr -d ' ')
  bgrep_files=$(CDPATH='' cd -- "$repo" && "$test_sh" "$script" --files-for apps/bgrep HEAD | wc -l | tr -d ' ')
  if [ "$total_suites" -ge 100 ] && [ "$sum_run" -eq "$files_total" ] && [ -n "$bgrep_count" ] && [ "$bgrep_count" -gt 0 ] && [ "$bgrep_count" -eq "$bgrep_files" ]; then
    ok "live repo --all HEAD ($total_suites suites, $files_total test files, apps/bgrep=$bgrep_count)"
  else
    ko "live repo --all HEAD" "suites=$total_suites sum_run=$sum_run files_total=$files_total bgrep=$bgrep_count/$bgrep_files"
  fi
  # Every NO_TESTS_ALLOWED entry must still exist and stay at 0 test files.
  allowed=$(sed -n 's/^NO_TESTS_ALLOWED="\([^"]*\)"$/\1/p' "$script")
  stale=0
  for a in $allowed; do
    row=$(awk -F '\t' -v k="$a" '$1 == k { print $0 }' "$out")
    if [ -z "$row" ]; then
      ko "live allowlist $a" "missing from HEAD"
      stale=1
    elif ! awk -F '\t' '($2 + 0) == 0 && $5 == "no-tests" { exit 0 } { exit 1 }' <<EOF
$row
EOF
    then
      ko "live allowlist $a" "now has test files; remove from NO_TESTS_ALLOWED ($row)"
      stale=1
    fi
  done
  if [ "$stale" -eq 0 ]; then ok "live NO_TESTS_ALLOWED entries are current"; fi
fi

printf 'ci-select-app-tests-test: %d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
