"""Report one required status with different PR and merge-queue policies."""

import argparse
import json
import os
from pathlib import Path
import sys
import time
from urllib.parse import urlsplit


CONTEXT = "Merge readiness"
BASE_BRANCH = "master"
QUEUE_PREFIX = "refs/heads/gh-readonly-queue/master/"
PR_CHECKS = {
    "Azure.sonic-swss": None,
    "Azure.sonic-swss (Build amd64)": None,
    "Azure.sonic-swss (BuildArm arm64)": None,
    "Azure.sonic-swss (BuildArm armhf)": None,
    "Azure.sonic-swss (BuildDocker amd64)": None,
    "Azure.sonic-swss (Test vstest)": None,
    "EasyCLA": 17893,
    "Semgrep": 15368,
    "coverage.Azure.sonic-swss.vstest": 101482,
}
QUEUE_CHECKS = {
    "Bazel production (AMD64)": 15368,
    "Bazel production (ARM64)": 15368,
}
APP_LOGINS = {
    17893: "linux-foundation-easycla",
    15368: "github-actions",
    101482: "azure-pipelines-wrapper",
}
WORKFLOW_PATHS = {
    'Semgrep': (
        '/sonic-net/sonic-swss/actions/workflows/semgrep.yml'),
    'Bazel production (AMD64)': (
        '/sonic-net/sonic-swss/actions/workflows/bazel.yml'),
    'Bazel production (ARM64)': (
        '/sonic-net/sonic-swss/actions/workflows/bazel.yml'),
}
CONTEXT_FIELDS = """
nodes {
  __typename
  ... on CheckRun {
    databaseId name status conclusion
    checkSuite {
      app { databaseId }
      workflowRun { workflow { resourcePath } }
    }
  }
  ... on StatusContext {
    context state createdAt creator { __typename login }
  }
}
pageInfo { hasNextPage endCursor }
"""
COMMIT_FRAGMENT = """
fragment Checks on Commit {
  oid
  statusCheckRollup {
    contexts(first: 100) { """ + CONTEXT_FIELDS + """ }
  }
}
"""
PULLS_QUERY = """
query($owner: String!, $name: String!, $cursor: String, $base: String!) {
  repository(owner: $owner, name: $name) {
    pullRequests(first: 50, after: $cursor, states: OPEN, baseRefName: $base) {
      nodes {
        number headRefOid
        commits(last: 1) { nodes { commit { ...Checks } } }
        potentialMergeCommit { ...Checks }
      }
      pageInfo { hasNextPage endCursor }
    }
  }
}
""" + COMMIT_FRAGMENT
COMMIT_QUERY = """
query($owner: String!, $name: String!, $sha: GitObjectID!) {
  repository(owner: $owner, name: $name) {
    object(oid: $sha) { ...Checks }
  }
}
""" + COMMIT_FRAGMENT
MORE_CONTEXTS_QUERY = """
query($owner: String!, $name: String!, $sha: GitObjectID!, $cursor: String!) {
  repository(owner: $owner, name: $name) {
    object(oid: $sha) {
      ... on Commit {
        statusCheckRollup {
          contexts(first: 100, after: $cursor) { """ + CONTEXT_FIELDS + """ }
        }
      }
    }
  }
}
"""


