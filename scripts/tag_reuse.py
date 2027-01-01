#!/usr/bin/env python3
# Copyright 2026 the Laufey authors. MIT license.
"""Reuse an exact-SHA green full-matrix CI run on `v*` tags and protected branch pushes.

When a full-matrix CI run of `.github/workflows/ci.yml` already passed on the exact
commit SHA (`SHA`) in the same repository (never a fork), re-running all 42 build and
E2E jobs on a `v*` tag push (or a fast-forward push to `development-denext` / `main`)
wastes ~35–40 minutes and compiles every C++/Rust host binary a second time.

On a `v*` tag: requires every required gate job AND all 18 non-expired `laufey-*`
archive artifacts on that exact-SHA run; `release` then downloads the 18 archives
directly from that run via `actions/download-artifact` (`run-id`) and publishes in ~1m.

On a `development-denext` / `main` push: requires every required gate job to have
passed on that exact-SHA run; skips the redundant build/test jobs cleanly.

Fail-closed: any missing job, expired artifact, untrusted ref, or GitHub API error
returns empty `reuse_run_id` so the workflow runs the full CI matrix as usual.
"""

import json
import os
import subprocess
import sys

WORKFLOW_FILE = "ci.yml"
WORKFLOW_PATH = ".github/workflows/ci.yml"

TRUSTED_BRANCHES = ("main", "development-denext", "denext/integration")
TRUSTED_BRANCH_PREFIXES = ("feat/", "fix/", "rel/", "train/")

# Every required passing job of a full-matrix ci.yml run (must all be `success`).
REQUIRED_JOBS = (
    "lint",
    "cargo audit",
    "cargo test (capi)",
    "ThreadSanitizer (backend-common)",
    "clipboard (headless sway + Xvfb)",
    "e2e / cef / x86_64-unknown-linux-gnu (Xvfb)",
    "native-e2e / cef sandbox modes / ubuntu-24.04",
    "cargo test (backend-winit-common) / macos-15",
    "cargo test (backend-winit-common) / ubuntu-22.04",
    "cargo test (backend-winit-common) / windows-latest",
    "passkeys (libwebauthn) / ubuntu-22.04",
    "passkeys (libwebauthn) / ubuntu-22.04-arm",
    "cef / aarch64-apple-darwin",
    "cef / aarch64-unknown-linux-gnu",
    "cef / x86_64-apple-darwin",
    "cef / x86_64-pc-windows-msvc",
    "cef / x86_64-unknown-linux-gnu",
    "webview / aarch64-apple-darwin",
    "webview / aarch64-pc-windows-msvc",
    "webview / aarch64-unknown-linux-gnu",
    "webview / x86_64-apple-darwin",
    "webview / x86_64-pc-windows-msvc",
    "webview / x86_64-unknown-linux-gnu",
    "winit / aarch64-apple-darwin",
    "winit / aarch64-pc-windows-msvc",
    "winit / aarch64-unknown-linux-gnu",
    "winit / x86_64-apple-darwin",
    "winit / x86_64-pc-windows-msvc",
    "winit / x86_64-unknown-linux-gnu",
    "native-e2e / cef / macos-15",
    "native-e2e / cef / ubuntu-22.04",
    "native-e2e / cef / ubuntu-22.04-arm",
    "native-e2e / cef / windows-latest",
    "native-e2e / webview / macos-15",
    "native-e2e / webview / ubuntu-22.04",
    "native-e2e / webview / ubuntu-24.04",
    "native-e2e / webview / windows-11-arm",
    "native-e2e / webview / windows-latest",
    "native-e2e / winit / macos-15",
    "native-e2e / winit / windows-latest",
)

# `webview / x86_64-unknown-linux-gnu` runs twice (GTK 3 + GTK 4), producing
# both `laufey-webview-x86_64-unknown-linux-gnu` and `-gtk4`.
REQUIRED_ARTIFACTS = (
    "laufey-cef-aarch64-apple-darwin",
    "laufey-cef-aarch64-unknown-linux-gnu",
    "laufey-cef-x86_64-apple-darwin",
    "laufey-cef-x86_64-pc-windows-msvc",
    "laufey-cef-x86_64-unknown-linux-gnu",
    "laufey-webview-aarch64-apple-darwin",
    "laufey-webview-aarch64-pc-windows-msvc",
    "laufey-webview-aarch64-unknown-linux-gnu",
    "laufey-webview-x86_64-apple-darwin",
    "laufey-webview-x86_64-pc-windows-msvc",
    "laufey-webview-x86_64-unknown-linux-gnu",
    "laufey-webview-x86_64-unknown-linux-gnu-gtk4",
    "laufey-winit-aarch64-apple-darwin",
    "laufey-winit-aarch64-pc-windows-msvc",
    "laufey-winit-aarch64-unknown-linux-gnu",
    "laufey-winit-x86_64-apple-darwin",
    "laufey-winit-x86_64-pc-windows-msvc",
    "laufey-winit-x86_64-unknown-linux-gnu",
)


def is_trusted_source_run(run, repo, own_run_id):
    """Whether `run` is a completed, green, same-repo ci.yml run eligible for reuse."""
    if str(run.get("id") or "") == str(own_run_id or ""):
        return False
    if run.get("repository") != repo or run.get("head_repository") != repo:
        return False
    if run.get("path") != WORKFLOW_PATH:
        return False
    if run.get("status") != "completed" or run.get("conclusion") != "success":
        return False
    event = run.get("event") or ""
    branch = run.get("head_branch") or ""
    if event not in ("push", "workflow_dispatch"):
        return False
    if branch in TRUSTED_BRANCHES or branch.startswith(TRUSTED_BRANCH_PREFIXES):
        return True
    if event == "push" and branch.startswith("v"):
        return True
    return False


