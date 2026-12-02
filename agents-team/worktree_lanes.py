#!/usr/bin/env python3
"""Zero-dependency CLI for planning, inspecting, and preparing git worktree lanes."""

from __future__ import annotations

import argparse
import functools
import json
import os
import subprocess
import sys
from collections import defaultdict, deque
from pathlib import Path
from typing import Any


WILDCARD_CHARS = set("*?[")


def normalize_pattern(raw: str) -> str:
    """Normalize a path or glob pattern to POSIX-style relative form."""
    text = raw.strip().replace("\\", "/")
    while text.startswith("./"):
        text = text[2:]
    while "//" in text:
        text = text.replace("//", "/")
    if text != "/" and text.endswith("/"):
        text = text[:-1]
    return text


def has_wildcards(pattern: str) -> bool:
    return any(ch in WILDCARD_CHARS for ch in pattern)


def _segment_pair_overlaps(seg_a: str, seg_b: str) -> bool:
    """Return True if any non-empty single path segment matches both glob segments."""

    @functools.lru_cache(maxsize=None)
    def match(i: int, j: int, consumed: bool) -> bool:
        if i == len(seg_a) and j == len(seg_b):
            return consumed
        if i < len(seg_a) and seg_a[i] == "*":
            if match(i + 1, j, consumed):
                return True
            if j < len(seg_b):
                if seg_b[j] == "*":
                    if match(i, j + 1, consumed):
                        return True
                    if not consumed and match(i, j, True):
                        return True
                else:
                    if match(i, j + 1, True):
                        return True
            return False
        if j < len(seg_b) and seg_b[j] == "*":
            if match(i, j + 1, consumed):
                return True
            if i < len(seg_a):
                if match(i + 1, j, True):
                    return True
            return False
        if i == len(seg_a) or j == len(seg_b):
            return False
        ca, cb = seg_a[i], seg_b[j]
        if ca == "?" or cb == "?" or ca == cb:
            return match(i + 1, j + 1, True)
        return False

    return match(0, 0, False)


def _glob_segments_overlap(segs_a: list[str], segs_b: list[str]) -> bool:
    """Return True if any concrete path matches both segment-level glob patterns."""

    @functools.lru_cache(maxsize=None)
    def dp(i: int, j: int) -> bool:
        if i == len(segs_a) and j == len(segs_b):
            return True
        if i < len(segs_a) and segs_a[i] == "**":
            if dp(i + 1, j):
                return True
            if j < len(segs_b) and dp(i, j + 1):
                return True
            return False
        if j < len(segs_b) and segs_b[j] == "**":
            if dp(i, j + 1):
                return True
            if i < len(segs_a) and dp(i + 1, j):
                return True
            return False
        if i == len(segs_a) or j == len(segs_b):
            return False
        if _segment_pair_overlaps(segs_a[i], segs_b[j]):
            return dp(i + 1, j + 1)
        return False

    return dp(0, 0)


def patterns_overlap(raw_a: str, raw_b: str) -> bool:
    """Determine whether two write-surface paths or globs can match a common file."""
    a = normalize_pattern(raw_a)
    b = normalize_pattern(raw_b)
    if not a or not b:
        return False
    if a == b:
        return True
    if a in (".", "**", "*") or b in (".", "**", "*"):
        return True

    # Treat directory/path prefixes without wildcards as containing descendants.
    if not has_wildcards(a) and (b.startswith(a + "/") or _glob_segments_overlap(a.split("/") + ["**"], b.split("/"))):
        return True
    if not has_wildcards(b) and (a.startswith(b + "/") or _glob_segments_overlap(a.split("/"), b.split("/") + ["**"])):
        return True

    return _glob_segments_overlap(a.split("/"), b.split("/"))


def detect_cycles(lane_ids: list[str], deps: dict[str, list[str]]) -> list[list[str]]:
    """Return detected dependency cycles as lists of lane IDs."""
    state: dict[str, int] = {lid: 0 for lid in lane_ids}  # 0=unvisited, 1=visiting, 2=done
    stack: list[str] = []
    cycles: list[list[str]] = []

    def dfs(node: str) -> None:
        state[node] = 1
        stack.append(node)
        for dep in deps.get(node, []):
            if dep not in state:
                continue
            if state[dep] == 1:
                idx = stack.index(dep)
                cycles.append(stack[idx:] + [dep])
            elif state[dep] == 0:
                dfs(dep)
        stack.pop()
        state[node] = 2

    for lid in lane_ids:
        if state[lid] == 0:
            dfs(lid)
    return cycles


