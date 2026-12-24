#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Find every stable tag from the first supported release, including tags
# pushed without a change to upstream main. Draft publication creates the
# fork tag later, so keep the adapted commit on a dedicated branch.
set -euo pipefail

# Both the completion event and the hourly sweep select only the latest
# full dispatch for a branch. A newer dispatch supersedes an older failure.
latest_release() {
  local branch=$1
  shift
  gh run list -R "$GITHUB_REPOSITORY" --workflow release.yml --branch "$branch" "$@" \
    --event workflow_dispatch --limit 100 --json databaseId,displayTitle,attempt,conclusion,createdAt \
    --jq '[.[] | select(.displayTitle == "Release all")][0] | select(.) | [.databaseId,.attempt,.conclusion // "pending",.createdAt] | @tsv'
}

retry_release() {
  local id attempt conclusion created tag details jobs limit first_attempt since latest
  read -r id attempt conclusion created <<< "$1"
  [[ "$conclusion" == failure && "${FAILED_RUN:-$id}" == "$id" ]] || return 0
  # Intermediate compile artifacts expire after a day.
  [[ "$created" > "$(date -u -d '1 day ago' +%FT%TZ)" ]] || return 0
  details=$(gh api --paginate --slurp "repos/$GITHUB_REPOSITORY/actions/runs/$id/jobs?per_page=100" | jq -c '[.[].jobs[]]')
  tag=$2
  if [[ -z "$tag" ]]; then
    # Only new main runs opt in. This also covers an empty version input.
    tag=$(jq -r '.[] | select(.name == "Version" and .conclusion == "success") |
      .steps[] | select(.conclusion == "success") | .name | select(startswith("Check release v")) |
      ltrimstr("Check release ")' <<< "$details")
    [[ "$tag" =~ ^v[0-9]+\.[0-9]+(\.[0-9]+)?$ ]] || return 0
    if grep -Fxq "$tag" <<< "$published"; then return 0; fi
  fi
  # Reused jobs keep their original timestamps. Only new successes reset the budget.
  jobs=$(jq -r '
    .[] | select(.conclusion != "skipped" and .name != "Request a retry check") |
    if .conclusion == "success" then .completed_at
    elif .conclusion == "cancelled" and .runner_id == 0 and (.steps | length) == 0
    then "unassigned" else "failed" end' <<< "$details")
  limit=3
  if [[ "$jobs" == *unassigned* && "$jobs" != *failed* ]]; then limit=20; fi
  if (( attempt >= 50 )); then
    echo "::warning::$tag reached 50 attempts. See $GITHUB_SERVER_URL/$GITHUB_REPOSITORY/actions/runs/$id"
    return
  fi
  if (( attempt >= limit )); then
    first_attempt=$((attempt - limit + 1))
    since=$(gh api "repos/$GITHUB_REPOSITORY/actions/runs/$id/attempts/$first_attempt" --jq '.run_started_at')
    latest=$(awk '/^[0-9]{4}-/ && $0 > last { last=$0 } END { print last }' <<< "$jobs")
    if [[ -z "$since" || "$since" == null || "$latest" < "$since" ]]; then
      echo "::warning::$tag made no progress for $limit attempts. See $GITHUB_SERVER_URL/$GITHUB_REPOSITORY/actions/runs/$id"
      return
    fi
  fi
  if [[ "$jobs" == *unassigned* || "$jobs" == *failed* ]]; then
    gh run rerun "$id" --failed -R "$GITHUB_REPOSITORY"
    echo "Retrying failed jobs for $tag in run $id (attempt $((attempt + 1)), $limit stalled attempts allowed)." >> "$GITHUB_STEP_SUMMARY"
  fi
}

published=$(gh api --paginate "repos/$GITHUB_REPOSITORY/releases?per_page=100" --jq '.[] | select(.draft == false or (.assets | length) == 12) | .tag_name')
if [[ -z "${FAILED_RUN:-}" || "$FAILED_BRANCH" == main ]]; then
  run=$(latest_release main)
  if [[ -n "$run" ]]; then retry_release "$run" ""; fi
  if [[ -n "${FAILED_RUN:-}" ]]; then exit 0; fi
fi

first=v5.7
refs=$(git ls-remote --tags --refs "$UPSTREAM" 'refs/tags/v*')
tags=$(awk '$2 ~ /^refs\/tags\/v[0-9]+\.[0-9]+(\.[0-9]+)?$/ {sub(/^refs\/tags\//, "", $2); print $2}' <<< "$refs" | sort -V)
git config user.name 'github-actions[bot]'
git config user.email '41898282+github-actions[bot]@users.noreply.github.com'

for tag in $tags; do
  if ! printf '%s\n' "$first" "$tag" | sort -VC; then continue; fi
  if grep -Fxq "$tag" <<< "$published"; then continue; fi

  branch="omnicore-release/$tag"
  if [[ -n "${FAILED_RUN:-}" && "$FAILED_BRANCH" != "$branch" ]]; then continue; fi
  remote=$(git ls-remote origin "refs/heads/$branch" "refs/tags/$tag")
  if grep -Fq "refs/tags/$tag" <<< "$remote"; then
    echo "::warning::Fork tag $tag already exists. Leaving it to the tag workflow."
    continue
  fi
  if [[ -n "$remote" ]]; then
    commit=$(cut -f1 <<< "$remote")
    base=$(gh api "repos/adswill/OnAir-SDR/commits/$tag" --jq '.sha')
    if [[ "$(gh api "repos/$GITHUB_REPOSITORY/commits/$commit" --jq '.parents[].sha')" != "$base" ]]; then
      echo "::error::$branch does not have upstream $tag ($base) as its only parent."
      exit 1
    fi
    # Recover a missed dispatch or a transient runner failure without
    # launching a second build while the first one is still in progress.
    run=$(latest_release "$branch" --commit "$commit")
    if [[ -n "$run" ]]; then
      retry_release "$run" "$tag"
      continue
    fi
    [[ -z "${FAILED_RUN:-}" ]] || continue
  else
    [[ -z "${FAILED_RUN:-}" ]] || continue
    git sparse-checkout disable
    git fetch --no-tags "$UPSTREAM" "refs/tags/$tag"
    base=$(git rev-parse 'FETCH_HEAD^{commit}')
    git switch --detach "$base"
    git cherry-pick "$GITHUB_SHA"
    git push --force-with-lease="refs/heads/$branch:" origin "HEAD:refs/heads/$branch"
  fi
  gh workflow run release.yml -R "$GITHUB_REPOSITORY" --ref "$branch" -f platform=all -f version="${tag#v}"
  echo "Started $tag on $branch, upstream $base." >> "$GITHUB_STEP_SUMMARY"
done
