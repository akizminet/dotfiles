#!/usr/bin/env python3
"""Concurrently update binary package sources.json files in nixos/*-bin/."""

from __future__ import annotations

import argparse
import base64
import concurrent.futures
import dataclasses
import hashlib
import json
import os
import re
import sys
import tempfile
import urllib.error
import urllib.request
from pathlib import Path
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parent.parent
USER_AGENT = "dotfiles-bins-updater/1.0"

AWSCLI_SOURCES_PATH = REPO_ROOT / "nixos" / "awscli2-bin" / "sources.json"
AWSCLI_GITHUB_TAGS_URL = "https://api.github.com/repos/aws/aws-cli/tags?per_page=30"
AWSCLI_BUNDLE_URL_TEMPLATE = (
    "https://awscli.amazonaws.com/awscli-exe-linux-{arch}-{version}.zip"
)
AWSCLI_PLATFORMS = (
    ("x86_64-linux", "x86_64"),
    ("aarch64-linux", "aarch64"),
)
AWSCLI_VERSION_RE = re.compile(r"^2\.(\d+)\.(\d+)$")

ANTIGRAVITY_SOURCES_PATH = REPO_ROOT / "nixos" / "antigravity-bin" / "sources.json"
ANTIGRAVITY_RELEASES_API_URL = (
    "https://antigravity-hub-auto-updater-974169037036.us-central1.run.app/releases"
)
ANTIGRAVITY_ARTIFACT_URL_TEMPLATE = (
    "https://storage.googleapis.com/antigravity-public/antigravity-hub/"
    "{version}-{execution_id}/linux-{arch}/Antigravity.tar.gz"
)
# Upstream linux-arm64 currently returns HTTP 404.
ANTIGRAVITY_PLATFORMS = (("x86_64-linux", "x64"),)


@dataclasses.dataclass(frozen=True)
class PackageResult:
    name: str
    status: str  # up_to_date | updated | update_available | skipped | error
    old_version: str | None
    new_version: str | None
    sources_relpath: str
    message: str


def fetch_sri_sha256(url: str, magic: bytes, expected_kind: str) -> str | None:
    """Stream URL and return Nix SRI sha256 hash, or None on HTTP 404."""
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    try:
        with urllib.request.urlopen(req, timeout=120) as resp:
            hasher = hashlib.sha256()
            first_chunk = resp.read(65536)
            if not first_chunk.startswith(magic):
                raise RuntimeError(
                    f"Unexpected payload (not a {expected_kind}) from {url}"
                )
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


def fetch_platforms_parallel(
    platform_urls: list[tuple[str, str]],
    magic: bytes,
    expected_kind: str,
) -> dict[str, dict[str, str]] | None:
    """Fetch platform artifacts concurrently; return None if any returns HTTP 404."""
    hashes: dict[str, str | None] = {}
    with concurrent.futures.ThreadPoolExecutor(
        max_workers=len(platform_urls)
    ) as pool:
        future_map = {
            pool.submit(fetch_sri_sha256, url, magic, expected_kind): system
            for system, url in platform_urls
        }
        for future in concurrent.futures.as_completed(future_map):
            system = future_map[future]
            hashes[system] = future.result()

    if any(value is None for value in hashes.values()):
        return None

    return {
        system: {"url": url, "hash": hashes[system]}
        for system, url in platform_urls
        if hashes[system] is not None
    }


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


def parse_awscli_version(tag: str) -> tuple[int, int, int] | None:
    match = AWSCLI_VERSION_RE.match(tag.strip())
    if not match:
        return None
    return (2, int(match.group(1)), int(match.group(2)))


def fetch_latest_awscli_version() -> str:
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": USER_AGENT,
    }
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        headers["Authorization"] = f"Bearer {token}"

    req = urllib.request.Request(AWSCLI_GITHUB_TAGS_URL, headers=headers)
    with urllib.request.urlopen(req, timeout=30) as resp:
        tags = json.loads(resp.read().decode("utf-8"))

    candidates: list[tuple[tuple[int, int, int], str]] = []
    for entry in tags:
        name = entry.get("name", "")
        parsed = parse_awscli_version(name)
        if parsed is not None:
            candidates.append((parsed, name))

    if not candidates:
        raise RuntimeError("No AWS CLI v2 (2.x.y) tags found from GitHub API.")

    candidates.sort(key=lambda item: item[0])
    return candidates[-1][1]


