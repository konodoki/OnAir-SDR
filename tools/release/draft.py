#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Assemble and verify the eleven installers and their checksum file."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time


def packages(version):
    return {
        f"OnAir-{version}-android.apk",
        f"OnAir-{version}-windows-x64.zip",
        f"OnAir-{version}-windows-x64-setup.exe",
        *(f"OnAir-{version}-macos-{arch}.dmg" for arch in ("arm64", "x86_64")),
        *(f"onair_{version}_{arch}.deb" for arch in ("arm64", "amd64")),
        *(f"onair-{version}-linux-{arch}-portable.tar.gz" for arch in ("aarch64", "x86_64")),
        *(f"OnAir-{version}-linux-{arch}.AppImage" for arch in ("aarch64", "x86_64")),
    }


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def collect(version, source, dest):
    expected = packages(version)
    found = {}
    for path in source.rglob("*"):
        if path.is_dir():
            continue
        if path.name in found or path.name not in expected or path.is_symlink() or not path.stat().st_size:
            sys.exit(f"Duplicate, unexpected or empty package: {path}")
        found[path.name] = path
    if expected - found.keys():
        sys.exit(f"Missing packages: {sorted(expected - found.keys())}")

    dest.mkdir()
    checksums = {}
    for name in sorted(expected):
        shutil.copyfile(found[name], dest / name)
        checksums[name] = sha256(dest / name)
    sums = dest / "SHA256SUMS"
    sums.write_text("".join(f"{digest}  {name}\n" for name, digest in checksums.items()), encoding="ascii", newline="\n")
    subprocess.run(["sha256sum", "--check", "--strict", sums.name], cwd=dest, check=True)
    checksums[sums.name] = sha256(sums)
    return checksums


def gh(*args):
    return subprocess.check_output(["gh", *args], text=True).strip()


def draft(repo, tag, sha):
    pages = json.loads(gh("api", "--paginate", "--slurp", f"repos/{repo}/releases?per_page=100"))
    releases = [r for page in pages for r in page if r["tag_name"] == tag]
    if not releases:
        return None
    if len(releases) != 1 or not releases[0]["draft"]:
        sys.exit(f"{tag} is public or has multiple releases")
    release = releases[0]
    if release["target_commitish"] != sha:
        sys.exit(f"Draft {tag} already targets a different commit")
    return release


def upload(version, dest, checksums):
    repo = os.environ["GITHUB_REPOSITORY"]
    sha = os.environ["GITHUB_SHA"]
    tag = "v" + version
    release = draft(repo, tag, sha)
    if release is None:
        notes = Path(f"docs/CHANGELOG-{version}.md")
        args = ["--notes-file", str(notes)] if notes.exists() else ["--notes", f"OnAir {version} with OmniCore SDR support."]
        gh("release", "create", tag, "--repo", repo, "--draft", "--target", sha,
           "--title", f"OnAir {version} · OmniCore SDR", *args)
        # The releases list can lag behind a successful create. Retry reads only.
        for delay in (0, 2, 4, 8, 16):
            time.sleep(delay)
            release = draft(repo, tag, sha)
            if release:
                break
        else:
            sys.exit(f"Cannot find new draft {tag}")

    def verified(asset):
        name = asset["name"]
        return (asset["state"] == "uploaded" and asset["size"] == (dest / name).stat().st_size
                and asset["digest"] == "sha256:" + checksums[name])

    assets = {a["name"]: a for a in release["assets"]}
    if assets.keys() - checksums.keys():
        sys.exit(f"Unexpected files in draft: {sorted(assets.keys() - checksums.keys())}")
    pending = [str(dest / n) for n in checksums if n not in assets or not verified(assets[n])]
    if pending:
        gh("release", "upload", tag, "--repo", repo, "--clobber", *pending)
    for delay in (0, 2, 4, 8, 16):
        time.sleep(delay)
        final = draft(repo, tag, sha)
        if not final or final["id"] != release["id"]:
            sys.exit(f"Draft changed while uploading {tag}")
        files = final["assets"]
        if len(files) == 12 and {a["name"] for a in files} == checksums.keys() and all(map(verified, files)):
            break
    else:
        sys.exit(f"Failed to verify all 12 files on {tag}")
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
        print(f"[Draft {tag}]({final['html_url']}) · 12 files verified · {sha}", file=summary)


if __name__ == "__main__":
    version = sys.argv[1]
    if not re.fullmatch(r"[0-9]+\.[0-9]+(?:\.[0-9]+)?", version):
        sys.exit("Expected a stable release version (x.y or x.y.z)")
    dist = Path("dist")
    upload(version, dist, collect(version, Path("dl"), dist))
