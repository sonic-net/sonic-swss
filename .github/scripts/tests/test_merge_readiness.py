"""Exercise the distinct PR and merge-queue policies without GitHub writes."""

import importlib.util
from pathlib import Path
import unittest
from unittest.mock import Mock, patch


SPEC = importlib.util.spec_from_file_location(
    "merge_readiness", Path(__file__).resolve().parents[1] / "merge_readiness.py")
gate = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(gate)


def check(name, conclusion="SUCCESS", app_id=15368,
          identifier=1, status="COMPLETED"):
    workflow = (
        {"resourcePath": gate.WORKFLOW_PATHS[name]}
        if name in gate.WORKFLOW_PATHS else None)
    return {"__typename": "CheckRun", "name": name, "status": status,
            "conclusion": conclusion, "databaseId": identifier,
            "checkSuite": {"app": {"databaseId": app_id},
                           "workflowRun": {"workflow": workflow}}}


def status(name, state="SUCCESS",
           creator="linux-foundation-easycla", kind="Bot"):
    return {"__typename": "StatusContext", "context": name, "state": state,
            "createdAt": "2026-12-01T00:00:00Z",
            "creator": {"__typename": kind, "login": creator}}


def passing_pr():
    return [status(name) if name == "EasyCLA" else check(name, app_id=app_id or 9426)
            for name, app_id in gate.PR_CHECKS.items()]


def passing_queue():
    return [check(name) for name in gate.QUEUE_CHECKS]


def commit(sha, contexts):
    return {"oid": sha, "statusCheckRollup": {"contexts": {
        "nodes": contexts, "pageInfo": {"hasNextPage": False, "endCursor": None},
    }}}


def client():
    github = Mock()
    github.event_head_shas.return_value = []
    github.target_shas.return_value = []
    github.status_contexts.return_value = passing_queue()
    github.queue_result.side_effect = (
        lambda sha, contexts, event: gate.evaluate(contexts, queue=True))
    return github


