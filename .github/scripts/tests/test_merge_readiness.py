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


class ReconciliationTest(unittest.TestCase):
    def test_pr_and_queue_statuses_are_published_on_their_own_shas(self):
        github = Mock()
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
        github = Mock()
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
        github = Mock()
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
            github = Mock()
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
        github = Mock()
        github.target_shas.return_value = ["head"]
        github.queue_shas.return_value = {"queue"}
        github.graphql.side_effect = RuntimeError("CI query unavailable")
        with self.assertRaisesRegex(RuntimeError, "CI query unavailable"):
            gate.reconcile(github, "schedule", {})
        self.assertEqual(
                         {call.args[:2]
                          for call in github.publish.call_args_list},
                         {("head", "failure"), ("queue", "failure")})


class GitHubTest(unittest.TestCase):
    def setUp(self):
        sleep = patch.object(gate.time, "sleep")
        sleep.start()
        self.addCleanup(sleep.stop)
        with patch.dict("os.environ", {"GITHUB_REPOSITORY": "sonic-net/sonic-swss",
                                       "GITHUB_TOKEN": "test-token"}):
            self.github = gate.GitHub()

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
        self.assertEqual([item["name"] for item in self.github.contexts(value)],
                         ["unrelated", "Semgrep"])
        self.assertEqual(
            self.github.graphql.call_args.kwargs["cursor"], "next-check")

    def test_partial_graphql_errors_cannot_be_treated_as_success(self):
        self.github.request = Mock(return_value={"data": {"repository": {}},
                                                 "errors": [{"message": "unavailable"}]})
        with self.assertRaisesRegex(RuntimeError, "GraphQL errors"):
            self.github.graphql("query")

    def test_dry_run_and_unchanged_status_do_not_write(self):
        self.github.request = Mock()
        self.github.publish("head", "success", "passed", [], dry_run=True)
        existing = [status(gate.CONTEXT, creator="github-actions")]
        self.github.publish("head", "success", "passed",
                            existing, dry_run=False)
        self.github.request.assert_not_called()

    def test_pending_is_published_and_stale_observation_cannot_hide_completion(
            self):
        self.github.request = Mock()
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
