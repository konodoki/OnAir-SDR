#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Kristijonas Adomaitis and OnAir contributors

# Upload only to the CI draft in the current repository.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
REPO=${GITHUB_REPOSITORY:-konodoki/OnAir-SDR}
TAG=ci-windows-prefix
P=${1:-$HOME/onair-win-prefix}
for f in bin/libSoapySDR.dll lib/libssl.a lib/libusb-1.0.a lib/libavcodec.dll.a lib/libavdevice.dll.a redist/libuhd.dll redist/libusb-1.0.dll bin/libairspyhf.dll bin/libLimeSuite.dll; do
  [ -s "$P/$f" ] || { echo "Incomplete Windows prefix: missing $f"; exit 1; }
done
ID=$("$ROOT/tools/package/win_prefix_id.sh")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
name="onair-win-prefix-$ID.tar.gz"
OUT="$work/$name"
tar -C "$(dirname "$P")" -czf "$OUT" -s "#^$(basename "$P")#onair-win-prefix#" "$(basename "$P")" 2>/dev/null || tar -C "$(dirname "$P")" -czf "$OUT" --transform "s#^$(basename "$P")#onair-win-prefix#" "$(basename "$P")"
digest="sha256:$(shasum -a 256 "$OUT" | cut -d' ' -f1)"
draft=$(gh api --paginate "repos/$REPO/releases?per_page=100" --jq '.[] | select(.tag_name == "ci-windows-prefix") | [.id, .draft] | @tsv')
if [[ -z "$draft" ]]; then
  gh release create "$TAG" --repo "$REPO" --draft --title "CI: Windows dependency prefix (draft, never published)" \
    --notes "Windows build dependencies for release.yml. Keep as a draft."
elif [[ ! "$draft" =~ ^[0-9]+[[:space:]]true$ ]]; then
  echo "Expected a single draft for $TAG"
  exit 1
fi
gh release upload "$TAG" "$OUT" --repo "$REPO" --clobber
actual=$(gh release view "$TAG" --repo "$REPO" --json isDraft,assets --jq \
  'select(.isDraft) | .assets[] | select(.state=="uploaded") | [.name,.digest] | @tsv')
grep -Fxq "$name"$'\t'"$digest" <<< "$actual" || { echo "Upload verification failed for $name"; exit 1; }
