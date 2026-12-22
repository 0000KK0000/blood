#!/bin/bash
# One native test batch, three independent executions, no VM or verdict reuse.
# Use a private store and a fresh directory for evidence. The K2 test planner refuses an
# explicit `--store-branch`, so the private store's default branch is the one under test.
# Each leg prints `oracle-timing: tag=TAG lane=LANE elapsed_ms=N` (its compiler run's wall time).
# BLOOD_ORACLE_PROFILE=1 adds `--self-profile-json` and echoes each leg's on-mode profile line, so
# `tools/ci-receipt run` keeps one step-perf row per leg; unset, every command is unchanged.
set -eu -o pipefail
: "${BLOOD_COMPILER:?stage-1 compiler}" "${BLOOD_DB:?private store}" "${BLOOD_ORACLE_DIR:?new output directory}"
test "$#" -gt 0 || { echo "usage: $0 TEST_PATH..." >&2; exit 2; }
export LC_ALL=C.UTF-8 BLOOD_TEST_VM=0 BLOOD_NO_VERDICT_CACHE=1 BLOOD_BACKTRACE=${BLOOD_BACKTRACE:-0}
umask 077
mkdir "$BLOOD_ORACLE_DIR"
out=$(cd "$BLOOD_ORACLE_DIR" && pwd)
printf '%s\n' "$@" >"$out/selection"
# Milliseconds since the epoch: GNU date has %N; BSD date prints it literally, so fall back to
# whole seconds there.
now_ms() {
    local t
    t=$(date +%s%N 2>/dev/null || true)
    case $t in
        ''|*[!0-9]*) t=$(date +%s); printf '%s\n' "$((t * 1000))" ;;
        *) printf '%s\n' "$((t / 1000000))" ;;
    esac
}
prof=
if test "${BLOOD_ORACLE_PROFILE:-0}" = 1; then prof=--self-profile-json; fi
run_leg() {
    local tag=$1 lane=$2 fresh=$3 db=$4 rc=0
    shift 4
    local file=$out/$tag
    # Strict requests a direct backend. The LLVM reference must run as a child;
    # both x64 runs must refuse a fallback. Check the actual lane on every row below.
    local strict=1
    if test "$lane" = llvm; then strict=0; fi
    local t0 t1
    t0=$(now_ms)
    local child_pid='' child_sig=''
    reap_child() {
        local sig=${1:-TERM}
        if test -n "$child_pid"; then
            kill "-$sig" "$child_pid" 2>/dev/null || true
            wait "$child_pid" 2>/dev/null || true
            child_pid=''
        fi
        trap - "$sig"
        kill "-$sig" $$
    }
    trap 'child_sig=TERM' TERM
    trap 'child_sig=INT' INT
    BLOOD_DEV_STRICT=$strict BLOOD_DEV_BACKEND=$lane BLOOD_DEV_FRESH=$fresh BLOOD_DEV_CAPTURE="$file.raw" BLOOD_DEV_STATS="$file.stats" \
        bash -c 'export BLOOD_DEV_CAPTURE_PID=$$; exec "$@"' _ "$BLOOD_COMPILER" --db "$db" ${prof:+"$prof"} test --show-output "$@" >"$file.log" 2>&1 &
    child_pid=$!
    trap 'reap_child TERM' TERM
    trap 'reap_child INT' INT
    if test -n "$child_sig"; then reap_child "$child_sig"; fi
    wait "$child_pid" || rc=$?
    child_pid=''
    trap - TERM INT
    t1=$(now_ms)
    printf '%s\n' "$rc" >"$file.status"
    echo "oracle-timing: tag=$tag lane=$lane elapsed_ms=$((t1 - t0))"
    if test -n "$prof"; then
        grep -a -E '^[[:space:]]*\{"profile": ?1, ?"mode": ?"on"' "$file.log" || true
    fi
    if test ! -s "$file.raw" || test "$rc" -gt 1; then
        echo "$tag: no valid execution (status $rc)" >&2
        grep -a -v -E '^[[:space:]]*\{"profile": ?1, ?"mode": ?"on"' "$file.log" | tail -20 >&2 || true
        return 1
    fi
    # Retain all draws, duplicates, exit codes, signals and both output streams.
    # Reject incomplete rows and timeouts even if both runs produced the same ones.
    awk -F '\t' -v lane="$lane" -v tag="$tag" '
        NF!=8 || $2 !~ /^[0-9a-f]+$/ || $3 !~ /^[0-9]+(,[0-9]+)*$/ || $4 !~ /^(code|signal)\([0-9]+\)$/ || $5 != "false" || $6 != "false" || $7 !~ /^([0-9a-f][0-9a-f])*$/ || $8 !~ /^([0-9a-f][0-9a-f])*$/ {bad=1}
        lane=="llvm" && $1!="exec" || lane=="x64" && $1!="x64" && $1!="companion" {bad=1}
        $1=="x64" {direct++; names[$2]=1}
        $1=="companion" {other++}
        END {print tag, "rows=" NR, "direct=" direct+0, "distinct_direct=" length(names), "companion=" other+0; exit (bad || !NR)}' "$file.raw"
    cut -f2- "$file.raw" | sort >"$file.rows"
    if test "$lane" = x64; then
        cat "$file.stats" "$file.stats.runner"
        grep -q "^backend=x64 mode=$tag " "$file.stats"
        awk -F '\t' '$1=="x64" {print $2}' "$file.raw" | sort >"$file.direct"
        awk -F '\t' '$1=="companion" {print $2}' "$file.raw" | sort >"$file.companion"
        test -s "$file.direct"
        # Count invocations, not distinct names. No counting cached verdicts,
        # companion-only execution, or multiplicity from the second run.
        awk -v n="$(wc -l <"$file.direct")" -v m="$(wc -l <"$file.companion")" '
            $1!="runner=x64" {bad=1}
            {for(i=2;i<=NF;i++) {split($i,p,"=");counts[p[1]]+=p[2]}}
            END {exit (bad || counts["cases"]!=n+m || counts["witnessed"]!=n+m || counts["direct_x64_executed"]!=n || counts["companion"]!=m)}' "$file.stats.runner"
    fi
}
# Run the independent LLVM reference leg concurrently with the sequential x64 cold -> warm
# pair in two separate unguarded subshells (so `set -e` stays active inside every command of
# `run_leg`, unlike `run_leg ... || rc=$?`). LLVM uses an isolated clone of the resolved
# `BLOOD_DB` directory so cold -> warm share `BLOOD_DB` without concurrent writes. Outputs
# print in strict llvm, cold, warm order and comparisons run after both sides join.
llvm_stage=$(mktemp -d "$out/.db-llvm.XXXXXX")
llvm_db=$llvm_stage/db
llvm_pid=''
x64_pid=''
cleanup_oracle() {
    local p
    for p in "$llvm_pid" "$x64_pid"; do
        if test -n "$p"; then
            kill -TERM "$p" 2>/dev/null || true
            wait "$p" 2>/dev/null || true
        fi
    done
    llvm_pid=''
    x64_pid=''
    if test -n "$llvm_stage" && test -d "$llvm_stage"; then
        chmod -R u+w "$llvm_stage" 2>/dev/null || true
        rm -rf -- "$llvm_stage"
    fi
}
trap cleanup_oracle EXIT
trap 'cleanup_oracle; trap - TERM EXIT; kill -TERM $$' TERM
trap 'cleanup_oracle; trap - INT EXIT; kill -INT $$' INT
if test -e "$BLOOD_DB" || test -L "$BLOOD_DB"; then
    test -d "$BLOOD_DB" || { echo "BLOOD_DB is not a directory: $BLOOD_DB" >&2; exit 2; }
    db_src=$(cd -- "$BLOOD_DB" && pwd -P)
    if cp --version 2>/dev/null | grep -q 'GNU'; then
        cp -a --reflink=auto -- "$db_src" "$llvm_db"
    else
        cp -a -- "$db_src" "$llvm_db"
    fi
    test -d "$llvm_db" && test ! -L "$llvm_db"
