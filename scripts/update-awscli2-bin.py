#!/usr/bin/env python3
"""Update nixos/awscli2-bin/sources.json to the latest official AWS CLI v2 release."""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import re
import sys
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SOURCES_PATH = REPO_ROOT / "nixos" / "awscli2-bin" / "sources.json"

GITHUB_TAGS_URL = "https://api.github.com/repos/aws/aws-cli/tags?per_page=30"
BUNDLE_URL_TEMPLATE = "https://awscli.amazonaws.com/awscli-exe-linux-{arch}-{version}.zip"

PLATFORMS = (
    ("x86_64-linux", "x86_64"),
    ("aarch64-linux", "aarch64"),
)

VERSION_RE = re.compile(r"^2\.(\d+)\.(\d+)$")
USER_AGENT = "dotfiles-awscli2-bin-updater/1.0"


def parse_version(tag: str) -> tuple[int, int, int] | None:
    match = VERSION_RE.match(tag.strip())
    if not match:
        return None
    return (2, int(match.group(1)), int(match.group(2)))


def fetch_latest_version() -> str:
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": USER_AGENT,
    }
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"

    req = urllib.request.Request(GITHUB_TAGS_URL, headers=headers)
    with urllib.request.urlopen(req, timeout=30) as resp:
        tags = json.loads(resp.read().decode("utf-8"))

    candidates: list[tuple[tuple[int, int, int], str]] = []
    for entry in tags:
        name = entry.get("name", "")
        parsed = parse_version(name)
        if parsed is not None:
            candidates.append((parsed, name))

    if not candidates:
        raise RuntimeError("No AWS CLI v2 (2.x.y) tags found from GitHub API.")

    candidates.sort(key=lambda item: item[0])
    return candidates[-1][1]


def fetch_sri_sha256(url: str) -> str | None:
    """Download URL streaming and return Nix SRI sha256 hash, or None on HTTP 404."""
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    try:
        with urllib.request.urlopen(req, timeout=120) as resp:
            hasher = hashlib.sha256()
            first_chunk = resp.read(65536)
            if not first_chunk.startswith(b"PK\x03\x04"):
                raise RuntimeError(f"Unexpected payload (not a ZIP archive) from {url}")
            hasher.update(first_chunk)
            while True:
                chunk = resp.read(1024 * 1024)
                if not chunk:
                    break
                hasher.update(chunk)
            digest = base64.b64encode(hasher.digest()).decode("ascii")
            return f"sha256-{digest}"
    except urllib.error.HTTPError as exc:
        if exc.code == 404:
            return None
        raise


def write_json_atomic(path: Path, payload: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    rendered = json.dumps(payload, indent=2) + "\n"
    fd, tmp_name = tempfile.mkstemp(prefix=".sources-", suffix=".tmp", dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(rendered)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--sources",
        type=Path,
        default=DEFAULT_SOURCES_PATH,
        help=f"Path to sources.json (default: {DEFAULT_SOURCES_PATH})",
    )
    parser.add_argument(
        "--version",
        help="Pin a specific AWS CLI v2 version instead of querying latest tag",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Check whether an update is available without modifying sources.json",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Recompute hashes even if sources.json already matches target version",
    )
    args = parser.parse_args()

    current_version: str | None = None
    if args.sources.exists():
        current_data = json.loads(args.sources.read_text(encoding="utf-8"))
        current_version = current_data.get("version")

    if args.version:
        if parse_version(args.version) is None:
            print(f"Invalid AWS CLI v2 version: {args.version}", file=sys.stderr)
            return 1
        target_version = args.version
    else:
        target_version = fetch_latest_version()

    if not args.force and current_version == target_version:
        print(f"awscli2-bin is already up to date ({current_version}).")
        return 0

    if args.check:
        print(f"awscli2-bin update available: {current_version or 'none'} -> {target_version}")
        return 0

    new_sources: dict[str, dict[str, str]] = {}
    for system, arch in PLATFORMS:
        url = BUNDLE_URL_TEMPLATE.format(arch=arch, version=target_version)
        print(f"Fetching {url} ...", flush=True)
        sri_hash = fetch_sri_sha256(url)
        if sri_hash is None:
            print(
                f"Bundle not yet published at {url} (HTTP 404); skipping update for now.",
                file=sys.stderr,
            )
            return 0
        new_sources[system] = {"url": url, "hash": sri_hash}

    payload = {
        "version": target_version,
        "sources": new_sources,
    }
    write_json_atomic(args.sources, payload)
    print(f"Updated {args.sources}: {current_version or 'none'} -> {target_version}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