def compute_ancestors(lane_ids: list[str], deps: dict[str, list[str]]) -> dict[str, set[str]]:
    """Compute transitive dependency ancestors for every lane."""
    ancestors: dict[str, set[str]] = {}
    for lid in lane_ids:
        visited: set[str] = set()
        queue = deque(deps.get(lid, []))
        while queue:
            curr = queue.popleft()
            if curr in visited or curr not in deps:
                continue
            visited.add(curr)
            for nxt in deps.get(curr, []):
                if nxt not in visited:
                    queue.append(nxt)
        ancestors[lid] = visited
    return ancestors


def compute_waves(lane_ids: list[str], deps: dict[str, list[str]]) -> list[list[str]]:
    """Group acyclic lanes into topological execution waves."""
    in_degree: dict[str, int] = {lid: 0 for lid in lane_ids}
    children: dict[str, list[str]] = defaultdict(list)
    for lid in lane_ids:
        for dep in deps.get(lid, []):
            if dep in in_degree:
                in_degree[lid] += 1
                children[dep].append(lid)

    ready = [lid for lid in lane_ids if in_degree[lid] == 0]
    waves: list[list[str]] = []
    while ready:
        waves.append(list(ready))
        next_ready: list[str] = []
        for lid in ready:
            for child in children[lid]:
                in_degree[child] -= 1
                if in_degree[child] == 0:
                    next_ready.append(child)
        ready = next_ready
    return waves


def validate_lanes(payload: Any) -> dict[str, Any]:
    """Validate a lane matrix payload and return a structured result."""
    errors: list[str] = []
    warnings: list[str] = []

    if isinstance(payload, dict) and isinstance(payload.get("lanes"), list):
        raw_lanes = payload["lanes"]
    elif isinstance(payload, list):
        raw_lanes = payload
    else:
        return {
            "ok": False,
            "errors": ["Lane file must be a JSON object with a 'lanes' array or a top-level array."],
            "warnings": [],
            "overlaps": [],
            "cycles": [],
            "waves": [],
            "lane_count": 0,
        }

    if not raw_lanes:
        errors.append("Lane list is empty; define at least one lane.")

    lane_ids: list[str] = []
    seen_ids: set[str] = set()
    lanes_by_id: dict[str, dict[str, Any]] = {}
    deps: dict[str, list[str]] = {}
    writes: dict[str, list[str]] = {}

    for idx, entry in enumerate(raw_lanes):
        if not isinstance(entry, dict):
            errors.append(f"Lane at index {idx} must be a JSON object.")
            continue
        lid = str(entry.get("id", "")).strip()
        if not lid:
            errors.append(f"Lane at index {idx} is missing a non-empty 'id'.")
            continue
        if lid in seen_ids:
            errors.append(f"Duplicate lane id '{lid}'.")
            continue
        seen_ids.add(lid)
        lane_ids.append(lid)
        lanes_by_id[lid] = entry

        raw_deps = entry.get("depends_on", [])
        if not isinstance(raw_deps, list) or not all(isinstance(d, str) for d in raw_deps):
            errors.append(f"Lane '{lid}' field 'depends_on' must be a list of lane id strings.")
            deps[lid] = []
        else:
            deps[lid] = [d.strip() for d in raw_deps if d.strip()]

        raw_writes = entry.get("write_surfaces", entry.get("writes", []))
        if not isinstance(raw_writes, list) or not all(isinstance(w, str) for w in raw_writes):
            errors.append(f"Lane '{lid}' field 'write_surfaces' must be a list of path/glob strings.")
            writes[lid] = []
        else:
            writes[lid] = [normalize_pattern(w) for w in raw_writes if w.strip()]

        raw_cmds = entry.get("acceptance_commands", entry.get("acceptance", []))
        if not isinstance(raw_cmds, list) or not [c for c in raw_cmds if isinstance(c, str) and c.strip()]:
            errors.append(f"Lane '{lid}' must define at least one non-empty command in 'acceptance_commands'.")

    for lid in lane_ids:
        for dep in deps[lid]:
            if dep not in seen_ids:
                errors.append(f"Lane '{lid}' depends on unknown lane '{dep}'.")
            if dep == lid:
                errors.append(f"Lane '{lid}' cannot depend on itself.")

    cycles = detect_cycles(lane_ids, deps)
    for cycle in cycles:
        errors.append(f"Cyclic dependency detected: {' -> '.join(cycle)}.")

    ancestors = compute_ancestors(lane_ids, deps)
    overlaps: list[dict[str, str]] = []
    for i in range(len(lane_ids)):
        for j in range(i + 1, len(lane_ids)):
            la = lane_ids[i]
            lb = lane_ids[j]
            # Sequential lanes (one transitively depends on the other) do not run concurrently.
            if la in ancestors[lb] or lb in ancestors[la]:
                continue
            for pa in writes[la]:
                for pb in writes[lb]:
                    if patterns_overlap(pa, pb):
                        overlaps.append(
                            {
                                "lane_a": la,
                                "pattern_a": pa,
                                "lane_b": lb,
                                "pattern_b": pb,
                            }
                        )
                        errors.append(
                            f"Overlapping write surfaces between parallel lanes '{la}' ({pa}) and '{lb}' ({pb})."
                        )

    waves = compute_waves(lane_ids, deps) if not cycles else []
    if len(lane_ids) > 5:
        warnings.append(f"Plan defines {len(lane_ids)} lanes; consider keeping concurrent panes at 5 or fewer.")

    return {
        "ok": len(errors) == 0,
        "lane_count": len(lane_ids),
        "waves": waves,
        "overlaps": overlaps,
        "cycles": cycles,
        "errors": errors,
        "warnings": warnings,
    }