class PolicyTest(unittest.TestCase):
    def test_pr_does_not_require_or_wait_for_bazel(self):
        contexts = passing_pr() + [check(name, "FAILURE")
                                   for name in gate.QUEUE_CHECKS]
        self.assertEqual(gate.evaluate(contexts)[0], "success")
        self.assertEqual(gate.evaluate(passing_pr())[0], "success")

    def test_queue_requires_only_successful_bazel_jobs(self):
        contexts = passing_queue() + [check("Azure.sonic-swss", "FAILURE"),
                                      status("EasyCLA", "FAILURE")]
        self.assertEqual(gate.evaluate(contexts, queue=True)[0], "success")
        self.assertEqual(gate.evaluate(
            passing_queue()[:1], queue=True)[0], "pending")
        for conclusion in ("FAILURE", "CANCELLED",
                           "TIMED_OUT", "SKIPPED", "NEUTRAL"):
            with self.subTest(conclusion=conclusion):
                contexts = passing_queue()
                contexts[0]["conclusion"] = conclusion
                self.assertEqual(gate.evaluate(
                    contexts, queue=True)[0], "failure")

    def test_every_existing_pr_requirement_is_preserved(self):
        for index, name in enumerate(gate.PR_CHECKS):
            with self.subTest(check=name):
                contexts = passing_pr()
                contexts.pop(index)
                self.assertEqual(gate.evaluate(contexts)[0], "pending")
                contexts = passing_pr()
                if name == "EasyCLA":
                    contexts[index]["state"] = "FAILURE"
                else:
                    contexts[index]["conclusion"] = "FAILURE"
                self.assertEqual(gate.evaluate(contexts)[0], "failure")

    def test_expected_apps_and_bot_identity_are_enforced(self):
        for name in ("EasyCLA", "Semgrep", "coverage.Azure.sonic-swss.vstest"):
            with self.subTest(check=name):
                contexts = [item for item in passing_pr()
                            if item.get("name", item.get("context")) != name]
                contexts += [check(name, app_id=999),
                             status(name, creator="someone-else")]
                self.assertEqual(gate.evaluate(contexts)[0], "pending")
        contexts = [item for item in passing_pr(
        ) if item.get("context") != "EasyCLA"]
        contexts.append(status("EasyCLA", kind="User"))
        self.assertEqual(gate.evaluate(contexts)[0], "pending")

    def test_newest_attempt_replaces_old_success(self):
        contexts = passing_queue()
        contexts.append(check(contexts[0]["name"], identifier=2,
                              conclusion=None, status="IN_PROGRESS"))
        self.assertEqual(gate.evaluate(contexts, queue=True)[0], "pending")
        contexts[-1]["status"] = "COMPLETED"
        contexts[-1]["conclusion"] = "FAILURE"
        self.assertEqual(gate.evaluate(contexts, queue=True)[0], "failure")

    def test_check_and_commit_status_with_same_name_must_both_pass(self):
        contexts = passing_pr() + \
            [status("Azure.sonic-swss", "FAILURE", creator="azure")]
        self.assertEqual(gate.evaluate(contexts)[0], "failure")

    def test_test_merge_results_take_precedence_per_requirement(self):
        merge = [check("Semgrep", "FAILURE")]
        self.assertEqual(gate.evaluate(passing_pr(), merge)[0], "failure")
        head = passing_pr()
        head.append(check("Semgrep", "FAILURE", identifier=2))
        self.assertEqual(gate.evaluate(head, [check("Semgrep")])[0], "success")

    def test_pr_accepts_native_skipped_and_neutral_conclusions(self):
        for conclusion in ("SKIPPED", "NEUTRAL"):
            contexts = passing_pr()
            contexts[0]["conclusion"] = conclusion
            self.assertEqual(gate.evaluate(contexts)[0], "success")

    def test_independent_producer_cannot_mask_an_azure_failure(self):
        contexts = passing_pr()
        contexts[0]["conclusion"] = "FAILURE"
        contexts.append(check("Azure.sonic-swss", app_id=15368, identifier=2))
        self.assertEqual(gate.evaluate(contexts)[0], "failure")
        contexts.append(check("Azure.sonic-swss", app_id=9426, identifier=3))
        self.assertEqual(gate.evaluate(contexts)[0], "success")

    def test_unrelated_workflow_cannot_supply_the_queue_check(self):
        contexts = passing_queue()
        contexts[0]["conclusion"] = "FAILURE"
        unrelated = check(contexts[0]["name"], identifier=2)
        unrelated["checkSuite"]["workflowRun"]["workflow"]["resourcePath"] = (
            "/sonic-net/sonic-swss/actions/workflows/unrelated.yml")
        self.assertEqual(gate.evaluate(
            contexts + [unrelated], queue=True)[0], "failure")
        self.assertEqual(gate.evaluate([unrelated], queue=True)[0], "pending")

    def test_latest_unproven_status_cannot_supply_the_gate(self):
        name = next(iter(gate.QUEUE_CHECKS))
        old = status(name, "FAILURE", creator="github-actions")
        new = status(name, "SUCCESS", creator="github-actions")
        new["createdAt"] = "2026-12-02T00:00:00Z"
        self.assertEqual(
            gate.evaluate(passing_queue() + [old, new], queue=True)[0],
            "success")
        self.assertEqual(
            gate.evaluate([old, new], queue=True)[0], "pending")


