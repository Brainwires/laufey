#!/usr/bin/env python3
# Copyright 2026 the Laufey authors. MIT license.
"""Unit tests for scripts/tag_reuse.py."""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tag_reuse  # noqa: E402

REPO = "Brainwires/laufey"


def full_jobs():
    jobs = [{"name": n, "conclusion": "success"} for n in tag_reuse.REQUIRED_JOBS]
    # Second x86_64 linux webview job (GTK 4).
    jobs.append({"name": "webview / x86_64-unknown-linux-gnu", "conclusion": "success"})
    return jobs


def full_artifacts():
    return [{"name": n, "expired": False} for n in tag_reuse.REQUIRED_ARTIFACTS]


def make_run(
    run_id=100,
    event="workflow_dispatch",
    branch="feat/child-webview-element-fullscreen",
    status="completed",
    conclusion="success",
    repo=REPO,
    head_repo=REPO,
    path=tag_reuse.WORKFLOW_PATH,
):
    return {
        "id": run_id,
        "event": event,
        "head_branch": branch,
        "head_sha": "a" * 40,
        "path": path,
        "status": status,
        "conclusion": conclusion,
        "repository": repo,
        "head_repository": head_repo,
    }


class TagReuseTest(unittest.TestCase):
    def test_reuses_exact_sha_full_matrix_run_on_tag(self):
        runs = [make_run(run_id=200), make_run(run_id=300)]
        rid, _ = tag_reuse.select_reusable_run(
            runs=runs,
            details_of=lambda _rid: {"jobs": full_jobs(), "artifacts": full_artifacts()},
            repo=REPO,
            own_run_id="999",
            require_artifacts=True,
        )
        self.assertEqual(rid, 300)

    def test_rejects_partial_linux_only_run(self):
        partial_jobs = [j for j in full_jobs() if "macos" not in j["name"]]
        rid, _ = tag_reuse.select_reusable_run(
            runs=[make_run(run_id=200)],
            details_of=lambda _rid: {"jobs": partial_jobs, "artifacts": full_artifacts()},
            repo=REPO,
            own_run_id="999",
            require_artifacts=True,
        )
        self.assertIsNone(rid)

    def test_rejects_missing_gtk4_second_linux_webview_job(self):
        jobs = [{"name": n, "conclusion": "success"} for n in tag_reuse.REQUIRED_JOBS]
        rid, _ = tag_reuse.select_reusable_run(
            runs=[make_run(run_id=200)],
            details_of=lambda _rid: {"jobs": jobs, "artifacts": full_artifacts()},
            repo=REPO,
            own_run_id="999",
            require_artifacts=True,
        )
        self.assertIsNone(rid)

    def test_rejects_expired_artifact_on_tag(self):
        arts = full_artifacts()
        arts[0]["expired"] = True
        rid, _ = tag_reuse.select_reusable_run(
            runs=[make_run(run_id=200)],
            details_of=lambda _rid: {"jobs": full_jobs(), "artifacts": arts},
            repo=REPO,
            own_run_id="999",
            require_artifacts=True,
        )
        self.assertIsNone(rid)

    def test_protected_push_reuses_without_requiring_artifacts(self):
        rid, _ = tag_reuse.select_reusable_run(
            runs=[make_run(run_id=200)],
            details_of=lambda _rid: {"jobs": full_jobs(), "artifacts": []},
            repo=REPO,
            own_run_id="999",
            require_artifacts=False,
        )
        self.assertEqual(rid, 200)

    def test_rejects_fork_and_pull_request_runs(self):
        fork_run = make_run(run_id=200, head_repo="someone/laufey")
        pr_run = make_run(run_id=201, event="pull_request")
        own_run = make_run(run_id=999)
        rid, _ = tag_reuse.select_reusable_run(
            runs=[fork_run, pr_run, own_run],
            details_of=lambda _rid: {"jobs": full_jobs(), "artifacts": full_artifacts()},
            repo=REPO,
            own_run_id="999",
            require_artifacts=True,
        )
        self.assertIsNone(rid)


if __name__ == "__main__":
    unittest.main()
