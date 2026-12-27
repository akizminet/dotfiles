#!/usr/bin/env python3
"""Update public flake inputs with cache-gated nixos-unstable-small -> nixos-unstable fallback."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

PUBLIC_INPUTS = ("nixpkgs", "akquick", "fcitx5-lotus")
OTHER_PUBLIC_INPUTS = ("akquick", "fcitx5-lotus")
LOCKED_KEYS = ("lastModified", "narHash", "owner", "repo", "rev", "type")
USER_AGENT = "dotfiles-flake-updater/1.0"
SUMMARY_EOF = "__FLAKE_SUMMARY_EOF__"


def write_bytes_atomic(path: Path, data: bytes, mode: int) -> None:
    """Atomically replace path with data while preserving file permissions."""
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}-", suffix=".tmp", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
        os.chmod(tmp_name, mode)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def serialize_lock(data: dict) -> bytes:
    return (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8")


def parse_lock_info(raw: bytes) -> tuple[dict[str, str], int]:
    data = json.loads(raw.decode("utf-8"))
    nodes = data.get("nodes", {})
    revs: dict[str, str] = {}
    for name in PUBLIC_INPUTS:
        revs[name] = nodes.get(name, {}).get("locked", {}).get("rev", "unknown")
    last_modified = int(nodes.get("nixpkgs", {}).get("locked", {}).get("lastModified", 0))
    return revs, last_modified


def base_subprocess_env() -> dict[str, str]:
    env = os.environ.copy()
    env.setdefault("GIT_SSH_COMMAND", "/bin/false")
    return env


def run_nix_flake_update(repo_root: Path, inputs: tuple[str, ...]) -> int:
    cmd = ["nix", "flake", "update", *inputs]
    print(f"Running: {' '.join(cmd)}", flush=True)
    proc = subprocess.run(cmd, cwd=repo_root, env=base_subprocess_env(), check=False)
    return proc.returncode


def run_cache_check(
    repo_root: Path,
    ignore_local_store: bool,
    use_local_store: bool,
) -> int:
    script = repo_root / "scripts" / "check-nixos-cache.py"
    cmd = [sys.executable, str(script), "--flake", str(repo_root)]
    if ignore_local_store:
        cmd.append("--ignore-local-store")
    elif use_local_store:
        cmd.append("--use-local-store")

    env = base_subprocess_env()
    # Prevent intermediate cache checks from polluting this script's GITHUB_OUTPUT.
    env.pop("GITHUB_OUTPUT", None)

    print(f"Running: {' '.join(cmd)}", flush=True)
    proc = subprocess.run(cmd, cwd=repo_root, env=env, check=False)
    return proc.returncode


def fetch_fallback_locked(fallback_ref: str, repo_root: Path) -> dict:
    uri = f"github:NixOS/nixpkgs/{fallback_ref}"
    cmd = ["nix", "flake", "metadata", "--json", uri]
    print(f"Fetching fallback metadata: {uri}", flush=True)
    proc = subprocess.run(
        cmd,
        cwd=repo_root,
        env=base_subprocess_env(),
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"nix flake metadata failed ({proc.returncode}) for {uri}:\n{proc.stderr}"
        )
    meta = json.loads(proc.stdout)
    raw_locked = meta.get("locked", {})
    missing = [k for k in LOCKED_KEYS if k not in raw_locked]
    if missing:
        raise RuntimeError(f"Fallback metadata for {uri} missing keys: {missing}")
    return {k: raw_locked[k] for k in LOCKED_KEYS}


def is_strictly_ahead(
    old_rev: str,
    old_last_modified: int,
    new_rev: str,
    new_last_modified: int,
) -> bool:
    if new_rev == old_rev:
        print(f"Fallback revision {new_rev[:12]} matches current lock; skipping.", flush=True)
        return False

    url = f"https://api.github.com/repos/NixOS/nixpkgs/compare/{old_rev}...{new_rev}"
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": USER_AGENT,
    }
    token = os.environ.get("GITHUB_TOKEN", "").strip()
    if token:
        headers["Authorization"] = f"Bearer {token}"

    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            payload = json.loads(resp.read().decode("utf-8"))
        status = payload.get("status")
        ahead_by = int(payload.get("ahead_by", 0))
        behind_by = int(payload.get("behind_by", 0))
        print(
            f"GitHub compare {old_rev[:12]}...{new_rev[:12]}: "
            f"status={status}, ahead_by={ahead_by}, behind_by={behind_by}",
            flush=True,
        )
        if status == "ahead" and ahead_by > 0 and behind_by == 0:
            return True
        print(
            f"Skipping fallback {new_rev[:12]}: not strictly ahead of {old_rev[:12]} "
            f"(status={status}).",
            flush=True,
        )
        return False
    except (urllib.error.URLError, urllib.error.HTTPError, TimeoutError, ValueError) as exc:
        print(
            f"Note: GitHub compare API unavailable ({exc}); "
            "falling back to lastModified comparison.",
            flush=True,
        )
        if new_last_modified > old_last_modified:
            print(
                f"Fallback lastModified {new_last_modified} > current {old_last_modified}; "
                "proceeding.",
                flush=True,
            )
            return True
        print(
            f"Skipping fallback {new_rev[:12]}: lastModified {new_last_modified} "
            f"<= current {old_last_modified}.",
            flush=True,
        )
        return False


def build_summary(
    original_revs: dict[str, str],
    final_revs: dict[str, str],
    nixpkgs_source: str | None,
) -> list[str]:
    lines: list[str] = []
    for name in PUBLIC_INPUTS:
        old_rev = original_revs.get(name, "unknown")
        new_rev = final_revs.get(name, "unknown")
        if old_rev == new_rev:
            continue
        if name == "nixpkgs" and nixpkgs_source:
            lines.append(f"- {name}: {old_rev[:12]} -> {new_rev[:12]} ({nixpkgs_source})")
        else:
            lines.append(f"- {name}: {old_rev[:12]} -> {new_rev[:12]}")
    return lines


def write_github_output(
    output_path: str,
    changed: bool,
    nixpkgs_source: str | None,
    summary: str,
) -> None:
    with open(output_path, "a", encoding="utf-8") as fh:
        fh.write(f"changed={'true' if changed else 'false'}\n")
        fh.write(f"nixpkgs_source={nixpkgs_source or 'none'}\n")
        fh.write(f"summary<<{SUMMARY_EOF}\n")
        if summary:
            fh.write(f"{summary}\n")
        fh.write(f"{SUMMARY_EOF}\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="Path to dotfiles repository root",
    )
    parser.add_argument(
        "--github-output",
        default=os.environ.get("GITHUB_OUTPUT"),
        help="Path to GITHUB_OUTPUT file (defaults to $GITHUB_OUTPUT)",
    )
    parser.add_argument(
        "--fallback-ref",
        default="nixos-unstable",
        help="Fallback nixpkgs branch/ref when nixos-unstable-small is uncached",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Run update and cache checks, print summary, then restore original flake.lock",
    )
    store_group = parser.add_mutually_exclusive_group()
    store_group.add_argument(
        "--ignore-local-store",
        action="store_true",
        help="Pass --ignore-local-store to check-nixos-cache.py",
    )
    store_group.add_argument(
        "--use-local-store",
        action="store_true",
        help="Pass --use-local-store to check-nixos-cache.py",
    )
    args = parser.parse_args()

    repo_root = args.repo_root.resolve()
    lock_path = repo_root / "flake.lock"
    lock_mode = lock_path.stat().st_mode & 0o777
    original_bytes = lock_path.read_bytes()
    original_revs, old_nixpkgs_last_modified = parse_lock_info(original_bytes)
    old_nixpkgs_rev = original_revs["nixpkgs"]

    nixpkgs_source: str | None = None
    nixpkgs_updated = False
    restored_original = False

    def restore(content: bytes) -> None:
        write_bytes_atomic(lock_path, content, lock_mode)

    try:
        # Phase A: Decoupled non-nixpkgs public inputs.
        rc = run_nix_flake_update(repo_root, OTHER_PUBLIC_INPUTS)
        if rc != 0:
            restore(original_bytes)
            restored_original = True
            return rc

        others_bytes = lock_path.read_bytes()
        others_revs, _ = parse_lock_info(others_bytes)
        others_changed = any(
            others_revs[name] != original_revs[name] for name in OTHER_PUBLIC_INPUTS
        )

        # Phase B: Update nixpkgs (nixos-unstable-small) with fallback to fallback_ref.
        rc = run_nix_flake_update(repo_root, ("nixpkgs",))
        if rc != 0:
            restore(original_bytes)
            restored_original = True
            return rc

        small_revs, _ = parse_lock_info(lock_path.read_bytes())
        small_rev = small_revs["nixpkgs"]
        try_fallback = False

        if small_rev != old_nixpkgs_rev:
            print(
                f"Checking cache readiness for nixos-unstable-small "
                f"({old_nixpkgs_rev[:12]} -> {small_rev[:12]})...",
                flush=True,
            )
            rc = run_cache_check(repo_root, args.ignore_local_store, args.use_local_store)
            if rc == 0:
                print(f"nixos-unstable-small {small_rev[:12]} is fully cached.", flush=True)
                nixpkgs_source = "nixos-unstable-small"
                nixpkgs_updated = True
            elif rc == 2:
                print(
                    f"nixos-unstable-small {small_rev[:12]} has upstream cache blockers; "
                    f"reverting nixpkgs and trying {args.fallback_ref} fallback.",
                    flush=True,
                )
                restore(others_bytes)
                try_fallback = True
            else:
                restore(original_bytes)
                restored_original = True
                return rc
        else:
            print(f"nixos-unstable-small unchanged at {small_rev[:12]}.", flush=True)
            restore(others_bytes)

        if try_fallback:
            fallback_locked = fetch_fallback_locked(args.fallback_ref, repo_root)
            fallback_rev = fallback_locked["rev"]
            fallback_last_modified = int(fallback_locked["lastModified"])
            if is_strictly_ahead(
                old_nixpkgs_rev,
                old_nixpkgs_last_modified,
                fallback_rev,
                fallback_last_modified,
            ):
                fallback_data = json.loads(others_bytes.decode("utf-8"))
                # Preserve nodes.nixpkgs.original.ref ("nixos-unstable-small") so local nix stays consistent.
                fallback_data["nodes"]["nixpkgs"]["locked"] = fallback_locked
                restore(serialize_lock(fallback_data))

                print(
                    f"Checking cache readiness for {args.fallback_ref} fallback "
                    f"({old_nixpkgs_rev[:12]} -> {fallback_rev[:12]})...",
                    flush=True,
                )
                rc = run_cache_check(repo_root, args.ignore_local_store, args.use_local_store)
                if rc == 0:
                    print(
                        f"{args.fallback_ref} fallback {fallback_rev[:12]} is fully cached.",
                        flush=True,
                    )
                    nixpkgs_source = f"{args.fallback_ref} fallback"
                    nixpkgs_updated = True
                elif rc == 2:
                    print(
                        f"{args.fallback_ref} fallback {fallback_rev[:12]} also has upstream "
                        "cache blockers; reverting nixpkgs.",
                        flush=True,
                    )
                    restore(others_bytes)
                else:
                    restore(original_bytes)
                    restored_original = True
                    return rc

        # Phase C: Verify decoupled non-nixpkgs updates when nixpkgs did not update.
        if not nixpkgs_updated:
            if others_changed:
                print(
                    "Checking cache readiness for decoupled input updates "
                    f"({', '.join(OTHER_PUBLIC_INPUTS)})...",
                    flush=True,
                )
                rc = run_cache_check(repo_root, args.ignore_local_store, args.use_local_store)
                if rc == 0:
                    print("Decoupled input updates are fully cached.", flush=True)
                elif rc == 2:
                    print(
                        "Decoupled input updates introduce upstream cache blockers; "
                        "restoring original flake.lock.",
                        flush=True,
                    )
                    restore(original_bytes)
                    restored_original = True
                else:
                    restore(original_bytes)
                    restored_original = True
                    return rc
            else:
                restore(original_bytes)
                restored_original = True

        # Phase D: Summary & GITHUB_OUTPUT.
        final_revs, _ = parse_lock_info(lock_path.read_bytes())
        summary_lines = build_summary(original_revs, final_revs, nixpkgs_source)
        changed = len(summary_lines) > 0
        summary = "\n".join(summary_lines)

        if changed:
            print("Selected flake.lock updates:", flush=True)
            print(summary, flush=True)
        else:
            print("No cache-ready flake.lock updates.", flush=True)

        if args.github_output and not args.dry_run:
            write_github_output(args.github_output, changed, nixpkgs_source, summary)

        return 0
    except Exception as exc:
        print(f"Error: {exc}", file=sys.stderr, flush=True)
        if not restored_original:
            restore(original_bytes)
            restored_original = True
        return 1
    finally:
        if args.dry_run and not restored_original:
            restore(original_bytes)
            print("Dry run complete: restored original flake.lock.", flush=True)
        elif args.dry_run:
            print("Dry run complete: original flake.lock preserved.", flush=True)


if __name__ == "__main__":
    raise SystemExit(main())