fi
# Defer TERM/INT while recording each background PID so neither child can escape cleanup.
pending_sig=''
arm_parent_traps() {
    trap 'cleanup_oracle; trap - TERM EXIT; kill -TERM $$' TERM
    trap 'cleanup_oracle; trap - INT EXIT; kill -INT $$' INT
}
trap 'pending_sig=TERM' TERM
trap 'pending_sig=INT' INT
(
    set -eu -o pipefail
    run_leg llvm llvm 0 "$llvm_db" "$@" >"$out/llvm.out" 2>"$out/llvm.err"
) &
llvm_pid=$!
arm_parent_traps
if test -n "$pending_sig"; then cleanup_oracle; trap - "$pending_sig" EXIT; kill "-$pending_sig" $$; fi
trap 'pending_sig=TERM' TERM
trap 'pending_sig=INT' INT
(
    set -eu -o pipefail
    run_leg cold x64 1 "$BLOOD_DB" "$@" >"$out/cold.out" 2>"$out/cold.err"
    run_leg warm x64 0 "$BLOOD_DB" "$@" >"$out/warm.out" 2>"$out/warm.err"
) &
x64_pid=$!
arm_parent_traps
if test -n "$pending_sig"; then cleanup_oracle; trap - "$pending_sig" EXIT; kill "-$pending_sig" $$; fi
x64_rc=0
wait "$x64_pid" || x64_rc=$?
x64_pid=''
llvm_rc=0
wait "$llvm_pid" || llvm_rc=$?
llvm_pid=''
for tag in llvm cold warm; do
    test -s "$out/$tag.out" && cat "$out/$tag.out"
    test -s "$out/$tag.err" && cat "$out/$tag.err" >&2
done
if test "$llvm_rc" -ne 0 || test "$x64_rc" -ne 0; then
    exit 1
fi
cmp "$out/llvm.status" "$out/cold.status"
cmp "$out/llvm.rows" "$out/cold.rows"
cmp "$out/llvm.status" "$out/warm.status"
cmp "$out/llvm.rows" "$out/warm.rows"
cmp "$out/cold.direct" "$out/warm.direct"
cmp "$out/cold.companion" "$out/warm.companion"
test "$(cat "$out/llvm.status")" = "${BLOOD_ORACLE_STATUS:-0}"