class ReconciliationTest(unittest.TestCase):
    def test_pr_and_queue_statuses_are_published_on_their_own_shas(self):
        github = client()
        github.target_shas.return_value = []
        github.pulls.return_value = [{
            "number": 123, "headRefOid": "pr-head",
            "commits": {"nodes": [{"commit": commit("pr-head", passing_pr())}]},
            "potentialMergeCommit": None,
        }]
        github.queue_shas.return_value = {"queue-head"}
        github.graphql.return_value = {
            "object": commit("queue-head", passing_queue())}
        github.contexts.side_effect = lambda value: (
            value["statusCheckRollup"]["contexts"]["nodes"] if value else [])
        gate.reconcile(github, "schedule", {}, dry_run=True)
        self.assertEqual([(call.args[0], call.args[1])
                          for call in github.publish.call_args_list],
                         [("queue-head", "success"), ("pr-head", "success")])
        self.assertTrue(all(call.args[-1]
                        for call in github.publish.call_args_list))

    def test_workflow_event_is_handled_before_queue_ref_is_visible(self):
        github = client()
        github.target_shas.return_value = []
        github.pulls.return_value = []
        github.queue_shas.return_value = set()
        github.graphql.return_value = {
            "object": commit("new-queue-head", passing_queue())}
        github.contexts.return_value = passing_queue()
        gate.reconcile(github, "workflow_run", {"workflow_run": {
            "event": "merge_group", "head_sha": "new-queue-head",
            "head_branch": "gh-readonly-queue/master/pr-123-test",
        }})
        self.assertEqual(
            github.publish.call_args.args[:2], ("new-queue-head", "success"))

    def test_queue_workflow_completion_uses_queue_sha_not_a_pr_head(self):
        event = {"workflow_run": {"event": "merge_group", "head_sha": "queue",
                                  "head_branch": "gh-readonly-queue/master/pr-123-test"}}
        self.assertEqual(gate.event_queue_sha("workflow_run", event), "queue")
        event["workflow_run"]["event"] = "pull_request"
        self.assertIsNone(gate.event_queue_sha("workflow_run", event))

    def test_inconsistent_pr_snapshot_cannot_publish_success(self):
        github = client()
        github.target_shas.return_value = []
        github.pulls.return_value = [{
            "number": 123, "headRefOid": "new-head",
            "commits": {"nodes": [{"commit": commit("old-head", passing_pr())}]},
        }]
        github.queue_shas.return_value = set()
        with self.assertRaisesRegex(RuntimeError, "Inconsistent head"):
            gate.reconcile(github, "schedule", {})
        self.assertEqual(
            github.publish.call_args.args[:2], ("new-head", "failure"))

    def test_shared_head_uses_worst_result_from_each_test_merge(self):
        for other_state in ("FAILURE", "IN_PROGRESS"):
            github = client()
            github.target_shas.return_value = ["head"]
            github.queue_shas.return_value = set()
            failed = passing_pr()
            failed[0]["conclusion"] = other_state
            if other_state == "IN_PROGRESS":
                failed[0]["status"] = other_state
            github.pulls.return_value = [{
                "number": number, "headRefOid": "head",
                "commits": {
                    "nodes": [{"commit": commit("head", passing_pr())}]},
                "potentialMergeCommit": commit(sha, checks),
            } for number, sha, checks in (
                (1, "merge-a", failed), (2, "merge-b", passing_pr()))]
            github.contexts.side_effect = lambda value: (
                value["statusCheckRollup"]["contexts"]["nodes"]
                if value else [])
            gate.reconcile(github, "schedule", {})
            published = [call.args[:2]
                         for call in github.publish.call_args_list]
            expected = "failure" if other_state == "FAILURE" else "pending"
            self.assertEqual(published, [("head", expected)])

    def test_ci_read_error_revokes_all_discovered_shas(self):
        github = client()
        github.target_shas.return_value = ["head"]
        github.queue_shas.return_value = {"queue"}
        github.status_contexts.side_effect = RuntimeError(
            "CI query unavailable")
        github.pulls.side_effect = RuntimeError("CI query unavailable")
        with self.assertRaisesRegex(RuntimeError, "CI query unavailable"):
            gate.reconcile(github, "schedule", {})
        self.assertEqual(
            {call.args[:2]
             for call in github.publish.call_args_list},
            {("head", "failure"), ("queue", "failure")})

    def test_unrelated_pr_error_does_not_revoke_passing_queue(self):
        github = client()
        github.target_shas.return_value = ["head"]
        github.queue_shas.return_value = {"queue"}
        github.pulls.side_effect = RuntimeError("PR read failed")
        with self.assertRaisesRegex(RuntimeError, "PR read failed"):
            gate.reconcile(github, "schedule", {})
        self.assertEqual(
            [call.args[:2] for call in github.publish.call_args_list],
            [("queue", "success"), ("head", "failure")])

    def test_queue_errors_are_isolated_per_commit(self):
        github = client()
        github.queue_shas.return_value = {"queue-a", "queue-b"}
        github.pulls.return_value = []

        def read(sha):
            if sha == "queue-a":
                raise RuntimeError("Queue read failed")
            return passing_queue()

        github.status_contexts.side_effect = read
        with self.assertRaisesRegex(RuntimeError, "Queue read failed"):
            gate.reconcile(github, "schedule", {})
        self.assertEqual(
            [call.args[:2] for call in github.publish.call_args_list],
            [("queue-a", "failure"), ("queue-b", "success")])

    def test_overlapping_pr_and_queue_policies_cannot_publish_success(self):
        github = client()
        github.target_shas.return_value = ["queue"]
        github.queue_shas.return_value = {"queue"}
        github.pulls.return_value = []
        with self.assertRaisesRegex(RuntimeError, "also a merge-queue"):
            gate.reconcile(github, "schedule", {})
        self.assertEqual(
            [call.args[:2] for call in github.publish.call_args_list],
            [("queue", "failure")])


