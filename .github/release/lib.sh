# shellcheck shell=bash
# Shared helpers for the release scripts. Sourced, never executed.
#
# .github/release/ and the release workflows (release-tool.yml, compiler-release.yml) are the
# release boundary. Jobs that
# hold a secret or an OIDC token check out only this directory and run only these scripts, on
# artifacts they treat as data: they never build or run repository code or the artifacts.

set -euo pipefail

die() {
  echo "::error::$*" >&2
  exit 1
}

# tool_field <tool> <field>: one field of the tool's entry in tools.json.
tool_field() {
  jq -er --arg t "$1" --arg f "$2" '.[$t][$f]' "$(dirname "${BASH_SOURCE[0]}")/tools.json" ||
    die "tools.json has no $2 for $1."
}

# app_of <tool>: directory name under apps/ holding <tool> (tools.json `app`, else <tool>).
app_of() {
  local app
  app=$(jq -er --arg t "$1" '
    if has($t) and (.[$t] | has("app")) then
      (.[$t].app | if type == "string" and length > 0 then . else error("app must be a non-empty string") end)
    else
      $t
    end
  ' "$(dirname "${BASH_SOURCE[0]}")/tools.json") ||
    die "tools.json has an invalid app field for $1."
  [[ "$app" =~ ^[a-z0-9]([a-z0-9-]*[a-z0-9])?$ ]] ||
    die "tools.json has an invalid app directory name '$app' for $1."
  printf '%s\n' "$app"
}

# version_of <tool>: the X.Y.Z apps/<app> declares as its VERSION or VERSION_TRIPLE const. The
# build checks every binary prints exactly `<tool> <version>`, so a stale source fails there.
version_of() {
  local app found
  app=$(app_of "$1")
  found=$(find "apps/$app" -name '*.blood' ! -name '*_tests.blood' -exec \
    sed -nE 's/^(pub |priv )?const VERSION(_TRIPLE)?: str = "([0-9]+\.[0-9]+\.[0-9]+)";?$/\3/p' {} + | sort -u)
  [ -n "$found" ] && [ "$(wc -l <<< "$found")" -eq 1 ] || die "apps/$app must declare exactly one VERSION or VERSION_TRIPLE, found: ${found:-none}."
  printf '%s\n' "$found"
}

# manifest <tool> <channel> <version>: the channel's published manifest, checked to be <version>.
manifest() {
  local m
  m=$(curl -fsS "https://anoma.ly/release/$1/cli/$2.json") || die "Could not read the $2 manifest of $1."
  [ "$(jq -r .release.version <<< "$m")" = "$3" ] || die "The $2 channel of $1 does not serve $3."
  printf '%s' "$m"
}

# sha256_of <file>: lowercase hex SHA-256 (Linux sha256sum or macOS shasum).
sha256_of() {
  if command -v sha256sum > /dev/null 2>&1; then
    sha256sum "$1" | awk '{ print $1 }'
  else
    shasum -a 256 "$1" | awk '{ print $1 }'
  fi
}

# seed_manifest_path: path to .github/release/seed.json beside this file.
seed_manifest_path() {
  printf '%s/seed.json\n' "$(dirname "${BASH_SOURCE[0]}")"
}

# validate_seed_manifest [path]: verify seed.json has a vX.Y.Z tag and 64-hex SHA-256 digests.
validate_seed_manifest() {
  local path="${1:-$(seed_manifest_path)}"
  command -v jq > /dev/null 2>&1 || die "jq is required to read $path."
  [ -f "$path" ] || die "Missing seed manifest: $path."
  jq -e '
    type == "object" and
    (keys | sort == ["sha256", "tag"]) and
    (.tag | type == "string" and test("\\Av(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\z")) and
    (.sha256 | type == "object") and
    (.sha256 | to_entries | length >= 2 and all(
      (.key | test("\\A[a-z0-9_-]+\\z")) and
      (.value | type == "string" and test("\\A[0-9a-f]{64}\\z"))
    )) and
    (.sha256 | has("linux-x86_64") and has("macos-arm64"))
  ' "$path" > /dev/null || die "Invalid seed manifest: $path."
}

# sha256_check <sums-file>: verify a SHA256SUMS file in the current directory.
sha256_check() {
  if command -v sha256sum > /dev/null 2>&1; then
    sha256sum -c "$1" > /dev/null
  else
    shasum -a 256 -c "$1" > /dev/null
  fi
}

# file_size <file>: byte length of a file.
file_size() {
  wc -c < "$1" | tr -d '[:space:]'
}

# is_semver <value>: true for canonical X.Y.Z without leading zeros or suffixes.
is_semver() {
  [[ "$1" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]]
}

# is_git_sha <value>: true for 40 lowercase hex characters.
is_git_sha() {
  [[ "$1" =~ ^[0-9a-f]{40}$ ]]
}

# is_sha256 <value>: true for 64 lowercase hex characters.
is_sha256() {
  [[ "$1" =~ ^[0-9a-f]{64}$ ]]
}

# verify_commit_ancestor <repo> <ancestor-sha> <head-sha>: require ancestor-sha to be equal to or
# an ancestor of head-sha in <repo> using GitHub's compare API (no full git history fetch needed).
verify_commit_ancestor() {
  local repo=$1 ancestor=$2 head=$3 cmp summary
  [[ "$repo" =~ ^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$ ]] ||
    die "Invalid repository '$repo'."
  is_git_sha "$ancestor" || die "Invalid release_sha '$ancestor' (expected 40 lowercase hex chars)."
  is_git_sha "$head" || die "Invalid head SHA '$head' (expected 40 lowercase hex chars)."
  if [ "$ancestor" = "$head" ]; then
    return 0
  fi
  command -v jq > /dev/null 2>&1 || die "jq is required to verify commit ancestry."
  [ -n "${GH_TOKEN:-}" ] || die "GH_TOKEN is required to verify commit ancestry for $ancestor."
  cmp=$(gh api "repos/$repo/compare/${ancestor}...${head}") ||
    die "Could not compare $ancestor...$head in $repo."
  if ! jq -e --arg anc "$ancestor" '
    (.status == "ahead" or .status == "identical") and
    .behind_by == 0 and
    (.merge_base_commit.sha // "") == $anc
  ' <<< "$cmp" > /dev/null; then
    summary=$(jq -r '"status=\(.status // "") behind_by=\(.behind_by // "") merge_base=\(.merge_base_commit.sha // "")"' <<< "$cmp" 2>/dev/null || true)
    die "Commit $ancestor is not an ancestor of $head in $repo ($summary)."
  fi
}

# verify_workflows_unchanged <repo> <target-sha> <base-sha>: require .github/workflows/ tree SHA
# at target-sha to match base-sha. GITHUB_TOKEN (contents: write without workflows scope) rejects
# creating a tag/release targeting a commit whose workflow files differ from the default branch.
verify_workflows_unchanged() {
  local repo=$1 target=$2 base=$3 t_tree b_tree
  is_git_sha "$target" || die "Invalid target SHA '$target'."
  is_git_sha "$base" || die "Invalid base SHA '$base'."
  if [ "$target" = "$base" ]; then
    return 0
  fi
  [ -n "${GH_TOKEN:-}" ] || die "GH_TOKEN is required to verify .github/workflows at $target."
  t_tree=$(gh api "repos/$repo/git/trees/${target}:.github/workflows" --jq '.sha // empty') ||
    die "Could not read .github/workflows tree at $target in $repo."
  b_tree=$(gh api "repos/$repo/git/trees/${base}:.github/workflows" --jq '.sha // empty') ||
    die "Could not read .github/workflows tree at $base in $repo."
  is_git_sha "$t_tree" && is_git_sha "$b_tree" ||
    die "Unexpected .github/workflows tree SHA (target='${t_tree:-none}', base='${b_tree:-none}')."
  [ "$t_tree" = "$b_tree" ] ||
    die ".github/workflows differs between release_sha $target ($t_tree) and default branch HEAD $base ($b_tree); GITHUB_TOKEN cannot tag or release an ancestor with differing workflow files without workflow-write scope. Use a release_sha whose .github/workflows matches the default branch (normal merges that do not edit .github/workflows remain compatible)."
}

# verify_workflows_match_main <repo> <target-sha>: resolve the repository's live default branch
# and require target-sha's .github/workflows tree to match it (guards against workflow edits
# landing during the build or release-environment approval window).
verify_workflows_match_main() {
  local repo=$1 target=$2 default_branch live_main
  [[ "$repo" =~ ^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$ ]] \
    && [[ "${repo%%/*}" != "." && "${repo%%/*}" != ".." ]] \
    && [[ "${repo#*/}" != "." && "${repo#*/}" != ".." ]] \
    || die "Invalid repository '$repo'."
  is_git_sha "$target" || die "Invalid target SHA '$target'."
  [ -n "${GH_TOKEN:-}" ] || die "GH_TOKEN is required to resolve the live default branch."
  default_branch=$(gh api "repos/$repo" --jq '.default_branch // empty') || die "Could not resolve default branch for $repo."
  if [ -z "$default_branch" ] \
    || ! [[ "$default_branch" =~ ^[A-Za-z0-9._/-]+$ ]] \
    || [[ "$default_branch" == *..* ]] \
    || [[ "$default_branch" == .* ]] \
    || [[ "$default_branch" == */.* ]] \
    || [[ "$default_branch" == *. ]] \
    || [[ "$default_branch" == /* ]] \
    || [[ "$default_branch" == */ ]] \
    || [[ "$default_branch" == *//* ]] \
    || [[ "$default_branch" == *.lock ]] \
    || [[ "$default_branch" == *.lock/* ]]; then
    die "Invalid default branch '$default_branch' for $repo."
  fi
  live_main=$(gh api "repos/$repo/git/ref/heads/$default_branch" --jq '.object.sha // empty') || die "Could not resolve live refs/heads/$default_branch in $repo."
  is_git_sha "$live_main" || die "Unexpected live refs/heads/$default_branch SHA '${live_main:-none}'."
  verify_workflows_unchanged "$repo" "$target" "$live_main"
}

# compiler_version_at_ref <repo> <sha>: read BLOOD_VERSION from compiler/ir/version.blood at <sha>.
compiler_version_at_ref() {
  local repo=$1 sha=$2
  is_git_sha "$sha" || die "Invalid commit SHA '$sha'."
  [ -n "${GH_TOKEN:-}" ] || die "GH_TOKEN is required to read compiler/ir/version.blood at $sha."
  (
    set -euo pipefail
    tmp=$(mktemp -d) || die "mktemp failed while reading compiler/ir/version.blood at $sha."
    trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp/compiler/ir" || die "mkdir failed while reading compiler/ir/version.blood at $sha."
    gh api -H "Accept: application/vnd.github.raw+json" "repos/$repo/contents/compiler/ir/version.blood?ref=$sha" \
      > "$tmp/compiler/ir/version.blood" ||
      die "Could not read compiler/ir/version.blood at $sha in $repo."
    compiler_version "$tmp"
  )
}

# compiler_version <root>: exact X.Y.Z from <root>/compiler/ir/version.blood.
compiler_version() {
  local file="$1/compiler/ir/version.blood" major minor patch ver
  [ -f "$file" ] || die "Missing $file."
  _blood_ver_part() {
    awk -v part="$1" '
      $1 == "pub" && $2 == "const" && $3 == "BLOOD_VERSION_" part ":" {
        v = $6; sub(/u16$/, "", v); print v; found++
      }
      END { exit found == 1 ? 0 : 1 }
    ' "$file"
  }
  major=$(_blood_ver_part MAJOR) || die "$file must declare exactly one BLOOD_VERSION_MAJOR."
  minor=$(_blood_ver_part MINOR) || die "$file must declare exactly one BLOOD_VERSION_MINOR."
  patch=$(_blood_ver_part PATCH) || die "$file must declare exactly one BLOOD_VERSION_PATCH."
  ver="$major.$minor.$patch"
  is_semver "$ver" || die "Invalid BLOOD_VERSION '$ver' in $file."
  printf '%s\n' "$ver"
}

# check_tag_and_release_absent <repo> <tag>: fails closed if <tag> already exists as a git tag
# or GitHub release (including drafts when the token has contents: write), or on API error.
check_tag_and_release_absent() {
  local repo=$1 tag=$2 refs releases
  refs=$(gh api "repos/$repo/git/matching-refs/tags/$tag") ||
    die "Could not query tags for $repo."
  if jq -e --arg r "refs/tags/$tag" 'any(.[]; .ref == $r)' <<< "$refs" > /dev/null; then
    die "Tag $tag already exists in $repo; compiler release tags are immutable. Bump compiler/ir/version.blood for a new release."
  fi
  releases=$(gh api --paginate "repos/$repo/releases?per_page=100" | jq -s 'add // []') ||
    die "Could not query releases for $repo."
  if jq -e --arg t "$tag" 'any(.[]; .tag_name == $t)' <<< "$releases" > /dev/null; then
    die "Release $tag already exists in $repo (draft or published); compiler releases are immutable. Bump compiler/ir/version.blood for a new release."
  fi
}