class GitHub:
    def __init__(self):
        self.api = os.environ.get("GITHUB_API_URL", "https://api.github.com")
        self.graphql_url = os.environ.get(
            "GITHUB_GRAPHQL_URL", "https://api.github.com/graphql")
        self.repository = os.environ["GITHUB_REPOSITORY"]
        owner, name = self.repository.split("/")
        self.variables = {"owner": owner, "name": name}
        self.token = os.environ["GITHUB_TOKEN"]
        self.published = {}

    def request(self, url, data=None):
        parsed = urlsplit(url)
        if (parsed.scheme != "https" or not parsed.hostname or
                parsed.username is not None or parsed.password is not None or
                parsed.fragment):
            raise ValueError("Expected an HTTPS GitHub API URL")
        # Policy-only unit tests do not need the HTTP dependency.
        import requests

        with requests.request(
                "GET" if data is None else "POST", url,
                data=None if data is None else json.dumps(data).encode(),
                headers={
                    "Authorization": f"Bearer {self.token}",
                    "Accept": "application/vnd.github+json",
                    "Content-Type": "application/json",
                    "User-Agent": "SONiC-merge-readiness",
                    "X-GitHub-Api-Version": "2022-11-28",
                }, timeout=60, allow_redirects=False, verify=True) as response:
            if not 200 <= response.status_code < 300:
                raise RuntimeError(
                    f"GitHub API HTTP {response.status_code}: "
                    f"{response.reason}")
            return response.json()

    def graphql(self, query, **variables):
        result = self.request(self.graphql_url, {
            "query": query, "variables": {**self.variables, **variables},
        })
        if result.get("errors"):
            raise RuntimeError(f"GitHub GraphQL errors: {result['errors']}")
        return result["data"]["repository"]

    def contexts(self, commit):
        if not commit or not commit.get("statusCheckRollup"):
            return []
        connection = commit["statusCheckRollup"]["contexts"]
        contexts = list(connection["nodes"])
        while connection["pageInfo"]["hasNextPage"]:
            result = self.graphql(MORE_CONTEXTS_QUERY, sha=commit["oid"],
                                  cursor=connection["pageInfo"]["endCursor"])
            connection = result["object"]["statusCheckRollup"]["contexts"]
            contexts.extend(connection["nodes"])
        return contexts

    def pulls(self):
        cursor = None
        while True:
            connection = self.graphql(PULLS_QUERY, cursor=cursor,
                                      base=BASE_BRANCH)["pullRequests"]
            yield from connection["nodes"]
            if not connection["pageInfo"]["hasNextPage"]:
                return
            cursor = connection["pageInfo"]["endCursor"]

    def queue_shas(self):
        refs = self.request(
            f"{self.api}/repos/{self.repository}/git/matching-refs/"
            f"heads/gh-readonly-queue/{BASE_BRANCH}/")
        return {ref["object"]["sha"] for ref in refs
                if ref["ref"].startswith(QUEUE_PREFIX)}

    def target_shas(self):
        page = 1
        while True:
            pulls = self.request(
                f"{self.api}/repos/{self.repository}/pulls"
                f"?state=open&base={BASE_BRANCH}&per_page=100&page={page}")
            for pull in pulls:
                yield pull["head"]["sha"]
            if len(pulls) < 100:
                return
            page += 1

    def event_head_shas(self, event_name, event):
        repo_url = f"{self.api}/repos/{self.repository}"
        references = []
        if event_name == "pull_request_target":
            references = [event.get("pull_request") or {}]
        elif event_name in ("check_run", "workflow_run"):
            references = (event.get(event_name) or {}
                          ).get("pull_requests") or []
        found = False
        for pull in references:
            base = pull.get("base") or {}
            repository = base.get("repo") or {}
            if (base.get("ref") == BASE_BRANCH and
                    repository.get("full_name", self.repository) ==
                    self.repository and
                    repository.get("url", repo_url) == repo_url and
                    (pull.get("head") or {}).get("sha")):
                found = True
                yield pull["head"]["sha"]
        sha = changed_sha(event)
        if found or not sha or event_queue_sha(event_name, event):
            return
        page = 1
        while True:
            try:
                pulls = self.request(
                    f"{self.api}/repos/{self.repository}/commits/{sha}/pulls"
                    f"?per_page=100&page={page}")
            except Exception as error:
                print(f"Cannot discover event PR heads: {error}",
                      file=sys.stderr)
                return
            for pull in pulls:
                if (pull["state"] == "open" and
                        pull["base"]["ref"] == BASE_BRANCH and
                        sha in (pull["head"]["sha"],
                                pull.get("merge_commit_sha"))):
                    yield pull["head"]["sha"]
            if len(pulls) < 100:
                return
            page += 1

    def latest_queue_run(self, sha):
        runs = []
        page = 1
        while True:
            response = self.request(
                f"{self.api}/repos/{self.repository}/actions/workflows/"
                "bazel.yml/runs"
                f"?head_sha={sha}&event=merge_group&per_page=100&page={page}")
            if response.get("total_count", 0) > 1000:
                raise RuntimeError(
                    "Bazel run listing exceeds GitHub's filtered-run limit")
            runs.extend(
                run for run in response["workflow_runs"]
                if run["head_sha"] == sha and run["event"] == "merge_group" and
                run["path"].split("@", 1)[0] ==
                ".github/workflows/bazel.yml" and
                run["head_repository"]["full_name"] == self.repository)
            if len(response["workflow_runs"]) < 100:
                break
            page += 1
        return max(runs, key=queue_run_key) if runs else None

    def status_contexts(self, sha):
        contexts = []
        page = 1
        while True:
            statuses = self.request(
                f"{self.api}/repos/{self.repository}/commits/{sha}/statuses"
                f"?per_page=100&page={page}")
            for status in statuses:
                creator = status.get("creator") or {}
                contexts.append({
                    "__typename": "StatusContext",
                    "context": status["context"],
                    "state": status["state"].upper(),
                    "createdAt": status["created_at"],
                    "creator": {
                        "__typename": creator.get("type"),
                        "login": (
                            creator.get("login", "").removesuffix("[bot]")),
                    },
                })
            if len(statuses) < 100:
                return contexts
            page += 1

    def queue_result(self, sha, contexts, event):
        run = self.latest_queue_run(sha)
        event_run = event.get("workflow_run") or {}
        same_workflow = (run and event_run.get("workflow_id") is not None and
                         event_run["workflow_id"] == run["workflow_id"])
        bazel_event = (
            event_run.get("head_sha") == sha and
            event_run.get("event") == "merge_group" and
            ((event_run.get("path") or "").split("@", 1)[0] ==
             ".github/workflows/bazel.yml" or same_workflow))
        if bazel_event and (
                not run or (
                    (run["id"] != event_run["id"] or
                     run["run_attempt"] < event_run["run_attempt"]) and
                    queue_run_key(run) < queue_run_key(event_run))):
            return "pending", "Waiting for the latest Bazel run metadata"
        if not run or run["status"] != "completed":
            return "pending", "Waiting for the latest Bazel queue run"
        if run["conclusion"] != "success":
            return "failure", "Latest Bazel queue run did not succeed"
        jobs = []
        page = 1
        while True:
            response = self.request(
                f"{self.api}/repos/{self.repository}/actions/runs/"
                f"{run['id']}/jobs"
                f"?filter=latest&per_page=100&page={page}")
            jobs.extend(response["jobs"])
            if len(response["jobs"]) < 100:
                break
            page += 1
        checks = [{
            "__typename": "CheckRun", "databaseId": job["id"],
            "name": job["name"], "status": job["status"].upper(),
            "conclusion": (job["conclusion"] or "").upper(),
            "checkSuite": {
                "app": {"databaseId": 15368},
                "workflowRun": {"workflow": {
                    "resourcePath":
                    f"/{self.repository}/actions/workflows/bazel.yml"}},
            },
        } for job in jobs
            if job["run_id"] == run["id"] and job["head_sha"] == sha]
        latest = self.latest_queue_run(sha)
        fields = ("id", "run_attempt", "status", "conclusion")
        if not latest or any(latest[key] != run[key] for key in fields):
            return "pending", "Bazel run changed during reconciliation"
        return evaluate(
            checks + [item for item in contexts if item["__typename"]
                      == "StatusContext"],
            queue=True)

    def publish(self, sha, state, description, existing, dry_run):
        if self.published.get(sha) == state:
            return
        if not existing and sha not in self.published:
            try:
                existing = self.status_contexts(sha)
            except Exception as error:
                print(f"Cannot read current readiness on {sha}: {error}",
                      file=sys.stderr)
        current = matching(existing, CONTEXT, 15368)
        if sha not in self.published and any(
                item.get("state", "").lower() == state for item in current):
            self.published[sha] = state
            return
        print(f"{sha}: {state}: {description}", flush=True)
        if not dry_run:
            self.request(
                f"{self.api}/repos/{self.repository}/statuses/{sha}",
                {
                    "context": CONTEXT,
                    "state": state,
                    "description": description,
                    "target_url": (
                        f"{os.environ['GITHUB_SERVER_URL']}/"
                        f"{self.repository}"
                        f"/actions/runs/{os.environ['GITHUB_RUN_ID']}"),
                })
            self.published[sha] = state
            time.sleep(1)


