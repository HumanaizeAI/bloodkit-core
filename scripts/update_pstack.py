#!/usr/bin/env python3
"""Fetch, check and bump the pinned pstack plugin.

The repo keeps only a pin (vendor/pstack/PINNED.toml). The plugin itself is fetched at deploy time:

    update_pstack.py fetch [--dest DIR]   clone the pinned commit, copy the plugin (no hooks) into DIR, verify layout
    update_pstack.py check [--out FILE]   one line: is a newer upstream release tag available? Never fails a deploy
    update_pstack.py update --ref REF     show the compare URL and diff stat for REF; --apply rewrites PINNED.toml

Nothing here auto-applies an update: bumping the pin is a PR a human approves (vendor/pstack/** is a protected path).
Stdlib and git only, so it runs with a bare python3 before the project is installed.
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PINNED = ROOT / "vendor" / "pstack" / "PINNED.toml"
DEFAULT_DEST = ROOT / ".pstack" / "plugin"
COMMIT_FILE = ".pstack-commit"


# Skills and playbooks used by contributors.
_FALLBACK_SKILLS = ["poteto-mode", "how", "tdd", "blast-radius", "interrogate"]
_FALLBACK_PLAYBOOKS = ["bug-fix", "feature", "refactoring", "perf-issue", "investigation"]


class UpdateError(RuntimeError):
    """A problem the operator must fix."""


def run_git(args: list[str], cwd: Path | None = None) -> str:
    try:
        result = subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True)
    except subprocess.CalledProcessError as exc:
        raise UpdateError(f"git {' '.join(args)} failed: {exc.stderr.strip()}") from exc
    except FileNotFoundError as exc:
        raise UpdateError("git is not installed") from exc
    return result.stdout.strip()


# --- pin -----------------------------------------------------------------------------------------------------


def load_pin(path: Path = PINNED) -> dict[str, str]:
    pin = tomllib.loads(path.read_text(encoding="utf-8"))
    for key in ("repo", "commit", "plugin_subdir"):
        if not pin.get(key):
            raise UpdateError(f"{path} has no {key!r}")
    return pin


def render_pin(pin: dict[str, str]) -> str:
    order = ["repo", "commit", "tag", "fetched", "plugin_subdir", "upstream"]
    keys = [k for k in order if k in pin] + [k for k in pin if k not in order]
    header = "# Pinned pstack plugin (Claude Code port). Fetched at deploy by scripts/update_pstack.py; bump via PR."
    return "\n".join([header, *(f"{k} = {json.dumps(pin[k])}" for k in keys), ""])


# --- expectations --------------------------------------------------------------------------------------------


def expected_layout() -> tuple[list[str], list[str]]:
    return list(_FALLBACK_SKILLS), list(_FALLBACK_PLAYBOOKS)


def verify_layout(plugin: Path, skills: list[str] | None = None, playbooks: list[str] | None = None) -> None:
    """Raise UpdateError listing everything the project needs that the plugin lacks."""
    _reject_links(plugin)
    if skills is None or playbooks is None:
        d_skills, d_playbooks = expected_layout()
        skills = d_skills if skills is None else skills
        playbooks = d_playbooks if playbooks is None else playbooks
    missing: list[str] = []
    if not (plugin / ".claude-plugin" / "plugin.json").is_file():
        missing.append(".claude-plugin/plugin.json")
    if not (plugin / "agents").is_dir():
        missing.append("agents/")
    missing += [f"skills/{s}/SKILL.md" for s in skills if not (plugin / "skills" / s / "SKILL.md").is_file()]
    missing += [
        f"skills/poteto-mode/playbooks/{p}.md"
        for p in playbooks
        if not (plugin / "skills" / "poteto-mode" / "playbooks" / f"{p}.md").is_file()
    ]
    if missing:
        raise UpdateError(
            "pstack layout drifted: the plugin is missing " + ", ".join(missing) + ". Do not deploy this pin."
        )


# --- fetch ---------------------------------------------------------------------------------------------------


def _reject_links(root: Path) -> None:
    if root.parent.is_symlink() or root.is_symlink():
        raise UpdateError(f"unsafe pstack symlink: {root}")
    if not root.exists():
        return

    def fail(exc: OSError) -> None:
        raise UpdateError(f"cannot inspect pstack install: {exc}") from exc

    for directory, dirs, files in os.walk(root, onerror=fail):
        for name in dirs + files:
            path = Path(directory) / name
            if path.is_symlink() or not (path.is_dir() or path.is_file()):
                raise UpdateError(f"unsafe pstack symlink or special file: {path}")


def _plugin_source(clone: Path, subdir: str) -> Path:
    path = clone
    if Path(subdir).is_absolute() or ".." in Path(subdir).parts:
        raise UpdateError("unsafe plugin_subdir")
    for part in Path(subdir).parts:
        path /= part
        if path.is_symlink() or not path.is_dir():
            raise UpdateError(f"{subdir} not found or unsafe")
    return path


def _asset_digest(root: Path) -> str:
    """Same entry points as harness.skills.asset_digest, for bare Python before the package is installed."""
    digest = hashlib.sha256()
    patterns = (".claude-plugin/plugin.json", "agents/*.md", "skills/*/SKILL.md", "skills/poteto-mode/playbooks/*.md")
    for path in sorted(p for pattern in patterns for p in root.glob(pattern)):
        digest.update(path.relative_to(root).as_posix().encode() + b"\0" + hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def _verify_install(plugin: Path, pin: dict[str, str]) -> None:
    verify_layout(plugin)
    expected = pin.get("assets_sha256")
    if not expected:  # Older custom pins only carried a Git commit.
        return
    if _asset_digest(plugin) != expected:
        raise UpdateError("pstack instructions do not match the trusted pin")
    manifest = json.loads((plugin / ".claude-plugin/plugin.json").read_text(encoding="utf-8"))
    if not isinstance(manifest, dict) or manifest.get("name") != "pstack":
        raise UpdateError("invalid pstack manifest")
    if pin.get("tag") and manifest.get("version") != str(pin["tag"]).removeprefix("v"):
        raise UpdateError("pstack version does not match the trusted pin")


def checkout(repo: str, ref: str, into: Path) -> str:
    """Shallow-fetch ref of repo into `into`; return the checked-out sha. Falls back to a full clone."""
    into.mkdir(parents=True, exist_ok=True)
    try:
        run_git(["init", "--quiet"], into)
        run_git(["fetch", "--quiet", "--depth", "1", repo, ref], into)
        run_git(["-c", "advice.detachedHead=false", "checkout", "--quiet", "FETCH_HEAD"], into)
    except UpdateError:  # server refuses fetch-by-sha, or a dumb transport
        shutil.rmtree(into)
        run_git(["clone", "--quiet", repo, str(into)])
        run_git(["-c", "advice.detachedHead=false", "checkout", "--quiet", ref], into)
    return run_git(["rev-parse", "HEAD"], into)


def _ignore(_dir: str, names: list[str]) -> list[str]:
    return [n for n in names if n in {"hooks", "hooks.json", ".git"}]


def fetch(pin: dict[str, str], dest: Path) -> str:
    """Materialise the pinned plugin into dest. Returns "fetched" or "unchanged"."""
    commit = pin["commit"]
    marker = dest / COMMIT_FILE
    if dest.parent.is_symlink() or dest.is_symlink() or marker.is_symlink():
        raise UpdateError(f"unsafe pstack symlink: {dest}")
    if marker.is_file() and marker.read_text(encoding="utf-8").strip() == commit:
        _verify_install(dest, pin)
        return "unchanged"
    if dest.exists() and any(dest.iterdir()) and not marker.is_file():
        raise UpdateError(f"{dest} exists, is not empty and is not a pstack fetch; refusing to overwrite it")
    _reject_links(dest)
    with tempfile.TemporaryDirectory(prefix="pstack-fetch-") as tmp:
        clone = Path(tmp) / "src"
        got = checkout(pin["repo"], commit, clone)
        if got != commit:
            raise UpdateError(f"pinned commit {commit} but checked out {got}")
        src = _plugin_source(clone, pin["plugin_subdir"])
        dest.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".pstack-", dir=dest.parent) as scratch:
            staging = Path(scratch) / "new"
            # A second error during rollback must not let temporary cleanup delete the last good copy.
            previous = Path(scratch + ".previous")
            shutil.copytree(src, staging, ignore=_ignore, symlinks=True)
            _verify_install(staging, pin)
            (staging / COMMIT_FILE).write_text(commit + "\n", encoding="utf-8")
            if dest.exists():
                dest.rename(previous)
            try:
                staging.rename(dest)
            except BaseException:
                if previous.exists():
                    previous.replace(dest)
                raise
            if previous.exists():
                shutil.rmtree(previous)
    return "fetched"


# --- check ---------------------------------------------------------------------------------------------------

_VERSION = re.compile(r"^v?(\d+(?:\.\d+)*)$")


def version_key(tag: str) -> tuple[int, ...] | None:
    m = _VERSION.match(tag)  # release tags only: no -rc, -beta, ...
    return tuple(int(p) for p in m.group(1).split(".")) if m else None


def list_tags(repo: str) -> dict[str, str]:
    """tag -> commit sha (peeled for annotated tags)."""
    out = run_git(["ls-remote", "--tags", repo])
    tags: dict[str, str] = {}
    for line in out.splitlines():
        sha, _, ref = line.partition("\t")
        name = ref.removeprefix("refs/tags/")
        if name.endswith("^{}"):
            tags[name[:-3]] = sha
        else:
            tags.setdefault(name, sha)
    return tags


def newest_release(tags: dict[str, str]) -> str | None:
    keyed = [(k, t) for t in tags if (k := version_key(t))]
    return max(keyed)[1] if keyed else None


def compare_url(repo: str, old: str, new: str) -> str:
    return f"{repo.removesuffix('.git')}/compare/{old}...{new}"


def check_line(pin: dict[str, str], tags: dict[str, str]) -> str:
    newest = newest_release(tags)
    pinned_tag = pin.get("tag", "")
    pinned_key = version_key(pinned_tag)
    newer = (
        newest is not None
        and tags[newest] != pin["commit"]
        and (pinned_key is None or (version_key(newest) or ()) > pinned_key)
    )
    if newer:
        return f"pstack update available: {pinned_tag or pin['commit'][:12]} -> {newest} ({compare_url(pin['repo'], pinned_tag or pin['commit'], newest)})"  # noqa: E501
    return f"pstack up to date: {pinned_tag or 'untagged'} ({pin['commit'][:12]})"


# --- update --------------------------------------------------------------------------------------------------


def preview_update(pin: dict[str, str], ref: str) -> tuple[str, str, str, str, str]:
    """(new_sha, new_tag, compare_url, diff_stat, assets_sha256) for ref against the pin. Writes nothing."""
    with tempfile.TemporaryDirectory(prefix="pstack-update-") as tmp:
        clone = Path(tmp) / "src"
        run_git(["clone", "--quiet", pin["repo"], str(clone)])
        run_git(["-c", "advice.detachedHead=false", "checkout", "--quiet", ref], clone)
        new = run_git(["rev-parse", "HEAD"], clone)
        src = _plugin_source(clone, pin["plugin_subdir"])
        verify_layout(src)
        digest = _asset_digest(src)
        try:
            tag = run_git(["describe", "--tags", "--exact-match", "HEAD"], clone)
        except UpdateError:
            tag = ""
        try:
            stat = run_git(["diff", "--stat", pin["commit"], new, "--", pin["plugin_subdir"]], clone)
        except UpdateError as exc:
            raise UpdateError(f"pinned commit {pin['commit'][:12]} is not in the upstream history: {exc}") from exc
    old_label = pin.get("tag") or pin["commit"][:12]
    return new, tag, compare_url(pin["repo"], old_label, tag or new[:12]), stat, digest


def apply_pin(path: Path, pin: dict[str, str], commit: str, tag: str, today: str | None = None) -> None:
    updated = {**pin, "commit": commit, "tag": tag, "fetched": today or dt.date.today().isoformat()}
    path.write_text(render_pin(updated), encoding="utf-8")


# --- cli -----------------------------------------------------------------------------------------------------


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--pin-file", type=Path, default=PINNED, help=argparse.SUPPRESS)
    sub = parser.add_subparsers(dest="cmd", required=True)
    p_fetch = sub.add_parser("fetch", help="fetch the pinned plugin into DEST")
    p_fetch.add_argument("--dest", type=Path, default=DEFAULT_DEST)
    p_check = sub.add_parser("check", help="report whether a newer upstream release exists")
    p_check.add_argument("--out", type=Path, help="also write the line to this file")
    p_update = sub.add_parser("update", help="preview (and with --apply, write) a new pin")
    p_update.add_argument("--ref", required=True, help="tag or commit sha")
    p_update.add_argument("--apply", action="store_true", help="rewrite PINNED.toml")
    args = parser.parse_args(argv)

    try:
        pin = load_pin(args.pin_file)
        if args.cmd == "fetch":
            state = fetch(pin, args.dest.absolute())
            print(f"pstack {pin.get('tag', '')} ({pin['commit'][:12]}) {state} at {args.dest}")
            return 0
        if args.cmd == "check":
            try:
                line = check_line(pin, list_tags(pin["repo"]))
            except UpdateError as exc:
                line = f"pstack update check failed: {exc}"
            line = " ".join(line.split())
            print(line)
            if args.out:
                args.out.parent.mkdir(parents=True, exist_ok=True)
                args.out.write_text(line + "\n", encoding="utf-8")
            return 0
        new, tag, url, stat, digest = preview_update(pin, args.ref)
        print(f"{pin.get('tag') or pin['commit'][:12]} -> {tag or new[:12]}\n{url}\n")
        print(stat or "No changes under " + pin["plugin_subdir"])
        if not args.apply:
            print("\nDry run: PINNED.toml not changed. Re-run with --apply, then open a PR.")
            return 0
        apply_pin(args.pin_file, {**pin, "assets_sha256": digest}, new, tag)
        print(f"\nPINNED.toml now pins {tag or new[:12]} ({new}).")
        return 0
    except (UpdateError, OSError, ValueError) as exc:
        if args.cmd == "check":  # never fail a deploy for this
            print(f"pstack update check failed: {exc}")
            return 0
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
