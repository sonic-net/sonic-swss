#!/usr/bin/env python3
"""Publish reviewed registry candidates for explicitly opted-in SONiC sources."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile

from registry_common import (
    PublicationPending, REGISTRY, clone, download_archive, git, read_file, require, run,
)


CONFIG = Path(__file__).with_name("registry-modules.json")


def configuration(module, repository):
    modules = json.loads(read_file(CONFIG))
    require(module in modules, "Module is not opted in to registry publication")
    config = modules[module]
    require(config["repository"] == repository, "Caller repository is not authorized for this module")
    require(config["adapter"] == "reviewed", "Unsupported registry packaging adapter")
    import registry_adapter
    return config, registry_adapter


def validate_run(config, commit, run_id):
    require(re.fullmatch(r"[0-9a-f]{40}", commit), "Expected full tested source SHA")
    require(re.fullmatch(r"[1-9][0-9]*", run_id), "Expected source CI run ID")
    result = json.loads(run("gh", "api", f"repos/{config['repository']}/actions/runs/{run_id}"))
    require(result["repository"]["full_name"] == config["repository"]
            and result["head_repository"]["full_name"] == config["repository"]
            and result["head_sha"] == commit and result["head_branch"] == config["branch"]
            and result["path"] == config["workflow"] and result["event"] == "push"
            and result["status"] == "completed" and result["conclusion"] == "success",
            "Publication requires successful upstream push CI for the exact source SHA")


def latest_successful_run(config):
    workflow = config["workflow"].rsplit("/", 1)[1]
    endpoint = (f"repos/{config['repository']}/actions/workflows/{workflow}/runs"
                f"?branch={config['branch']}&event=push&status=success&per_page=1")
    results = json.loads(run("gh", "api", endpoint))["workflow_runs"]
    return (results[0]["head_sha"], str(results[0]["id"])) if results else None


def pending_prs(module):
    prs = json.loads(run("gh", "pr", "list", "--repo", REGISTRY, "--state", "open",
                         "--limit", "1000", "--json", "number,url,changedFiles"))
    require(len(prs) < 1000, "Too many open registry PRs to check safely")
    pending = []
    for pr in prs:
        output = run(
            "gh", "api", f"repos/{REGISTRY}/pulls/{pr['number']}/files?per_page=100",
            "--paginate", "--jq", ".[] | @json",
        )
        files = [json.loads(line) for line in output.splitlines()]
        require(len(files) == pr["changedFiles"]
                and len({item["filename"] for item in files}) == len(files),
                f"Incomplete file listing for registry PR {pr['url']}; refusing to publish")
        if any(item.get(field, "").startswith("modules/" + module + "/")
               for item in files for field in ("filename", "previous_filename")):
            pending.append(pr["url"])
    return pending


def publication_body(registry, module, version, repository, commit, run_id, planner_command):
    templates = [registry / ".github/pull_request_template.md", registry / "pull_request_template.md"]
    directory = registry / ".github/PULL_REQUEST_TEMPLATE"
    if directory.is_dir():
        templates.extend(sorted(directory.glob("*.md")))
    template = next((read_file(path).decode() for path in templates if path.is_file()), "")
    return template + (
        f"\n\nRegister `{module}@{version}` from {repository}@{commit}.\n\n"
        f"Source CI passed: https://github.com/{repository}/actions/runs/{run_id}\n\n"
        "Retains reviewed source packaging and external-consumer validation.\n"
        f"Validation: `{planner_command}` - passed; selected every required architecture.\n"
        "Builds/tests have not run in this publisher; registry PR CI must pass before merge.\n"
        "Buildimage PRs may be opened independently; their existing CI gates merging.\n"
    )


def propose(registry, module, repository, commit, run_id, fork, name, email, dry_run=False):
    config, adapter = configuration(module, repository)
    validate_run(config, commit, run_id)
    require(re.fullmatch(r"[A-Za-z0-9-]+/sonic-bazel-registry", fork) and fork != REGISTRY,
            "Expected a bot fork of sonic-bazel-registry")
    try:
        version = adapter.published_version(registry, commit)
    except PublicationPending:
        pass
    else:
        adapter.recipe(registry, version)
        print("Already published: " + version)
        return
    pending = pending_prs(module)
    if pending:
        print("Waiting for existing registry PR(s): " + ", ".join(pending))
        return
    _, active = adapter.versions(registry)
    _, previous_source = adapter.recipe(registry, active[-1])
    previous_commit = previous_source["url"].rsplit("/", 1)[1].removesuffix(".tar.gz")
    comparison = json.loads(run("gh", "api", f"repos/{repository}/compare/{previous_commit}...{commit}"))
    if comparison["status"] in {"behind", "identical"}:
        print("Source commit is already superseded by the latest published release")
        return
    require(comparison["status"] == "ahead", "Source history diverged; manual packaging review is required")
    archive = download_archive({"url": f"https://github.com/{repository}/archive/{commit}.tar.gz"})
    old_archive = download_archive(previous_source)
    baseline = git(registry, "rev-parse", "HEAD")
    version = adapter.prepare_release(registry, commit, archive, old_archive)
    git(registry, "config", "user.name", name)
    git(registry, "config", "user.email", email)
    git(registry, "add", "--", "modules/" + module)
    git(registry, "commit", "--signoff", "-m", f"[{module}] Register {version}")
    head = git(registry, "rev-parse", "HEAD")
    with tempfile.TemporaryDirectory(prefix="registry-plan-") as temporary:
        plan = Path(temporary) / "plan.json"
        command = ("python3", "-B", "ci/registry_ci.py", "plan", "--base", baseline,
                   "--head", head, "--published", baseline, "--output", str(plan))
        run(*command, cwd=registry)
        jobs = json.loads(plan.read_bytes())["include"]
        require({job["architecture"] for job in jobs if job["module"] == module
                 and job["version"] == version} >= set(config["architectures"]),
                "Registry planner omitted required architecture validation")
    if dry_run:
        print("Dry run: prepared and planned " + version + "; no push or PR creation")
        return
    branch = "bazel-registry-" + module + "-" + commit[:12] + "-" + baseline[:12]
    remote = "https://github.com/" + fork + ".git"
    existing = git(registry, "ls-remote", remote, "refs/heads/" + branch)
    if existing:
        git(registry, "fetch", "--quiet", remote, "refs/heads/" + branch)
        require(git(registry, "rev-parse", "FETCH_HEAD^{tree}")
                == git(registry, "rev-parse", head + "^{tree}"),
                "Bot branch has different contents; refusing to overwrite it")
    else:
        git(registry, "-c", "credential.helper=", "-c", "credential.helper=!gh auth git-credential",
            "push", remote, "HEAD:refs/heads/" + branch)
    body = publication_body(registry, module, version, repository, commit, run_id, " ".join(command))
    print(run("gh", "pr", "create", "--repo", REGISTRY, "--base", "main",
              "--head", fork.split("/")[0] + ":" + branch,
              "--title", f"[{module}] Register {version}", "--body", body))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", required=True)
    parser.add_argument("--repository", required=True)
    parser.add_argument("--commit", default="")
    parser.add_argument("--source-run-id", default="")
    parser.add_argument("--fork", default="mssonicbld/sonic-bazel-registry")
    parser.add_argument("--name", default="Sonic Automation")
    parser.add_argument("--email", default="mssonicbld@users.noreply.github.com")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()
    try:
        config, _ = configuration(args.module, args.repository)
        require(bool(args.commit) == bool(args.source_run_id),
                "Supply both the source commit and CI run ID, or neither")
        if not args.commit:
            latest = latest_successful_run(config)
            if latest is None:
                print("No successful upstream push CI run is available")
                return 0
            args.commit, args.source_run_id = latest
        with tempfile.TemporaryDirectory(prefix="bazel-registry-") as temporary:
            registry = Path(temporary) / "registry"
            clone(REGISTRY, "main", registry)
            propose(registry, args.module, args.repository, args.commit, args.source_run_id,
                    args.fork, args.name, args.email, args.dry_run)
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError, tarfile.TarError) as error:
        print("Registry publication failed: " + str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
