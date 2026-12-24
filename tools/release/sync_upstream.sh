#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Find every stable tag from the first supported release, including tags
# pushed without a change to upstream main. Draft publication creates the
# fork tag later, so keep the adapted commit on a dedicated branch.
set -euo pipefail

first=v5.7
refs=$(git ls-remote --tags --refs "$UPSTREAM" 'refs/tags/v*')
tags=$(awk '$2 ~ /^refs\/tags\/v[0-9]+\.[0-9]+(\.[0-9]+)?$/ {sub(/^refs\/tags\//, "", $2); print $2}' <<< "$refs" | sort -V)
published=$(gh api --paginate "repos/$GITHUB_REPOSITORY/releases?per_page=100" --jq '.[] | select(.draft == false or (.assets | length) == 12) | .tag_name')
git config user.name 'github-actions[bot]'
git config user.email '41898282+github-actions[bot]@users.noreply.github.com'

for tag in $tags; do
  if ! printf '%s\n' "$first" "$tag" | sort -VC; then continue; fi
  if grep -Fxq "$tag" <<< "$published"; then continue; fi

  branch="omnicore-release/$tag"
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
    run=$(gh run list -R "$GITHUB_REPOSITORY" --workflow release.yml --branch "$branch" --commit "$commit" \
      --json databaseId,displayTitle,attempt,conclusion --jq \
      '[.[] | select(.displayTitle == "Release all")][0] | select(.) | [.databaseId,.attempt,.conclusion] | @tsv')
    if [[ -n "$run" ]]; then
      read -r id attempt conclusion <<< "$run"
      echo "$tag already has Release run $id (${conclusion:-in progress})."
      if [[ "$conclusion" == failure ]]; then
        # Reused jobs keep their original timestamps. Only new successful work
        # resets the budget, excluding the job that requested this check.
        jobs=$(gh api --paginate "repos/$GITHUB_REPOSITORY/actions/runs/$id/jobs?per_page=100" --jq '
          .jobs[] | select(.conclusion != "skipped" and .name != "Request a retry check") |
          if .conclusion == "success" then .completed_at
          elif .conclusion == "cancelled" and .runner_id == 0 and (.steps | length) == 0
          then "unassigned" else "failed" end')
        limit=3
        if [[ "$jobs" == *unassigned* && "$jobs" != *failed* ]]; then limit=20; fi
        if (( attempt >= 50 )); then
          echo "::warning::$tag reached 50 attempts. See $GITHUB_SERVER_URL/$GITHUB_REPOSITORY/actions/runs/$id"
          continue
        fi
        if (( attempt >= limit )); then
          first_attempt=$((attempt - limit + 1))
          since=$(gh api "repos/$GITHUB_REPOSITORY/actions/runs/$id/attempts/$first_attempt" --jq '.run_started_at')
          latest=$(awk '/^[0-9]{4}-/ && $0 > last { last=$0 } END { print last }' <<< "$jobs")
          if [[ -z "$since" || "$since" == null || "$latest" < "$since" ]]; then
            echo "::warning::$tag made no progress for $limit attempts. See $GITHUB_SERVER_URL/$GITHUB_REPOSITORY/actions/runs/$id"
            continue
          fi
        fi
        if [[ "$jobs" == *unassigned* || "$jobs" == *failed* ]]; then
          gh run rerun "$id" --failed -R "$GITHUB_REPOSITORY"
          echo "Retrying failed jobs for $tag in run $id (attempt $((attempt + 1)), $limit stalled attempts allowed)." >> "$GITHUB_STEP_SUMMARY"
        fi
      fi
      continue
    fi
  else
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
