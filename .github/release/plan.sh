#!/usr/bin/env bash
# plan.sh <tool|changed>: writes the build matrix to $GITHUB_OUTPUT. A tool name plans that tool;
# `changed` plans every tool whose apps/<tool>/ the pull request touches, or every tool when it
# touches the release workflow, these scripts or the shared build scripts. Each entry carries the
# tool's own version, read from its source and checked against `<tool> --version` by the build.
. "$(dirname "$0")/lib.sh"

want=$1
cd "$(dirname "$0")/../.."
mapfile -t all < <(jq -r 'keys[]' .github/release/tools.json)
# Homebrew refuses a desc of 80 characters or more; fail on every PR, not at the stable push.
long=$(jq -r 'to_entries[] | select((.value.summary | length) >= 80) | .key' .github/release/tools.json)
[ -z "$long" ] || die "tools.json summaries must be under 80 characters (Homebrew): $long"

if [ "$want" = changed ]; then
  changed=$(git diff --name-only HEAD^1 HEAD)
  if grep -Eq '^(\.github/release/|\.github/workflows/(release-tool|tool-windows-release)\.yml$|tools/(build-linux-tarballs|build-macos-tarball|release-tarball-lib|check-release-tarball|release-readme|win-release-smoke)\.sh$|tools/win-release-)' <<< "$changed"; then
    tools=("${all[@]}")
  else
    tools=()
    for tool in "${all[@]}"; do
      app=$(app_of "$tool")
      grep -q "^apps/$app/" <<< "$changed" && tools+=("$tool")
    done
  fi
else
  tool_field "$want" summary > /dev/null
  tools=("$want")
fi

entries=()
for tool in "${tools[@]}"; do
  version=$(version_of "$tool")
  entries+=("$(jq -cn --arg t "$tool" --arg v "$version" --argjson targets "$(jq -c --arg t "$tool" '.[$t].targets' .github/release/tools.json)" \
    '{tool: $t, version: $v, targets: $targets}')")
done
matrix=$(printf '%s\n' "${entries[@]}" | jq -cs 'map(select(. != null))')
{
  echo "tools=$matrix"
  echo "windows=$(jq -c 'map(select(.targets | index("windows-x64")))' <<< "$matrix")"
  echo "version=$(jq -r 'if length == 1 then .[0].version else "" end' <<< "$matrix")"
} >> "$GITHUB_OUTPUT"
jq . <<< "$matrix"
