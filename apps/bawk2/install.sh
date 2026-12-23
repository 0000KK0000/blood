#!/bin/sh
# Installs the current bawk release from Anomaly Releases (https://anoma.ly/release/bawk).
#
#   BAWK_INSTALL_DIR  where to put bawk (default /usr/local/bin)
#   BAWK_CHANNEL      stable (default) or dev
set -eu

PREFIX="${BAWK_INSTALL_DIR:-${BAWK_PREFIX:-/usr/local/bin}}"
CHANNEL="${BAWK_CHANNEL:-stable}"
case "$CHANNEL" in
  stable | dev) ;;
  *) printf 'unknown bawk channel: %s\n' "$CHANNEL" >&2; exit 2 ;;
esac
OS=$(uname -s)
ARCH=$(uname -m)

has_x86_64_v3() {
  [ -r /proc/cpuinfo ] && awk '
    BEGIN { split("avx2 bmi1 bmi2 fma movbe popcnt sse4_2", names, " ") }
    /^flags/ { for (i = 1; i <= NF; i++) flags[$i] = 1; exit }
    END {
      for (i in names) if (!(names[i] in flags)) exit 1
      if (!("abm" in flags || "lzcnt" in flags)) exit 1
    }
  ' /proc/cpuinfo
}

is_musl() {
  # A glibc system with the musl package also installed is not musl-only.
  getconf GNU_LIBC_VERSION >/dev/null 2>&1 && return 1
  for loader in /lib/ld-linux-*.so.* /lib64/ld-linux-*.so.* /lib/*/ld-linux-*.so.* /usr/lib/ld-linux-*.so.* /usr/lib64/ld-linux-*.so.* /usr/lib/*/ld-linux-*.so.*; do
    [ -e "$loader" ] && return 1
  done
  for loader in /lib/ld-musl-*.so.1 /usr/lib/ld-musl-*.so.1; do
    [ -e "$loader" ] && return 0
  done
  return 1
}

if [ "$OS" = Linux ] && is_musl; then
  printf 'bawk requires glibc on Linux\n' >&2; exit 2
fi

case "${OS} ${ARCH}" in
  "Darwin arm64") TARGET="macos-arm64" ;;
  "Linux x86_64" | "Linux amd64")
    if has_x86_64_v3; then
      TARGET="linux-x64"
    else
      TARGET="linux-x64-baseline"
    fi
    ;;
  "Linux aarch64" | "Linux arm64") TARGET="linux-arm64" ;;
  *) printf 'unsupported platform: %s %s\n' "$OS" "$ARCH" >&2; exit 2 ;;
esac

TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT HUP INT TERM

curl_fetch() {
  curl -q --proto '=https' --tlsv1.2 --max-redirs 5 --connect-timeout 30 "$@"
}

# The release's file for this target, one JSON field per line.
curl_fetch -fsSLg --max-time 60 -o "$TMP_DIR/info.json" -- "https://anoma.ly/release/bawk/cli/$CHANNEL/$TARGET/info"
field() { sed -n "s/^ *\"$1\": \"\\(.*\\)\",\\{0,1\\}$/\\1/p" "$TMP_DIR/info.json" | head -n 1; }
VERSION=$(field version)
URL=$(field url)
EXPECTED=$(field sha256)
TARBALL=$(field filename)
case "$URL" in https://anoma.ly/release/bawk/*) ;; *) printf 'unexpected release URL: %s\n' "$URL" >&2; exit 1 ;; esac
case "$TARBALL" in '' | */* | .*) printf 'unexpected release file name: %s\n' "$TARBALL" >&2; exit 1 ;; esac

printf 'Downloading %s...\n' "$TARBALL"
curl_fetch -fsSLg --max-time 600 -o "$TMP_DIR/$TARBALL" -- "$URL"
if command -v sha256sum >/dev/null 2>&1; then
  ACTUAL=$(sha256sum "$TMP_DIR/$TARBALL" | awk '{print $1}')
else
  ACTUAL=$(shasum -a 256 "$TMP_DIR/$TARBALL" | awk '{print $1}')
fi
[ -n "$EXPECTED" ] && [ "$EXPECTED" = "$ACTUAL" ] || {
  printf 'checksum mismatch for %s\n  expected: %s\n  actual:   %s\n' "$TARBALL" "$EXPECTED" "$ACTUAL" >&2
  exit 1
}

tar -xzf "$TMP_DIR/$TARBALL" -C "$TMP_DIR"
install -d "$PREFIX"
install -m 755 "$TMP_DIR/bawk" "$PREFIX/bawk"
[ "$("$PREFIX/bawk" --version)" = "bawk $VERSION" ] || {
  printf 'installed bawk has the wrong version; expected bawk %s\n' "$VERSION" >&2
  exit 1
}
printf 'installed bawk %s (%s)\n' "$VERSION" "$TARGET"
