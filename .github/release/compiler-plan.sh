#!/usr/bin/env bash
# compiler-plan.sh: validates compiler release inputs, release scripts and seed.json, reads
# BLOOD_VERSION from compiler/ir/version.blood, and fails fast if a publish run names the wrong
# tag, runs outside refs/heads/dev or refs/heads/production, or targets an existing tag or release.
. "$(dirname "$0")/lib.sh"

dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$dir/../.." && pwd)
plan_tmp=$(mktemp -d)
trap 'rm -rf "$plan_tmp"' EXIT

for f in "$dir"/*.sh; do
  bash -n "$f" || die "Shell syntax check failed: $f."
done
validate_seed_manifest "$dir/seed.json"

if [ -n "${GITHUB_SHA:-}" ]; then
  head_sha=$(git -C "$root" rev-parse --verify HEAD) || die "Could not resolve HEAD."
  [ "$head_sha" = "$GITHUB_SHA" ] ||
    die "Checked-out HEAD ($head_sha) does not match GITHUB_SHA ($GITHUB_SHA)."
fi

event=${GITHUB_EVENT_NAME:-workflow_dispatch}
ref=${GITHUB_REF:-}
publish=${INPUT_PUBLISH:-false}
input_tag=${INPUT_TAG:-}
open_seed_pr=${INPUT_OPEN_SEED_PR:-true}
include_linux_arm64=${INPUT_INCLUDE_LINUX_ARM64:-true}
include_windows=${INPUT_INCLUDE_WINDOWS:-false}
windows_run=${INPUT_WINDOWS_ARTIFACT_RUN:-}
input_release_sha=${INPUT_RELEASE_SHA:-}

case "$publish" in
  true | false) ;;
  *) die "Invalid publish input: '$publish' (expected true or false)." ;;
esac
case "$open_seed_pr" in
  true | false) ;;
  *) die "Invalid open_seed_pr input: '$open_seed_pr' (expected true or false)." ;;
esac
case "$include_linux_arm64" in
  true | false) ;;
  *) die "Invalid include_linux_arm64 input: '$include_linux_arm64' (expected true or false)." ;;
esac
case "$include_windows" in
  true | false) ;;
  *) die "Invalid include_windows input: '$include_windows' (expected true or false)." ;;
esac

if [ -n "$input_release_sha" ]; then
  [ "$event" = workflow_dispatch ] ||
    die "release_sha requires workflow_dispatch (got '$event')."
  is_git_sha "$input_release_sha" ||
    die "Invalid release_sha: '$input_release_sha' (expected 40 lowercase hex chars)."
fi

base_sha=${GITHUB_SHA:-$(git -C "$root" rev-parse --verify HEAD 2>/dev/null || true)}
is_git_sha "$base_sha" || die "Could not resolve base commit SHA ('$base_sha')."
target_sha=${input_release_sha:-$base_sha}

if [ "$publish" = true ] || [ "$include_windows" = true ] || [ "$target_sha" != "$base_sha" ]; then
  repo=${GITHUB_REPOSITORY:-}
  [[ "$repo" =~ ^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$ ]] ||
    die "Invalid or missing GITHUB_REPOSITORY: '$repo'."
  [ -n "${GH_TOKEN:-}" ] || die "GH_TOKEN is required when publish=true, include_windows=true, or release_sha is set."
fi

if [ "$target_sha" != "$base_sha" ]; then
  verify_commit_ancestor "$repo" "$target_sha" "$base_sha"
  version=$(compiler_version_at_ref "$repo" "$target_sha")
else
  version=$(compiler_version "$root")
fi
expected_tag="v$version"

if [ "$target_sha" != "$base_sha" ]; then
  gh api -H "Accept: application/vnd.github.raw+json" \
    "repos/$repo/contents/.github/release/seed.json?ref=$target_sha" > "$plan_tmp/seed.json" ||
    die "Could not read .github/release/seed.json at $target_sha in $repo."
  validate_seed_manifest "$plan_tmp/seed.json"
  seed_file="$plan_tmp/seed.json"
  prev_tag=$(jq -er '.tag' "$seed_file") ||
    die "Could not read .tag from .github/release/seed.json at $target_sha in $repo."
  skill_file="$plan_tmp/SKILL.md"
  gh api -H "Accept: application/vnd.github.raw+json" \
    "repos/$repo/contents/skills/blood/SKILL.md?ref=$target_sha" > "$skill_file" ||
    die "Could not read skills/blood/SKILL.md at $target_sha in $repo."
else
  seed_file="$dir/seed.json"
  prev_tag=$(jq -er '.tag' "$seed_file") ||
    die "Could not read .tag from $dir/seed.json."
  skill_file="$root/skills/blood/SKILL.md"
fi

parity_args=(--allow-older-seed --version "$version" --seed "$seed_file" --skill "$skill_file")
if [ "${GITHUB_REPOSITORY:-}" = "anomalyco/blood" ] && [ "${EVENT_REPO_PRIVATE:-false}" != true ] && [ "${INITIAL_RELEASE:-false}" != true ]; then
  archived_path="releases/$prev_tag.md"
  if [ "$target_sha" != "$base_sha" ]; then
    gh api "repos/$repo/contents/$archived_path?ref=$target_sha" > "$plan_tmp/archived.meta" ||
      die "Missing archived release notes $archived_path at $target_sha in $repo."
    jq -e '.type == "file" and .encoding == "base64"' "$plan_tmp/archived.meta" > /dev/null ||
      die "$archived_path at $target_sha in $repo must be a regular file."
    jq -r '.content' "$plan_tmp/archived.meta" | tr -d '\n\r' | base64 -d > "$plan_tmp/archived.md" ||
      die "Could not decode $archived_path at $target_sha in $repo."
    parity_args+=(--notes "$plan_tmp/archived.md")
  else
    [ ! -L "$root/releases" ] || die "$root/releases must be a real directory (symlink found)."
    parity_args+=(--notes "$root/$archived_path")
  fi
fi
check_release_metadata_parity "${parity_args[@]}"

if [ "$publish" = true ]; then
  [ "$event" = workflow_dispatch ] ||
    die "Publishing requires workflow_dispatch (got '$event')."
  [ "$ref" = refs/heads/dev ] || [ "$ref" = refs/heads/production ] ||
    die "Publishing is only allowed from refs/heads/dev or refs/heads/production (got '$ref')."
  verify_workflows_match_main "$repo" "$target_sha"
  [ -n "$input_tag" ] ||
    die "Set the 'tag' input to '$expected_tag' when publish=true (must match v<BLOOD_VERSION> in compiler/ir/version.blood)."
  [ "$input_tag" = "$expected_tag" ] ||
    die "Input tag '$input_tag' does not match v<BLOOD_VERSION> ('$expected_tag' from compiler/ir/version.blood)."
  check_tag_and_release_absent "$repo" "$expected_tag"

  pending_path="releases/pending/$expected_tag.md"
  if [ "$target_sha" != "$base_sha" ]; then
    if ! gh api "repos/$repo/contents/$pending_path?ref=$target_sha" \
      > "$plan_tmp/pending.meta" 2> "$plan_tmp/pending.err"; then
      die "Publish requires $pending_path at $target_sha in $repo. Generate it with \`sh tools/release-diff.sh\` and commit it first: $(cat "$plan_tmp/pending.err")"
    fi
    jq -e '.type == "file" and .encoding == "base64"' "$plan_tmp/pending.meta" > /dev/null ||
      die "Publish requires $pending_path at $target_sha in $repo to be a regular file. Generate it with \`sh tools/release-diff.sh\` and commit it first."
    jq -r '.content' "$plan_tmp/pending.meta" | tr -d '\n\r' | base64 -d > "$plan_tmp/pending.md" ||
      die "Could not decode $pending_path at $target_sha in $repo."
  else
    [ ! -L "$root/releases" ] ||
      die "Publish requires $root/releases to be a real directory (symlink found)."
    [ ! -L "$root/releases/pending" ] ||
      die "Publish requires $root/releases/pending to be a real directory (symlink found)."
    pending="$root/$pending_path"
    [ -f "$pending" ] && [ ! -L "$pending" ] ||
      die "Publish requires $pending_path to be a regular non-symlink file (missing or symlink). Generate it with \`sh tools/release-diff.sh\` and commit it first."
    cp "$pending" "$plan_tmp/pending.md" || die "Could not read $pending."
  fi
  pending_size=$(file_size "$plan_tmp/pending.md")
  [ "$pending_size" -gt 0 ] ||
    die "$pending_path is empty. Generate a non-empty upgrade guide with \`sh tools/release-diff.sh\`."
  [ "$pending_size" -le 4096 ] ||
    die "$pending_path is $pending_size bytes (limit 4096). Shorten it and regenerate with \`sh tools/release-diff.sh\`."
  LC_ALL=C tr -d '\000' < "$plan_tmp/pending.md" | cmp -s - "$plan_tmp/pending.md" ||
    die "$pending_path contains NUL bytes. Regenerate it with \`sh tools/release-diff.sh\`."
else
  if [ -n "$input_tag" ]; then
    die "The 'tag' input ('$input_tag') is only valid when publish=true; leave it empty for a check run."
  fi
  open_seed_pr=false
fi

if [ "$include_windows" = true ]; then
  [ "$event" = workflow_dispatch ] ||
    die "include_windows requires workflow_dispatch (got '$event')."
  [ -n "$windows_run" ] ||
    die "Set 'windows_artifact_run' to a successful windows.yml cold_bootstrap run ID at this commit when include_windows=true."
  is_run_id "$windows_run" ||
    die "Invalid windows_artifact_run: '$windows_run' (expected a positive numeric Actions run ID)."
  expected_branch=""
  if [ "$publish" = true ] || [ "$ref" = refs/heads/dev ] || [ "$ref" = refs/heads/production ]; then
    expected_branch=${ref#refs/heads/}
  fi
  verify_windows_artifact_run "$repo" "$windows_run" "$target_sha" "$expected_branch"
else
  if [ -n "$windows_run" ]; then
    die "The 'windows_artifact_run' input ('$windows_run') is only valid when include_windows=true; leave it empty otherwise."
  fi
fi

if [ -n "${GITHUB_OUTPUT:-}" ]; then
  {
    echo "version=$version"
    echo "tag=$expected_tag"
    echo "prev_tag=$prev_tag"
    echo "release_sha=$target_sha"
    echo "publish=$publish"
    echo "open_seed_pr=$open_seed_pr"
    echo "include_linux_arm64=$include_linux_arm64"
    echo "include_windows=$include_windows"
    echo "windows_artifact_run=$windows_run"
  } >> "$GITHUB_OUTPUT"
fi

echo "plan: version=$version tag=$expected_tag prev_tag=$prev_tag release_sha=$target_sha publish=$publish open_seed_pr=$open_seed_pr include_linux_arm64=$include_linux_arm64 include_windows=$include_windows windows_artifact_run=${windows_run:-none}"
if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
  {
    echo "### Compiler release plan"
    echo "- Version: \`$version\` (\`$expected_tag\`)"
    echo "- Previous seed: \`$prev_tag\`"
    echo "- Release commit: \`$target_sha\`"
    echo "- Mode: \`$([ "$publish" = true ] && echo publish || echo check)\`"
    echo "- Open seed-bump PR: \`$open_seed_pr\`"
    echo "- Linux arm64: \`$include_linux_arm64\`"
    if [ "$include_windows" = true ]; then
      echo "- Windows x86_64 (experimental in 0.x): \`true\` (run \`$windows_run\`)"
    else
      echo "- Windows x86_64 (experimental in 0.x): \`false\`"
    fi
  } >> "$GITHUB_STEP_SUMMARY"
fi
