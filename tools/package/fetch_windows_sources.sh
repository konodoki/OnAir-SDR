#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Populate the archive directory expected by cross_deps_windows.sh.
set -euo pipefail
cd "$(dirname "$0")/../.."
# Match the shipped prefix. Hamlib is loaded dynamically by the Windows
# app. Its optional CMake source tree is absent from the Autotools tarball.
src=build-windows-deps/src
mkdir -p "$src/msys2"
while read -r digest name url; do
  file="$src/$name"
  if [[ ! -f "$file" ]] || ! echo "$digest  $file" | shasum -a 256 -c - >/dev/null; then
    echo "Fetching $name"
    curl --fail --silent --show-error --location --retry 4 --retry-all-errors \
      --connect-timeout 30 --max-time 300 --output "$file.part" "$url"
    echo "$digest  $file.part" | shasum -a 256 -c -
    mv "$file.part" "$file"
  fi
done < tools/package/windows-sources.txt