def missing_required_jobs(jobs):
    """Required job names not satisfied by a `success` job in `jobs`."""
    passed = {}
    for job in jobs:
        if job.get("conclusion") == "success":
            name = job.get("name") or ""
            passed[name] = passed.get(name, 0) + 1
    missing = [name for name in REQUIRED_JOBS if passed.get(name, 0) < 1]
    # Both GTK 3 and GTK 4 x86_64 webview builds share this display name.
    if passed.get("webview / x86_64-unknown-linux-gnu", 0) < 2:
        if "webview / x86_64-unknown-linux-gnu" not in missing:
            missing.append("webview / x86_64-unknown-linux-gnu (x2: gtk3 + gtk4)")
    return missing


def missing_required_artifacts(artifacts):
    """Required release archive artifact names absent or expired."""
    live = {
        a.get("name")
        for a in artifacts
        if a.get("name") and not a.get("expired", False)
    }
    return [name for name in REQUIRED_ARTIFACTS if name not in live]


def select_reusable_run(runs, details_of, repo, own_run_id, require_artifacts):
    """Return `(run_id, reason)` for the newest eligible exact-SHA run, or `(None, reason)`."""
    candidates = [r for r in runs if is_trusted_source_run(r, repo, own_run_id)]
    candidates.sort(key=lambda r: int(r["id"]), reverse=True)
    if not candidates:
        return None, "no prior completed green ci.yml run on this commit"
    for run in candidates:
        run_id = run["id"]
        details = details_of(run_id)
        jobs = details.get("jobs") or []
        missing_jobs = missing_required_jobs(jobs)
        if missing_jobs:
            print(
                f"tag-reuse: skipping run {run_id}: missing passing jobs: "
                + ", ".join(missing_jobs[:6])
                + (f" (+{len(missing_jobs) - 6} more)" if len(missing_jobs) > 6 else ""),
                file=sys.stderr,
            )
            continue
        if require_artifacts:
            missing_arts = missing_required_artifacts(details.get("artifacts") or [])
            if missing_arts:
                print(
                    f"tag-reuse: skipping run {run_id}: missing live artifacts: "
                    + ", ".join(missing_arts[:6])
                    + (
                        f" (+{len(missing_arts) - 6} more)"
                        if len(missing_arts) > 6
                        else ""
                    ),
                    file=sys.stderr,
                )
                continue
        return run_id, f"reusing verified full-matrix run {run_id}"
    return None, "no prior run satisfied all required jobs and live artifacts"


def gh_json_lines(args):
    out = subprocess.check_output(["gh", "api", *args], text=True)
    return [json.loads(line) for line in out.splitlines() if line.strip()]


def fetch_runs(repo, sha):
    return gh_json_lines(
        [
            "--paginate",
            f"repos/{repo}/actions/workflows/{WORKFLOW_FILE}/runs?head_sha={sha}&per_page=100",
            "--jq",
            ".workflow_runs[] | {id, event, head_branch, head_sha, path, status,"
            " conclusion, repository: .repository.full_name,"
            " head_repository: .head_repository.full_name}",
        ]
    )


def fetch_details(repo, run_id, need_artifacts):
    jobs = gh_json_lines(
        [
            "--paginate",
            f"repos/{repo}/actions/runs/{run_id}/jobs?filter=latest&per_page=100",
            "--jq",
            ".jobs[] | {name, conclusion}",
        ]
    )
    artifacts = []
    if need_artifacts:
        artifacts = gh_json_lines(
            [
                "--paginate",
                f"repos/{repo}/actions/runs/{run_id}/artifacts?per_page=100",
                "--jq",
                ".artifacts[] | {name, expired}",
            ]
        )
    return {"jobs": jobs, "artifacts": artifacts}


def main():
    env = os.environ
    ref = env.get("GITHUB_REF", "")
    event = env.get("GITHUB_EVENT_NAME", "")
    is_tag = ref.startswith("refs/tags/v")
    is_protected_push = event == "push" and ref in (
        "refs/heads/development-denext",
        "refs/heads/main",
    )
    out_path = env.get("GITHUB_OUTPUT")

    def emit(run_id):
        val = str(run_id) if run_id else ""
        if out_path:
            with open(out_path, "a", encoding="utf-8") as f:
                f.write(f"reuse_run_id={val}\n")
        print(f"reuse_run_id={val}")

    if not is_tag and not is_protected_push:
        print(f"tag-reuse: disabled for event={event!r} ref={ref!r}")
        emit("")
        return 0

    repo = env["REPO"]
    sha = env["SHA"]
    own_run_id = env.get("RUN_ID", "")
    try:
        runs = fetch_runs(repo, sha)
        run_id, reason = select_reusable_run(
            runs=runs,
            details_of=lambda rid: fetch_details(repo, rid, is_tag),
            repo=repo,
            own_run_id=own_run_id,
            require_artifacts=is_tag,
        )
        print(f"tag-reuse: {reason}")
        emit(run_id)
    except Exception as exc:  # noqa: BLE001 - fail closed
        print(f"tag-reuse: lookup failed ({exc}); running full CI", file=sys.stderr)
        emit("")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