def matching(contexts, name, app_id):
    checks = {}
    statuses = {}
    for item in contexts:
        if item["__typename"] == "CheckRun" and item["name"] == name:
            suite = item["checkSuite"]
            app = suite.get("app") or {}
            workflow = ((suite.get("workflowRun") or {}).get("workflow") or {})
            path = workflow.get("resourcePath")
            if name in WORKFLOW_PATHS and path != WORKFLOW_PATHS[name]:
                continue
            if app_id is None or app.get("databaseId") == app_id:
                producer = (app.get("databaseId"), path)
                if (producer not in checks or
                        item["databaseId"] > checks[producer]["databaseId"]):
                    checks[producer] = item
        elif item["__typename"] == "StatusContext" and item["context"] == name:
            creator = item.get("creator") or {}
            if app_id is None or (creator.get("__typename") == "Bot" and
                                  creator.get("login") == APP_LOGINS[app_id]):
                producer = (creator.get("__typename"), creator.get("login"))
                if (producer not in statuses or
                        item["createdAt"] > statuses[producer]["createdAt"]):
                    statuses[producer] = item
    return list(checks.values()) + [
        item for item in statuses.values()
        if name not in WORKFLOW_PATHS or item["state"].upper() != "SUCCESS"]


def result(item, queue):
    if item["__typename"] == "StatusContext":
        state = item["state"].lower()
        return (state if state in ("success", "failure", "pending")
                else "failure")
    if item["status"] != "COMPLETED":
        return "pending"
    passing = {"SUCCESS"} if queue else {"SUCCESS", "NEUTRAL", "SKIPPED"}
    return "success" if item["conclusion"] in passing else "failure"


