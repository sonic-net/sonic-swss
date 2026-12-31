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
    PublicationPending, REGISTRY, clone, download_archive, git, json_bytes, module_version,
    read_file, require, run,
)


CONFIG = Path(__file__).with_name("registry-modules.json")


def configuration(module, repository):
    modules = json.loads(read_file(CONFIG))
    require(module in modules, "Module is not opted in to registry publication")
    config = modules[module]
    require(config["repository"] == repository, "Caller repository is not authorized for this module")
    require(config["adapter"] == "reviewed", "Unsupported registry packaging adapter")
    import registry_adapter
    require(len(modules) == 1 and registry_adapter.MODULE == module
            and registry_adapter.UPSTREAM == repository,
            "Repository adapter must match its sole opted-in module")
    return config, registry_adapter


def validate_run(config, commit, run_id):
    require(re.fullmatch(r"[0-9a-f]{40}", commit), "Expected full tested source SHA")
    require(re.fullmatch(r"[1-9][0-9]*", run_id), "Expected source CI run ID")
    result = json.loads(run("gh", "api", f"repos/{config['repository']}/actions/runs/{run_id}"))
    require(isinstance(result, dict)
            and (result.get("repository") or {}).get("full_name") == config["repository"]
            and (result.get("head_repository") or {}).get("full_name") == config["repository"]
            and result.get("head_sha") == commit and result.get("head_branch") == config["branch"]
            and result.get("path") == config["workflow"] and result.get("event") == "push"
            and result.get("status") == "completed" and result.get("conclusion") == "success",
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


def propose(registry, module, repository, commit, run_id, fork, name, email,
            dry_run=False, plan_dir=None):
    if plan_dir is not None:
        require(not plan_dir.exists() or
                (plan_dir.is_dir() and not plan_dir.is_symlink() and not any(plan_dir.iterdir())),
                "Plan output directory must be empty")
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
    previous_commit = adapter.source_commit(previous_source, active[-1])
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
    require(git(registry, "rev-parse", "HEAD") == head
            and not git(registry, "status", "--porcelain", "--untracked-files=no"),
            "Registry planner modified the candidate")
    require(dry_run or plan_dir is not None, "Prepare a read-only plan before publishing")
    if plan_dir is not None:
        plan_dir.mkdir(parents=True, exist_ok=True)
        git(registry, "bundle", "create", str(plan_dir / "candidate.bundle"), baseline + "..HEAD")
        (plan_dir / "proposal.json").write_bytes(json_bytes({
            "module": module, "repository": repository, "commit": commit, "run_id": run_id,
            "baseline": baseline, "head": head, "tree": git(registry, "rev-parse", head + "^{tree}"),
            "version": version, "jobs": jobs, "planner_command": " ".join(command),
        }))
    print("Prepared and planned " + version + "; no push or PR creation")


def fresh_baseline(module, baseline):
    pending = pending_prs(module)
    if pending:
        print("Waiting for existing registry PR(s): " + ", ".join(pending))
        return False
    remote = json.loads(run("gh", "api", f"repos/{REGISTRY}/git/ref/heads/main"))
    if remote["object"]["sha"] != baseline:
        print("Registry main advanced during planning; defer to the next reconciliation")
        return False
    return True


def validate_candidate(registry, proposal, config, module, repository):
    baseline, head, version = (proposal[key] for key in ("baseline", "head", "version"))
    require(re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:\.sonic\.[0-9]+|-[0-9a-f]{40})", version),
            "Unsupported planned release version")
    require("-" not in version or version.rsplit("-", 1)[1] == proposal["commit"],
            "Planned version differs from tested upstream commit")
    require(git(registry, "rev-list", "--parents", "-n", "1", head).split() == [head, baseline],
            "Candidate parent differs from the planned baseline")
    require(git(registry, "rev-parse", head + "^{tree}") == proposal["tree"],
            "Candidate tree differs from the validated plan")
    prefix = "modules/" + module + "/"
    release = prefix + version + "/"
    changes = git(registry, "diff", "--no-renames", "--name-status", baseline, head).splitlines()
    require(changes and all(
        line == "M\t" + prefix + "metadata.json" or
        (line.startswith("A\t" + release) and "\\" not in line and ".." not in line.split("/"))
        for line in changes), "Candidate modifies existing releases or unrelated registry files")
    entries = git(registry, "ls-tree", "-r", head, "--", release).splitlines()
    require(entries and all(line.startswith(("100644 blob ", "100755 blob ")) for line in entries),
            "Candidate contains links or unsupported file types")
    before = json.loads(git(registry, "show", baseline + ":" + prefix + "metadata.json"))
    after = json.loads(git(registry, "show", head + ":" + prefix + "metadata.json"))
    require(version not in before["versions"]
            and after == dict(before, versions=before["versions"] + [version]),
            "Candidate must append exactly one immutable registry release")
    source = json.loads(git(registry, "show", head + ":" + release + "source.json"))
    require(source.get("url") == f"https://github.com/{repository}/archive/{proposal['commit']}.tar.gz"
            and source.get("strip_prefix") == module + "-" + proposal["commit"],
            "Candidate source differs from tested upstream commit")
    require(module_version(git(registry, "show", head + ":" + release + "MODULE.bazel"), module) == version,
            "Candidate module identity differs from the plan")
    presubmit = json.loads(git(registry, "show", head + ":" + release + "presubmit.json"))
    require(set(presubmit["architectures"]) == set(config["architectures"]),
            "Candidate architectures differ from reviewed configuration")
    require({job["architecture"] for job in proposal["jobs"]
             if job["module"] == module and job["version"] == version} >= set(config["architectures"]),
            "Planned candidate lacks required architecture validation")