class GitHubTest(unittest.TestCase):
    def setUp(self):
        sleep = patch.object(gate.time, "sleep")
        sleep.start()
        self.addCleanup(sleep.stop)
        with patch.dict("os.environ", {"GITHUB_REPOSITORY": "sonic-net/sonic-swss",
                                       "GITHUB_TOKEN": "test-token"}):
            self.github = gate.GitHub()

    def test_test_merge_event_maps_to_head_before_pr_list_error(self):
        self.github.request = Mock(return_value=[{
            "state": "open", "base": {"ref": "master"},
            "head": {"sha": "head"}, "merge_commit_sha": "merge",
        }])
        self.github.queue_shas = Mock(return_value=set())
        self.github.target_shas = Mock(
            side_effect=RuntimeError("PR discovery failed"))
        self.github.publish = Mock()
        with self.assertRaisesRegex(RuntimeError, "PR discovery failed"):
            gate.reconcile(self.github, "status", {"sha": "merge"})
        self.assertEqual(
            [call.args[:2] for call in self.github.publish.call_args_list],
            [("head", "failure")])

    def test_check_event_head_survives_discovery_outage(self):
        self.github.request = Mock(
            side_effect=RuntimeError("Metadata unavailable"))
        self.github.queue_shas = Mock(return_value=set())
        self.github.target_shas = Mock(
            side_effect=RuntimeError("PR discovery failed"))
        self.github.publish = Mock()
        event = {"check_run": {"head_sha": "merge", "pull_requests": [{
            "head": {"sha": "head"}, "base": {"ref": "master"},
        }]}}
        with self.assertRaisesRegex(RuntimeError, "PR discovery failed"):
            gate.reconcile(self.github, "check_run", event)
        self.assertEqual(
            [call.args[:2] for call in self.github.publish.call_args_list],
            [("head", "failure")])

    def test_unfinished_queue_attempt_cannot_reuse_old_success(self):
        run = {
            "id": 2, "run_attempt": 2, "status": "in_progress",
            "created_at": "2026-12-01T00:00:00Z",
            "run_started_at": "2026-12-02T00:00:00Z",
            "conclusion": None, "head_sha": "queue", "event": "merge_group",
            "path": ".github/workflows/bazel.yml",
            "head_repository": {"full_name": self.github.repository},
        }
        self.github.request = Mock(return_value={"workflow_runs": [run]})
        self.assertEqual(
            self.github.queue_result("queue", passing_queue(), {})[0],
            "pending")

    def test_queue_attempt_change_while_reading_jobs_is_pending(self):
        run = {
            "id": 2, "workflow_id": 1, "run_attempt": 1,
            "created_at": "2026-12-01T00:00:00Z",
            "run_started_at": "2026-12-01T00:00:00Z",
            "status": "completed", "conclusion": "success",
            "head_sha": "queue", "event": "merge_group",
            "path": ".github/workflows/bazel.yml",
            "head_repository": {"full_name": self.github.repository},
        }
        jobs = [{
            "id": number, "run_id": 2, "head_sha": "queue", "name": name,
            "status": "completed", "conclusion": "success",
        } for number, name in enumerate(gate.QUEUE_CHECKS)]
        self.github.request = Mock(side_effect=[
            {"workflow_runs": [run]}, {"jobs": jobs},
            {"workflow_runs": [{**run, "run_attempt": 2,
                                "status": "in_progress", "conclusion": None}]},
        ])
        self.assertEqual(
            self.github.queue_result("queue", passing_queue(), {})[0],
            "pending")

    def test_paginated_prs_and_contexts_are_not_dropped(self):
        self.github.graphql = Mock(side_effect=[
            {"pullRequests": {"nodes": [{"number": 1}],
                              "pageInfo": {"hasNextPage": True, "endCursor": "next-pr"}}},
            {"pullRequests": {"nodes": [{"number": 2}],
                              "pageInfo": {"hasNextPage": False, "endCursor": None}}},
        ])
        self.assertEqual(list(self.github.pulls()), [
                         {"number": 1}, {"number": 2}])
        self.assertEqual(
            self.github.graphql.call_args.kwargs["cursor"], "next-pr")
        value = commit("head", [check("unrelated")])
        value["statusCheckRollup"]["contexts"]["pageInfo"] = {
            "hasNextPage": True, "endCursor": "next-check"}
        extra = commit("head", [check("Semgrep")])
        self.github.graphql = Mock(return_value={"object": extra})
        self.github.status_contexts = Mock(return_value=[])
        self.assertEqual([item["name"] for item in self.github.contexts(value)],
                         ["unrelated", "Semgrep"])
        self.assertEqual(
            self.github.graphql.call_args.kwargs["cursor"], "next-check")

    def test_status_history_retains_independent_producer_failure(self):
        latest = status("Azure.sonic-swss", creator="producer-a")
        failed = status("Azure.sonic-swss", "FAILURE", creator="producer-b")
        self.github.status_contexts = Mock(return_value=[latest, failed])
        contexts = self.github.contexts(
            commit("head", passing_pr() + [latest]))
        self.assertEqual(gate.evaluate(contexts)[0], "failure")

    def test_queue_discovery_failure_does_not_publish_pr_success(self):
        github = client()
        github.target_shas.return_value = ["head"]
        github.queue_shas.side_effect = RuntimeError("Queue discovery failed")
        github.pulls.return_value = [{
            "number": 1, "headRefOid": "head",
            "commits": {"nodes": [{"commit": commit("head", passing_pr())}]},
            "potentialMergeCommit": None,
        }]
        with self.assertRaisesRegex(RuntimeError, "Queue discovery failed"):
            gate.reconcile(github, "schedule", {})
        self.assertEqual(
            [call.args[:2] for call in github.publish.call_args_list],
            [("head", "failure")])

    def test_successful_targeted_event_does_not_write_transient_pending(self):
        github = client()
        github.target_shas.return_value = ["head"]
        github.event_head_shas.return_value = ["head"]
        github.queue_shas.return_value = set()
        github.pulls.return_value = [{
            "number": 1, "headRefOid": "head",
            "commits": {"nodes": [{"commit": commit("head", passing_pr())}]},
            "potentialMergeCommit": None,
        }]
        github.contexts.side_effect = lambda value: (
            value["statusCheckRollup"]["contexts"]["nodes"] if value else [])
        gate.reconcile(github, "status", {"sha": "head"})
        self.assertEqual(
            [call.args[:2] for call in github.publish.call_args_list],
            [("head", "success")])

    def test_partial_graphql_errors_cannot_be_treated_as_success(self):
        self.github.request = Mock(return_value={"data": {"repository": {}},
                                                 "errors": [{"message": "unavailable"}]})
        with self.assertRaisesRegex(RuntimeError, "GraphQL errors"):
            self.github.graphql("query")

    def test_dry_run_and_unchanged_status_do_not_write(self):
        self.github.request = Mock()
        self.github.status_contexts = Mock(return_value=[])
        self.github.publish("head", "success", "passed", [], dry_run=True)
        existing = [status(gate.CONTEXT, creator="github-actions")]
        self.github.publish("head", "success", "passed",
                            existing, dry_run=False)
        self.github.request.assert_not_called()

    def test_pending_is_published_and_stale_observation_cannot_hide_completion(
            self):
        self.github.request = Mock()
        self.github.status_contexts = Mock(return_value=[])
        with patch.dict("os.environ", {"GITHUB_SERVER_URL": "https://github.com",
                                       "GITHUB_RUN_ID": "123"}):
            self.github.publish("head", "pending",
                                "waiting", [], dry_run=False)
            self.github.publish(
                "head", "success", "passed",
                [status(gate.CONTEXT, creator="github-actions")],
                dry_run=False)
        self.assertEqual(
            [call.args[1]["state"]
             for call in self.github.request.call_args_list],
            ["pending", "success"])

    def test_existing_pending_preserves_completion(self):
        self.github.request = Mock()
        pending = status(gate.CONTEXT, "PENDING", creator="github-actions")
        self.github.status_contexts = Mock(return_value=[pending])
        with patch.dict("os.environ", {
                "GITHUB_SERVER_URL": "https://github.com",
                "GITHUB_RUN_ID": "123"}):
            for _ in range(2):
                self.github.publish("head", "pending", "waiting", [], False)
            self.github.request.assert_not_called()
            self.github.publish(
                "head", "success", "passed",
                [status(gate.CONTEXT, creator="github-actions")], False)
        self.assertEqual(
            self.github.request.call_args.args[1]["state"], "success")

    def test_failed_or_pending_rerun_revokes_a_passing_gate(self):
        self.github.request = Mock()
        existing = [status(gate.CONTEXT, creator="github-actions")]
        with patch.dict("os.environ", {
                "GITHUB_SERVER_URL": "https://github.com",
                "GITHUB_RUN_ID": "123"}):
            for state in ("failure", "pending"):
                self.github.publish("head", state, "rerun",
                                    existing, dry_run=False)
                payload = self.github.request.call_args.args[1]
                self.assertEqual(payload["state"], state)
                self.assertEqual(payload["context"], gate.CONTEXT)


if __name__ == "__main__":
    unittest.main()