def evaluate(head_contexts, merge_contexts=None, queue=False):
    requirements = QUEUE_CHECKS if queue else PR_CHECKS
    states = {}
    for name, app_id in requirements.items():
        selected = (matching(merge_contexts or [], name, app_id) or
                    matching(head_contexts, name, app_id))
        observed = [result(item, queue) for item in selected]
        states[name] = ("failure" if "failure" in observed else
                        "pending" if not observed or "pending" in observed
                        else "success")
    state = ("failure" if "failure" in states.values() else
             "pending" if "pending" in states.values() else "success")
    policy = "Bazel queue" if queue else "PR checks"
    counts = {value: list(states.values()).count(value)
              for value in ("success", "pending", "failure")}
    description = (f"{policy}: {counts['success']}/{len(states)} passed, "
                   f"{counts['pending']} pending, {counts['failure']} failed")
    return state, description


def event_queue_sha(event_name, event):
    if event_name == "workflow_run":
        run = event["workflow_run"]
        prefix = QUEUE_PREFIX.removeprefix("refs/heads/")
        if (run["event"] == "merge_group" and
                (run.get("head_branch") or "").startswith(prefix)):
            return run["head_sha"]
    return None


def changed_sha(event):
    return (event.get("sha") or
            (event.get("check_run") or {}).get("head_sha") or
            (event.get("workflow_run") or {}).get("head_sha"))