def publish_plan(registry, plan_dir, module, repository, fork, expected_commit="", expected_run_id=""):
    config, _ = configuration(module, repository)
    proposal = json.loads(read_file(plan_dir / "proposal.json"))
    require(proposal["module"] == module and proposal["repository"] == repository,
            "Plan belongs to a different source module")
    for key in ("baseline", "head", "tree", "commit"):
        require(re.fullmatch(r"[0-9a-f]{40}", proposal[key]), "Invalid planned " + key)
    commit, run_id = proposal["commit"], proposal["run_id"]
    require((not expected_commit or expected_commit == commit)
            and (not expected_run_id or expected_run_id == run_id), "Plan differs from triggering source CI")
    validate_run(config, commit, run_id)
    require(re.fullmatch(r"[A-Za-z0-9-]+/sonic-bazel-registry", fork) and fork != REGISTRY,
            "Expected a bot fork of sonic-bazel-registry")
    baseline, head, version = (proposal[key] for key in ("baseline", "head", "version"))
    if git(registry, "rev-parse", "HEAD") != baseline or not fresh_baseline(module, baseline):
        print("Plan no longer matches the current registry baseline")
        return
    git(registry, "fetch", "--quiet", str(plan_dir / "candidate.bundle"), "HEAD")
    require(git(registry, "rev-parse", "FETCH_HEAD") == head, "Bundle differs from the planned commit")
    validate_candidate(registry, proposal, config, module, repository)
    git(registry, "checkout", "--quiet", "--detach", head)
    branch = "bazel-registry-" + module + "-" + commit[:12] + "-" + baseline[:12]
    remote = "https://github.com/" + fork + ".git"
    existing = git(registry, "ls-remote", remote, "refs/heads/" + branch)
    if existing:
        git(registry, "fetch", "--quiet", remote, "refs/heads/" + branch)
        require(git(registry, "rev-parse", "FETCH_HEAD^{tree}")
                == git(registry, "rev-parse", head + "^{tree}"),
                "Bot branch has different contents; refusing to overwrite it")
        remote_head = git(registry, "rev-parse", "FETCH_HEAD")
        require(git(registry, "rev-list", "--parents", "-n", "1", remote_head).split()
                == [remote_head, baseline], "Bot branch has a different baseline parent")
    else:
        git(registry, "-c", "credential.helper=", "-c", "credential.helper=!gh auth git-credential",
            "push", remote, "HEAD:refs/heads/" + branch)
    if not fresh_baseline(module, baseline):
        return
    body = publication_body(registry, module, version, repository, commit, run_id,
                            proposal["planner_command"])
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
    phases = parser.add_mutually_exclusive_group()
    phases.add_argument("--plan-dir", type=Path, help="Export a read-only candidate plan and Git bundle")
    phases.add_argument("--publish-plan", type=Path, help="Publish a plan without executing registry code")
    args = parser.parse_args()
    try:
        config, _ = configuration(args.module, args.repository)
        require(bool(args.commit) == bool(args.source_run_id),
                "Supply both the source commit and CI run ID, or neither")
        require(args.dry_run or args.plan_dir or args.publish_plan,
                "Choose --dry-run, --plan-dir, or --publish-plan; planning must not have a publishing secret")
        if args.publish_plan:
            require(not args.dry_run, "A dry run must not enter the publishing phase")
            with tempfile.TemporaryDirectory(prefix="bazel-registry-publish-") as temporary:
                registry = Path(temporary) / "registry"
                clone(REGISTRY, "main", registry)
                publish_plan(registry, args.publish_plan.resolve(), args.module, args.repository,
                             args.fork, args.commit, args.source_run_id)
            return 0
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
                    args.fork, args.name, args.email, args.dry_run,
                    args.plan_dir.resolve() if args.plan_dir else None)
    except (ValueError, KeyError, TypeError, SyntaxError, OSError,
            subprocess.CalledProcessError, tarfile.TarError) as error:
        print("Registry publication failed: " + str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