def cmd_plan(args: argparse.Namespace) -> int:
    lane_path = Path(args.lanes)
    if not lane_path.is_file():
        msg = f"Lane file not found: {lane_path}"
        if args.json:
            print(json.dumps({"ok": False, "errors": [msg]}, indent=2))
        else:
            print(f"ERROR: {msg}", file=sys.stderr)
        return 1

    try:
        payload = json.loads(lane_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        msg = f"Invalid JSON in {lane_path}: {exc}"
        if args.json:
            print(json.dumps({"ok": False, "errors": [msg]}, indent=2))
        else:
            print(f"ERROR: {msg}", file=sys.stderr)
        return 1

    result = validate_lanes(payload)
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        status_label = "PASS" if result["ok"] else "FAIL"
        print(f"Lane plan validation: {status_label} ({result['lane_count']} lanes)")
        if result["waves"]:
            print("\nExecution waves:")
            for idx, wave in enumerate(result["waves"], start=1):
                print(f"  Wave {idx}: {', '.join(wave)}")
        if result["warnings"]:
            print("\nWarnings:")
            for warn in result["warnings"]:
                print(f"  - {warn}")
        if result["errors"]:
            print("\nErrors:")
            for err in result["errors"]:
                print(f"  - {err}")

    return 0 if result["ok"] else 1


def run_git(git_args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", *git_args],
        cwd=str(cwd),
        text=True,
        capture_output=True,
        check=False,
    )


def parse_worktree_porcelain(output: str) -> list[dict[str, Any]]:
    entries: list[dict[str, Any]] = []
    current: dict[str, Any] = {}
    for line in output.splitlines():
        if not line.strip():
            if current:
                entries.append(current)
                current = {}
            continue
        parts = line.split(" ", 1)
        key = parts[0]
        val = parts[1] if len(parts) > 1 else ""
        if key == "worktree":
            if current:
                entries.append(current)
            current = {
                "path": val,
                "head": None,
                "branch": None,
                "bare": False,
                "detached": False,
                "locked": False,
                "prunable": False,
            }
        elif key == "HEAD":
            current["head"] = val
        elif key == "branch":
            prefix = "refs/heads/"
            current["branch"] = val[len(prefix):] if val.startswith(prefix) else val
        elif key == "bare":
            current["bare"] = True
        elif key == "detached":
            current["detached"] = True
        elif key == "locked":
            current["locked"] = True
        elif key == "prunable":
            current["prunable"] = True
    if current:
        entries.append(current)
    return entries


def cmd_status(args: argparse.Namespace) -> int:
    cwd = Path(args.cwd).resolve()
    if not cwd.exists():
        msg = f"Directory does not exist: {cwd}"
        if args.json:
            print(json.dumps({"ok": False, "error": msg, "worktrees": []}, indent=2))
        else:
            print(f"ERROR: {msg}", file=sys.stderr)
        return 1

    proc = run_git(["worktree", "list", "--porcelain"], cwd)
    if proc.returncode != 0:
        msg = proc.stderr.strip() or "Failed to run git worktree list."
        if args.json:
            print(json.dumps({"ok": False, "error": msg, "worktrees": []}, indent=2))
        else:
            print(f"ERROR: {msg}", file=sys.stderr)
        return 1

    worktrees = parse_worktree_porcelain(proc.stdout)
    for wt in worktrees:
        wt_path = Path(wt["path"])
        wt["exists"] = wt_path.exists()
        if wt["bare"] or not wt["exists"]:
            wt["dirty"] = False
            wt["changed_files"] = 0
            continue
        st = run_git(["status", "--porcelain"], wt_path)
        if st.returncode == 0:
            lines = [ln for ln in st.stdout.splitlines() if ln.strip()]
            wt["dirty"] = len(lines) > 0
            wt["changed_files"] = len(lines)
        else:
            wt["dirty"] = None
            wt["changed_files"] = None

    if args.json:
        print(json.dumps({"ok": True, "cwd": str(cwd), "worktrees": worktrees}, indent=2))
    else:
        print(f"Active git worktrees ({len(worktrees)}):")
        for wt in worktrees:
            ref = wt["branch"] or ("DETACHED" if wt["detached"] else "BARE")
            if wt["bare"]:
                state = "bare"
            elif not wt["exists"]:
                state = "missing"
            elif wt["dirty"]:
                state = f"dirty ({wt['changed_files']} files)"
            else:
                state = "clean"
            head_short = (wt["head"] or "")[:8]
            print(f"  - {wt['path']} | branch: {ref} | head: {head_short} | status: {state}")

    return 0


def cmd_prepare(args: argparse.Namespace) -> int:
    cwd = Path(args.cwd).resolve()
    branch = args.branch.strip()
    target_path = args.path.strip()
    base = args.base.strip()
    cmd = ["git", "worktree", "add", "-b", branch, target_path, base]
    cmd_str = " ".join(cmd)

    result: dict[str, Any] = {
        "ok": True,
        "dry_run": bool(args.dry_run),
        "executed": False,
        "cwd": str(cwd),
        "branch": branch,
        "path": target_path,
        "base": base,
        "command": cmd,
        "command_str": cmd_str,
    }

    if args.dry_run:
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print(f"[dry-run] Would execute in {cwd}:")
            print(f"  {cmd_str}")
        return 0

    if not cwd.exists():
        result["ok"] = False
        result["error"] = f"Working directory does not exist: {cwd}"
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print(f"ERROR: {result['error']}", file=sys.stderr)
        return 1

    resolved_target = (cwd / target_path).resolve() if not os.path.isabs(target_path) else Path(target_path)
    if resolved_target.exists():
        result["ok"] = False
        result["error"] = f"Target worktree path already exists: {resolved_target}"
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            print(f"ERROR: {result['error']}", file=sys.stderr)
        return 1

    proc = run_git(["worktree", "add", "-b", branch, target_path, base], cwd)
    result["executed"] = True
    result["returncode"] = proc.returncode
    result["stdout"] = proc.stdout.strip()
    result["stderr"] = proc.stderr.strip()
    result["ok"] = proc.returncode == 0

    if args.json:
        print(json.dumps(result, indent=2))
    else:
        if result["ok"]:
            print(f"Created worktree at {target_path} on branch '{branch}' from '{base}'.")
            if result["stdout"]:
                print(result["stdout"])
        else:
            print(f"ERROR: {result['stderr'] or 'git worktree add failed.'}", file=sys.stderr)

    return 0 if result["ok"] else 1


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="worktree_lanes.py",
        description="Validate parallel lane matrices and manage isolated git worktrees.",
    )
    sub = parser.add_subparsers(dest="subcommand", required=True)

    p_plan = sub.add_parser("plan", help="Validate a lane matrix JSON file.")
    p_plan.add_argument("--lanes", required=True, help="Path to lane matrix JSON file.")
    p_plan.add_argument("--json", action="store_true", help="Emit machine-readable JSON output.")
    p_plan.set_defaults(func=cmd_plan)

    p_status = sub.add_parser("status", help="Inspect active git worktrees and dirty status.")
    p_status.add_argument("--cwd", default=".", help="Repository directory (default: current directory).")
    p_status.add_argument("--json", action="store_true", help="Emit machine-readable JSON output.")
    p_status.set_defaults(func=cmd_status)

    p_prepare = sub.add_parser("prepare", help="Preview or create an isolated git worktree.")
    p_prepare.add_argument("--branch", required=True, help="New branch name for the worktree.")
    p_prepare.add_argument("--path", required=True, help="Target directory path for the worktree.")
    p_prepare.add_argument("--base", default="HEAD", help="Base git ref (default: HEAD).")
    p_prepare.add_argument("--cwd", default=".", help="Repository directory (default: current directory).")
    p_prepare.add_argument(
        "--dry-run",
        action="store_true",
        help="Print the git worktree command without executing it.",
    )
    p_prepare.add_argument("--json", action="store_true", help="Emit machine-readable JSON output.")
    p_prepare.set_defaults(func=cmd_prepare)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