def queue_run_key(run):
    timestamp = run.get("run_started_at") or run["created_at"]
    # No completed success may hide an outstanding execution of this SHA.
    return (run["status"] != "completed", timestamp,
            run["id"], run["run_attempt"])


def reconcile(github, event_name, event, dry_run=False):
    errors = []
    queue_targets = set()
    event_sha = event_queue_sha(event_name, event)
    if event_sha:
        queue_targets.add(event_sha)

    def revoke(targets, error):
        errors.append(error)
        for sha in sorted(targets):
            try:
                github.publish(sha, "failure",
                               "Readiness reconciliation failed", [], dry_run)
            except Exception as write_error:
                print(f"Cannot revoke readiness on {sha}: {write_error}",
                      file=sys.stderr)

    failed_queues = set()
    for sha in sorted(queue_targets):
        try:
            github.publish(
                sha, "pending", "Rechecking required CI", [], dry_run)
        except Exception as error:
            failed_queues.add(sha)
            revoke({sha}, error)
    try:
        queue_targets.update(github.queue_shas())
    except Exception as error:
        errors.append(error)
    targets = set()
    metadata_error = None
    try:
        # This independent lookup can identify the event head even when the
        # repository-wide PR-list endpoint is unavailable.
        for sha in github.event_head_shas(event_name, event):
            targets.add(sha)
            if sha not in queue_targets:
                github.publish(
                    sha, "pending", "Rechecking required CI", [], dry_run)
        for sha in github.target_shas():
            targets.add(sha)
        if changed_sha(event) in targets:
            github.publish(changed_sha(event), "pending",
                           "Rechecking required CI", [], dry_run)
    except Exception as error:
        metadata_error = error
        revoke(targets - queue_targets, error)
    for sha in sorted(queue_targets - failed_queues):
        try:
            if sha in targets:
                raise RuntimeError("A PR head is also a merge-queue commit")
            if changed_sha(event) == sha and sha != event_sha:
                github.publish(sha, "pending",
                               "Rechecking required CI", [], dry_run)
            contexts = github.status_contexts(sha)
            state, description = github.queue_result(sha, contexts, event)
            github.publish(sha, state, description, contexts, dry_run)
        except Exception as error:
            revoke({sha}, error)

    if metadata_error is not None:
        raise errors[0]
    try:
        reports = {}
        pulls = list(github.pulls())
        for pull in pulls:
            targets.add(pull["headRefOid"])
            if pull["headRefOid"] in queue_targets:
                error = RuntimeError("A PR head is also a merge-queue commit")
                revoke({pull["headRefOid"]}, error)
                raise error
            commits = pull["commits"]["nodes"]
            if (not commits or
                    commits[-1]["commit"]["oid"] != pull["headRefOid"]):
                raise RuntimeError(
                    f"Inconsistent head commit for PR #{pull['number']}")
            head_contexts = github.contexts(commits[-1]["commit"])
            merge_contexts = github.contexts(pull["potentialMergeCommit"])
            state, description = evaluate(head_contexts, merge_contexts)
            reports.setdefault(pull["headRefOid"], []).append(
                (state, description, head_contexts))
        for sha in sorted(reports):
            entries = reports[sha]
            states = [entry[0] for entry in entries]
            state = ("failure" if "failure" in states else
                     "pending" if "pending" in states else "success")
            description = (entries[0][1] if len(entries) == 1 else
                           f"Combined {len(entries)} evaluations: {state}")
            contexts = [item for entry in entries for item in entry[2]]
            github.publish(sha, state, description, contexts, dry_run)
        print(f"Reconciled {len(pulls)} PRs and {len(queue_targets)} "
              "merge-queue commits.", flush=True)
    except Exception as error:
        revoke(targets - queue_targets, error)
    if errors:
        raise errors[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true",
                        help="Read checks without publishing statuses")
    args = parser.parse_args()
    event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text())
    reconcile(GitHub(), os.environ["GITHUB_EVENT_NAME"], event, args.dry_run)


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"merge_readiness: {error}", file=sys.stderr)
        raise SystemExit(1)