def update_awscli2_bin(
    requested_version: str | None, check: bool, force: bool
) -> PackageResult:
    name = "awscli2-bin"
    relpath = "nixos/awscli2-bin/sources.json"
    current_version: str | None = None
    if AWSCLI_SOURCES_PATH.exists():
        current_data = json.loads(AWSCLI_SOURCES_PATH.read_text(encoding="utf-8"))
        current_version = current_data.get("version")

    if requested_version:
        if parse_awscli_version(requested_version) is None:
            raise ValueError(f"Invalid AWS CLI v2 version: {requested_version}")
        target_version = requested_version
    else:
        target_version = fetch_latest_awscli_version()

    if not force and current_version == target_version:
        return PackageResult(
            name=name,
            status="up_to_date",
            old_version=current_version,
            new_version=target_version,
            sources_relpath=relpath,
            message=f"{name} is already up to date ({current_version}).",
        )

    if check:
        return PackageResult(
            name=name,
            status="update_available",
            old_version=current_version,
            new_version=target_version,
            sources_relpath=relpath,
            message=f"{name} update available: {current_version or 'none'} -> {target_version}",
        )

    platform_urls = [
        (system, AWSCLI_BUNDLE_URL_TEMPLATE.format(arch=arch, version=target_version))
        for system, arch in AWSCLI_PLATFORMS
    ]
    new_sources = fetch_platforms_parallel(
        platform_urls, b"PK\x03\x04", "ZIP archive"
    )
    if new_sources is None:
        return PackageResult(
            name=name,
            status="skipped",
            old_version=current_version,
            new_version=target_version,
            sources_relpath=relpath,
            message=f"{name} {target_version} bundle not yet published for all platforms (HTTP 404); skipping.",
        )

    payload = {
        "version": target_version,
        "sources": new_sources,
    }
    write_json_atomic(AWSCLI_SOURCES_PATH, payload)
    return PackageResult(
        name=name,
        status="updated",
        old_version=current_version,
        new_version=target_version,
        sources_relpath=relpath,
        message=f"Updated {relpath}: {current_version or 'none'} -> {target_version}",
    )


def parse_antigravity_version(version: str) -> tuple[int, ...]:
    parts = []
    for part in version.strip().split("."):
        match = re.match(r"^(\d+)", part)
        parts.append(int(match.group(1)) if match else 0)
    return tuple(parts)


def fetch_antigravity_releases() -> list[dict[str, str]]:
    req = urllib.request.Request(
        ANTIGRAVITY_RELEASES_API_URL, headers={"User-Agent": USER_AGENT}
    )
    with urllib.request.urlopen(req, timeout=30) as resp:
        data = json.loads(resp.read().decode("utf-8"))
    if not isinstance(data, list) or not data:
        raise RuntimeError("No releases returned from Antigravity updater API.")
    return data


def select_antigravity_release(
    releases: list[dict[str, str]], requested_version: str | None
) -> dict[str, str]:
    if requested_version:
        match = next(
            (r for r in releases if r.get("version") == requested_version), None
        )
        if not match:
            raise RuntimeError(
                f"Version '{requested_version}' not found on Antigravity release server."
            )
        return match

    return max(
        releases,
        key=lambda r: (
            parse_antigravity_version(str(r.get("version", "0.0.0"))),
            str(r.get("execution_id", "")),
        ),
    )


