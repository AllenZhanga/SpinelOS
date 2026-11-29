#!/usr/bin/env bash
# Read trusted build provenance without changing Git's global ownership policy.
set -euo pipefail
[[ $# == 1 ]] || { echo 'Usage: source-version.sh REPOSITORY' >&2; exit 2; }
if [[ -n ${SPINEL_BUILD_VERSION:-} ]]; then
  [[ $SPINEL_BUILD_VERSION =~ ^0\.1\.[0-9]+-[0-9a-f]{7,64}(-dirty)?$ ]] || {
    echo 'Invalid SPINEL_BUILD_VERSION.' >&2; exit 2;
  }
  printf '%s\n' "$SPINEL_BUILD_VERSION"
  exit 0
fi
repo=$(cd -- "$1" && pwd -P)
# The caller explicitly selected this checkout. A builder may run as root over
# a user-owned bind mount; linked worktrees also have a .git file, not a folder.
export GIT_OPTIONAL_LOCKS=0
git_args=(-c "safe.directory=$repo" -C "$repo")
if [[ $(git "${git_args[@]}" rev-parse --is-shallow-repository) == true ]]; then
  echo 'Complete Git history is required for commit-count versions; fetch --unshallow or supply trusted SPINEL_BUILD_VERSION.' >&2
  exit 1
fi
revision=$(git "${git_args[@]}" rev-parse --short=7 HEAD)
count=$(git "${git_args[@]}" rev-list --count HEAD)
dirty=''
[[ -z $(git "${git_args[@]}" status --porcelain --untracked-files=normal) ]] || dirty='-dirty'
printf '0.1.%s-%s%s\n' "$count" "$revision" "$dirty"
