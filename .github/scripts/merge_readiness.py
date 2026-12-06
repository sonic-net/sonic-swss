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
        refs = self.request(f"{self.api}/repos/{self.repository}/git/matching-refs/"
                            f"heads/gh-readonly-queue/{BASE_BRANCH}/")
        return {ref["object"]["sha"] for ref in refs if ref["ref"].startswith(QUEUE_PREFIX)}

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

    def publish(self, sha, state, description, existing, dry_run):
        current = matching(existing, CONTEXT, 15368)
        if self.published.get(sha) == state:
            return
        if sha not in self.published and any(
                item.get("state", "").lower() == state for item in current):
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
            if name in WORKFLOW_PATHS and item["state"].upper() == "SUCCESS":
                continue
            creator = item.get("creator") or {}
            if app_id is None or (creator.get("__typename") == "Bot" and
                                  creator.get("login") == APP_LOGINS[app_id]):
                producer = (creator.get("__typename"), creator.get("login"))
                if (producer not in statuses or
                        item["createdAt"] > statuses[producer]["createdAt"]):
                    statuses[producer] = item
    return list(checks.values()) + list(statuses.values())


def result(item, queue):
    if item["__typename"] == "StatusContext":
        state = item["state"].lower()
        return state if state in ("success", "failure", "pending") else "failure"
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
                        "pending" if not observed or "pending" in observed else "success")
    state = ("failure" if "failure" in states.values() else
             "pending" if "pending" in states.values() else "success")
    policy = "Bazel queue" if queue else "PR checks"
    counts = {value: list(states.values()).count(value) for value in ("success", "pending", "failure")}
    description = (f"{policy}: {counts['success']}/{len(states)} passed, "
                   f"{counts['pending']} pending, {counts['failure']} failed")
    return state, description


def event_queue_sha(event_name, event):
    if event_name == "workflow_run":
        run = event["workflow_run"]
        if (run["event"] == "merge_group" and
                (run.get("head_branch") or "").startswith(QUEUE_PREFIX.removeprefix("refs/heads/"))):
            return run["head_sha"]
    return None


def reconcile(github, event_name, event, dry_run=False):
    targets = set()
    event_sha = event_queue_sha(event_name, event)
    if event_sha:
        targets.add(event_sha)
    pull_event = event.get("pull_request") or {}
    if (event_name == "pull_request_target" and
            (pull_event.get("base") or {}).get("ref") == BASE_BRANCH):
        targets.add(pull_event["head"]["sha"])
    try:
        for sha in sorted(targets):
            github.publish(
                sha, "pending", "Rechecking required CI", [], dry_run)
        # Discover SHAs without check fields, so a failed CI query can revoke
        # existing success on every known PR head and queue commit.
        for sha in github.target_shas():
            targets.add(sha)
        queue_shas = github.queue_shas()
        if event_sha:
            queue_shas.add(event_sha)
        targets.update(queue_shas)
        changed_sha = (
            event.get("sha") or
            (event.get("check_run") or {}).get("head_sha") or
            (event.get("workflow_run") or {}).get("head_sha"))
        if changed_sha in targets:
            github.publish(changed_sha, "pending",
                           "Rechecking required CI", [], dry_run)
        reports = {}

        def collect(sha, state, description, contexts):
            targets.add(sha)
            reports.setdefault(sha, []).append(
                (state, description, contexts))

        for sha in sorted(queue_shas):
            commit = github.graphql(COMMIT_QUERY, sha=sha)["object"]
            if not commit or commit["oid"] != sha:
                raise RuntimeError(f"Missing merge-queue commit {sha}")
            contexts = github.contexts(commit)
            state, description = evaluate(contexts, queue=True)
            collect(sha, state, description, contexts)
        pulls = list(github.pulls())
        for pull in pulls:
            targets.add(pull["headRefOid"])
            commits = pull["commits"]["nodes"]
            if (not commits or
                    commits[-1]["commit"]["oid"] != pull["headRefOid"]):
                raise RuntimeError(
                    f"Inconsistent head commit for PR "
                    f"#{pull['number']}")
            head_contexts = github.contexts(commits[-1]["commit"])
            merge = pull["potentialMergeCommit"]
            merge_contexts = github.contexts(merge)
            state, description = evaluate(head_contexts, merge_contexts)
            collect(pull["headRefOid"], state, description, head_contexts)
        for sha in sorted(
                reports, key=lambda value: (value not in queue_shas, value)):
            entries = reports[sha]
            states = [entry[0] for entry in entries]
            state = ("failure" if "failure" in states else
                     "pending" if "pending" in states else "success")
            description = (entries[0][1] if len(entries) == 1 else
                           f"Combined {len(entries)} evaluations: {state}")
            contexts = [item for entry in entries for item in entry[2]]
            github.publish(sha, state, description, contexts, dry_run)
        print(f"Reconciled {len(pulls)} PRs and {len(queue_shas)} "
              "merge-queue commits.", flush=True)
    except Exception:
        for sha in sorted(targets):
            try:
                github.publish(sha, "failure",
                               "Readiness reconciliation failed", [], dry_run)
            except Exception as error:
                print(f"Cannot revoke readiness on {sha}: {error}",
                      file=sys.stderr)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true", help="Read checks without publishing statuses")
    args = parser.parse_args()
    event = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text())
    reconcile(GitHub(), os.environ["GITHUB_EVENT_NAME"], event, args.dry_run)


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"merge_readiness: {error}", file=sys.stderr)
        raise SystemExit(1)