def update_antigravity_bin(
    requested_version: str | None, check: bool, force: bool
) -> PackageResult:
    name = "antigravity-bin"
    relpath = "nixos/antigravity-bin/sources.json"
    current_version: str | None = None
    current_execution_id: str | None = None
    if ANTIGRAVITY_SOURCES_PATH.exists():
        current_data = json.loads(ANTIGRAVITY_SOURCES_PATH.read_text(encoding="utf-8"))
        current_version = current_data.get("version")
        current_execution_id = current_data.get("execution_id")

    releases = fetch_antigravity_releases()
    target = select_antigravity_release(releases, requested_version)
    target_version = str(target["version"])
    target_execution_id = str(target["execution_id"])

    if not force and (current_version, current_execution_id) == (
        target_version,
        target_execution_id,
    ):
        return PackageResult(
            name=name,
            status="up_to_date",
            old_version=current_version,
            new_version=target_version,
            sources_relpath=relpath,
            message=f"{name} is already up to date ({current_version}).",
        )

    if check:
        return PackageResult(
            name=name,
            status="update_available",
            old_version=current_version,
            new_version=target_version,
            sources_relpath=relpath,
            message=f"{name} update available: {current_version or 'none'} -> {target_version}",
        )

    platform_urls = [
        (
            system,
            ANTIGRAVITY_ARTIFACT_URL_TEMPLATE.format(
                version=target_version,
                execution_id=target_execution_id,
                arch=arch,
            ),
        )
        for system, arch in ANTIGRAVITY_PLATFORMS
    ]
    new_sources = fetch_platforms_parallel(
        platform_urls, b"\x1f\x8b", "gzip tarball"
    )
    if new_sources is None:
        return PackageResult(
            name=name,
            status="skipped",
            old_version=current_version,
            new_version=target_version,
            sources_relpath=relpath,
            message=f"{name} {target_version} artifact not yet published (HTTP 404); skipping.",
        )

    payload = {
        "version": target_version,
        "execution_id": target_execution_id,
        "sources": new_sources,
    }
    write_json_atomic(ANTIGRAVITY_SOURCES_PATH, payload)
    return PackageResult(
        name=name,
        status="updated",
        old_version=current_version,
        new_version=target_version,
        sources_relpath=relpath,
        message=f"Updated {relpath}: {current_version or 'none'} -> {target_version}",
    )


PACKAGES: dict[str, Callable[[str | None, bool, bool], PackageResult]] = {
    "awscli2-bin": update_awscli2_bin,
    "antigravity-bin": update_antigravity_bin,
}


def write_github_output(path: Path, results: list[PackageResult]) -> None:
    updated = [r for r in results if r.status == "updated"]
    changed = "true" if updated else "false"
    files = " ".join(r.sources_relpath for r in updated)
    single_pkg = updated[0].name if len(updated) == 1 else ""
    single_version = (updated[0].new_version or "") if len(updated) == 1 else ""
    parts_joined = ", ".join(
        f"{r.name} ({r.new_version})" for r in updated
    )
    summary = "\n".join(
        f"- {r.name}: {r.old_version or 'none'} -> {r.new_version}"
        for r in updated
    )

    lines = [
        f"changed={changed}\n",
        f"files={files}\n",
        f"single_pkg={single_pkg}\n",
        f"single_version={single_version}\n",
        f"parts_joined={parts_joined}\n",
        "summary<<__BINS_SUMMARY_EOF__\n",
    ]
    if summary:
        lines.append(f"{summary}\n")
    lines.append("__BINS_SUMMARY_EOF__\n")

    with open(path, "a", encoding="utf-8") as fh:
        fh.writelines(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--only",
        action="append",
        choices=list(PACKAGES),
        help="Update only the specified package(s) (repeatable)",
    )
    parser.add_argument(
        "--version",
        help="Pin a specific version (only valid when a single package is selected)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Check whether updates are available without modifying sources.json",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Recompute hashes even if sources.json already matches target version",
    )
    parser.add_argument(
        "--github-output",
        type=Path,
        help="Append structured outputs to the given GitHub Actions output file",
    )
    args = parser.parse_args()

    selected = list(dict.fromkeys(args.only)) if args.only else list(PACKAGES)
    if args.version and len(selected) != 1:
        parser.error("--version requires selecting exactly one package with --only")

    results_by_name: dict[str, PackageResult] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(selected)) as pool:
        future_map = {
            pool.submit(PACKAGES[name], args.version, args.check, args.force): name
            for name in selected
        }
        for future in concurrent.futures.as_completed(future_map):
            name = future_map[future]
            try:
                results_by_name[name] = future.result()
            except Exception as exc:
                results_by_name[name] = PackageResult(
                    name=name,
                    status="error",
                    old_version=None,
                    new_version=None,
                    sources_relpath=f"nixos/{name}/sources.json",
                    message=f"{name} update failed: {exc}",
                )

    ordered_results = [results_by_name[name] for name in selected]
    for result in ordered_results:
        stream = sys.stderr if result.status == "error" else sys.stdout
        print(result.message, file=stream, flush=True)

    if args.github_output is not None:
        write_github_output(args.github_output, ordered_results)

    return 1 if any(r.status == "error" for r in ordered_results) else 0


if __name__ == "__main__":
    raise SystemExit(main())
