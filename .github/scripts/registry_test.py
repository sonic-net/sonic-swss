"""Exercise reviewed registry publication with archive fixtures and isolated Git repos."""

from contextlib import ExitStack
import copy
from email.message import Message
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import textwrap
import unittest
from unittest.mock import MagicMock, call, patch
import urllib.response

import publish_registry as publisher
import registry_common as common
import registry_adapter as adapter


OLD_COMMIT = "a" * 40
COMMIT = "b" * 40
OLD_VERSION = "0.0.9-" + OLD_COMMIT
VERSION = "0.0.10-" + COMMIT
MODULE = "sonic-swss"
REPOSITORY = "sonic-net/" + MODULE
DECLARATION = (
    'module(\n    name = "sonic-swss",\n    version = "0.0.9",\n)\n'
    'bazel_dep(name = "sonic-build-infra", version = "0.0.45")\n'
)
RUNTIME_SCRIPT = "tools/bazel/runtime/prepare.py"
RUNTIME = b"print('prepare test runtime')\n"


def archive(commit, changes=None):
    files = {
        "MODULE.bazel": DECLARATION.encode(),
        "BUILD.bazel": b"exports_files(['MODULE.bazel'])\n",
        "common/dbconnector.cpp": b"// Common source\n",
        RUNTIME_SCRIPT: RUNTIME,
    }
    files.update(changes or {})
    output = io.BytesIO()
    with tarfile.open(fileobj=output, mode="w:gz") as stream:
        for name, data in files.items():
            if data is None:
                continue
            member = tarfile.TarInfo(MODULE + "-" + commit + "/" + name)
            member.mode, member.size = 0o644, len(data)
            stream.addfile(member, io.BytesIO(data))
    return output.getvalue()


class RegistryFixture(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        settings = patch.dict(adapter.CONFIG, {
            "repository": REPOSITORY, "legacy_repository": REPOSITORY,
            "mode": "native", "patches": [adapter.PATCH], "overlay": [],
            "architectures": ["amd64", "arm64"],
        })
        settings.start()
        self.addCleanup(settings.stop)
        config = dict(adapter.CONFIG, branch="master",
                      workflow=".github/workflows/bazel.yml", adapter="reviewed")
        config_path = self.directory / "registry-modules.json"
        config_path.write_bytes(common.json_bytes({MODULE: config}))
        publisher_config = patch.object(publisher, "CONFIG", config_path)
        publisher_config.start()
        self.addCleanup(publisher_config.stop)
        self.registry = self.directory / "registry"
        self.module = self.registry / "modules" / MODULE
        self.release = self.module / OLD_VERSION
        (self.release / "patches").mkdir(parents=True)
        self.old_archive = archive(OLD_COMMIT)
        self.archive = archive(COMMIT, {"common/dbconnector.cpp": b"// Common source fix\n"})
        declaration = common.module_version(DECLARATION, MODULE, OLD_VERSION)
        (self.release / "MODULE.bazel").write_text(declaration)
        patch_data = adapter.version_patch(DECLARATION, declaration)
        (self.release / "patches" / adapter.PATCH).write_bytes(patch_data)
        (self.release / "presubmit.json").write_bytes(common.json_bytes({
            "architectures": ["amd64", "arm64"],
            "consumer_deps": [{"name": "sonic-build-infra", "version": "0.0.45"}],
            "build_targets": ["@sonic-swss//:common"],
            "test_runtime_preparation": {
                "script": RUNTIME_SCRIPT, "sha256": common.sha256(RUNTIME),
            },
        }))
        (self.release / "source.json").write_bytes(common.json_bytes({
            "url": f"https://github.com/{REPOSITORY}/archive/{OLD_COMMIT}.tar.gz",
            "strip_prefix": MODULE + "-" + OLD_COMMIT,
            "integrity": common.integrity(self.old_archive),
            "patches": {adapter.PATCH: common.integrity(patch_data)},
            "patch_strip": 1,
        }))
        (self.module / "metadata.json").write_bytes(common.json_bytes({"versions": [OLD_VERSION]}))

    def snapshot(self):
        return {str(path.relative_to(self.module)): path.read_bytes()
                for path in self.module.rglob("*") if path.is_file()}

    def prepare(self, **kwargs):
        return adapter.prepare_release(self.registry, COMMIT,
                                       kwargs.get("archive", self.archive), self.old_archive)


class CommonRecipeTest(RegistryFixture):
    def test_source_hostname_is_not_matched_as_a_regex_wildcard(self):
        source = {
            "url": f"https://githubXcom/{REPOSITORY}/archive/{OLD_COMMIT}.tar.gz",
            "strip_prefix": MODULE + "-" + OLD_COMMIT,
        }
        with self.assertRaisesRegex(ValueError, "allowed repository"):
            adapter.source_commit(source, OLD_VERSION)

    def test_invalid_architecture_schema_has_actionable_diagnostics(self):
        path = self.release / "presubmit.json"
        for value in ({}, {"architectures": None}, {"architectures": []}, {"architectures": "amd64"},
                      {"architectures": [None]}):
            with self.subTest(value=value):
                path.write_bytes(common.json_bytes(value))
                with self.assertRaisesRegex(ValueError, "architectures must"):
                    adapter.recipe(self.registry, OLD_VERSION)

    def test_only_owned_module_pins_are_stamped_in_snapshot_recipes(self):
        presubmit = self.release / "presubmit.json"
        before = json.loads(presubmit.read_bytes())
        before["notes"] = OLD_VERSION
        presubmit.write_bytes(common.json_bytes(before))
        module = self.release / "tests/consumer/MODULE.bazel"
        module.parent.mkdir(parents=True)
        module.write_text(
            f'bazel_dep(name = "{MODULE}", version = "{OLD_VERSION}")\n'
            f'bazel_dep(name = "unrelated", version = "{OLD_VERSION}")\n')
        fixture = self.release / "tests/fixture.txt"
        fixture.write_text(OLD_VERSION)
        version = self.prepare()
        destination = self.module / version
        self.assertEqual((destination / "presubmit.json").read_bytes(), presubmit.read_bytes())
        self.assertEqual((destination / "tests/fixture.txt").read_bytes(), fixture.read_bytes())
        self.assertIn(f'name = "{MODULE}", version = "{version}"',
                      (destination / "tests/consumer/MODULE.bazel").read_text())
        self.assertIn(f'name = "unrelated", version = "{OLD_VERSION}"',
                      (destination / "tests/consumer/MODULE.bazel").read_text())

    def test_numeric_version_priority_preserves_registration_order_for_ties(self):
        earlier = "0.0.9-" + "f" * 40
        yanked = "0.0.11-" + "e" * 40
        (self.module / "metadata.json").write_bytes(common.json_bytes({
            "versions": [VERSION, earlier, OLD_VERSION, yanked],
            "yanked_versions": {yanked: "bad release"},
        }))
        _, active = adapter.versions(self.registry)
        self.assertEqual(active, [earlier, OLD_VERSION, VERSION])

    def test_candidate_patch_applies_and_old_release_inputs_are_preserved(self):
        before = self.snapshot()
        version = self.prepare()
        self.assertEqual(version, VERSION)
        directory, source = adapter.recipe(self.registry, version)
        self.assertEqual(source["integrity"], common.integrity(self.archive))
        self.assertIn(COMMIT, source["url"])
        self.assertNotEqual(source["patches"][adapter.PATCH],
                            json.loads(before[OLD_VERSION + "/source.json"])["patches"][adapter.PATCH])
        checkout = self.directory / "source"
        checkout.mkdir()
        (checkout / "MODULE.bazel").write_text(DECLARATION)
        common.run("git", "apply", "--check", str(directory / "patches" / adapter.PATCH), cwd=checkout)
        common.run("git", "apply", str(directory / "patches" / adapter.PATCH), cwd=checkout)
        self.assertEqual((checkout / "MODULE.bazel").read_bytes(),
                         (directory / "MODULE.bazel").read_bytes())
        self.assertEqual((directory / "presubmit.json").read_bytes(),
                         (self.release / "presubmit.json").read_bytes())
        for name, data in before.items():
            if name != "metadata.json":
                self.assertEqual((self.module / name).read_bytes(), data)
        self.assertEqual(json.loads((self.module / "metadata.json").read_bytes())["versions"],
                         [OLD_VERSION, VERSION])

    def test_native_version_increase_is_not_replaced_by_a_lower_version(self):
        declaration = DECLARATION.replace('"0.0.9"', '"1.0.0"')
        version = self.prepare(archive=archive(COMMIT, {"MODULE.bazel": declaration.encode()}))
        self.assertEqual(version, "1.0.0-" + COMMIT)

    def test_module_metadata_and_attested_runtime_changes_require_manual_review(self):
        for changes, reason in (
            ({"MODULE.bazel": DECLARATION.replace('"0.0.45"', '"0.0.46"').encode()},
             "Module metadata changed"),
            ({RUNTIME_SCRIPT: b"print('new runtime setup')\n"}, "Runtime preparation script changed"),
        ):
            with self.subTest(changes=changes):
                before = self.snapshot()
                with self.assertRaisesRegex(ValueError, reason):
                    self.prepare(archive=archive(COMMIT, changes))
                self.assertEqual(before, self.snapshot())

    def test_corrupt_or_unexpected_packaging_is_rejected_before_writing(self):
        source_path = self.release / "source.json"
        original = source_path.read_bytes()
        for change in (
            lambda source: source["patches"].update({adapter.PATCH: "sha256-invalid"}),
            lambda source: source["patches"].update({"extra.patch": "sha256-invalid"}),
            lambda source: source.update({"url": "https://example.invalid/Common.tar.gz"}),
            lambda source: source.update({"patch_strip": 0}),
            lambda source: source.update({"overlay": {"MODULE.bazel": "sha256-invalid"}}),
        ):
            with self.subTest(change=change):
                source = json.loads(original)
                change(source)
                source_path.write_bytes(common.json_bytes(source))
                before = self.snapshot()
                with self.assertRaises(ValueError):
                    self.prepare()
                self.assertEqual(before, self.snapshot())
        source_path.write_bytes(original)

    def test_hidden_non_version_patch_changes_are_rejected(self):
        source_path = self.release / "source.json"
        source = json.loads(source_path.read_bytes())
        path = self.release / "patches" / adapter.PATCH
        path.write_bytes(path.read_bytes() + b"\n# Extra packaging change\n")
        source["patches"][adapter.PATCH] = common.integrity(path.read_bytes())
        source_path.write_bytes(common.json_bytes(source))
        before = self.snapshot()
        with self.assertRaisesRegex(ValueError, "not a version-only patch"):
            self.prepare()
        self.assertEqual(before, self.snapshot())

    def test_yanked_commit_is_not_automatically_republished(self):
        (self.module / "metadata.json").write_bytes(common.json_bytes({
            "versions": [OLD_VERSION, VERSION], "yanked_versions": {VERSION: "bad release"},
        }))
        with self.assertRaises(common.PublicationPending):
            adapter.published_version(self.registry, COMMIT)
        with self.assertRaisesRegex(ValueError, "yanked"):
            self.prepare()

    def test_partial_or_unsafe_archive_does_not_create_a_candidate(self):
        for candidate in (
            archive("c" * 40), b"not a gzip archive",
            archive(COMMIT, {"../escape": b"unsafe"}),
            archive(COMMIT, {"BUILD.bazel": None}),
        ):
            with self.subTest(candidate=candidate[:10]):
                before = self.snapshot()
                with self.assertRaises((ValueError, tarfile.TarError)):
                    self.prepare(archive=candidate)
                self.assertEqual(before, self.snapshot())


class PublisherTest(RegistryFixture):
    def setUp(self):
        super().setUp()
        environment = patch.dict(os.environ, {
            "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_NOSYSTEM": "1",
        })
        environment.start()
        self.addCleanup(environment.stop)
        common.git(self.registry, "init", "--quiet", "--initial-branch=main")
        common.git(self.registry, "config", "user.name", "Fixture bot")
        common.git(self.registry, "config", "user.email", "fixture@example.invalid")
        common.git(self.registry, "config", "commit.gpgsign", "false")
        planner = self.registry / "ci/registry_ci.py"
        planner.parent.mkdir()
        planner.write_text(textwrap.dedent("""
            import json, os, pathlib, re, sys
            assert re.fullmatch("[0-9a-f]{40}", sys.argv[sys.argv.index("--head") + 1])
            metadata = pathlib.Path("modules/sonic-swss/metadata.json")
            version = json.loads(metadata.read_text())["versions"][-1]
            output = pathlib.Path(sys.argv[sys.argv.index("--output") + 1])
            output.write_text(json.dumps({"include": [
                {"module": "sonic-swss", "version": version, "architecture": arch}
                for arch in os.environ.get("TEST_ARCHITECTURES", "amd64,arm64").split(",")
            ]}))
        """))
        common.git(self.registry, "add", ".")
        common.git(self.registry, "commit", "--quiet", "-m", "published baseline")
        self.base = common.git(self.registry, "rev-parse", "HEAD")
        self.fork = self.directory / "fork.git"
        common.run("git", "init", "--quiet", "--bare", str(self.fork))
        self.run_result = {
            "repository": {"full_name": REPOSITORY}, "head_repository": {"full_name": REPOSITORY},
            "head_sha": COMMIT, "head_branch": "master", "path": ".github/workflows/bazel.yml",
            "event": "push", "status": "completed", "conclusion": "success",
        }
        self.prs = []
        self.pr_files = {}
        self.calls = []
        self.downloads = []
        self.comparison = "ahead"
        self.remote_baseline = self.base

    def fake_run(self, *args, cwd=None):
        self.calls.append(args)
        if args[:2] == ("gh", "api"):
            if "/git/ref/heads/main" in args[2]:
                return json.dumps({"object": {"sha": self.remote_baseline}})
            if "/compare/" in args[2]:
                return json.dumps({"status": self.comparison})
            if "/pulls/" in args[2] and "/files?" in args[2]:
                self.assertIn("--paginate", args)
                self.assertEqual(args[args.index("--jq") + 1], ".[] | @json")
                number = int(args[2].split("/pulls/")[1].split("/")[0])
                return "\n".join(json.dumps(item) for page in self.pr_files[number] for item in page)
            return json.dumps(self.run_result)
        if args[:3] == ("gh", "pr", "list"):
            return json.dumps(self.prs)
        if args[:3] == ("gh", "pr", "create"):
            return "https://github.com/sonic-net/sonic-bazel-registry/pull/42"
        return common.run(*args, cwd=cwd)

    def fake_git(self, directory, *args):
        self.calls.append(("git", *args))
        if "push" in args:
            return common.git(directory, "push", str(self.fork), args[-1])
        if args[0] in ("ls-remote", "fetch"):
            args = (args[0], *(str(self.fork) if arg.startswith("https://github.com/") else arg
                               for arg in args[1:]))
        return common.git(directory, *args)

    def fake_download(self, source):
        self.downloads.append(source)
        return self.old_archive if OLD_COMMIT in source["url"] else self.archive

    def propose(self, **kwargs):
        with ExitStack() as stack:
            if publisher.run is common.run:
                stack.enter_context(patch.object(publisher, "run", self.fake_run))
            stack.enter_context(patch.object(publisher, "git", self.fake_git))
            stack.enter_context(patch.object(publisher, "download_archive", self.fake_download))
            self.remote_baseline = common.git(self.registry, "rev-parse", "HEAD")
            directory = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            publisher.propose(self.registry, MODULE, REPOSITORY, COMMIT, "123",
                              "fixture-bot/sonic-bazel-registry", "Fixture bot",
                              "fixture@example.invalid",
                              plan_dir=None if kwargs.get("dry_run") else directory, **kwargs)
            if (directory / "proposal.json").is_file():
                common.git(self.registry, "reset", "--hard", self.remote_baseline)
                publisher.publish_plan(self.registry, directory, MODULE, REPOSITORY,
                                       "fixture-bot/sonic-bazel-registry")

    def remote_refs(self):
        return common.run("git", "--git-dir=" + str(self.fork), "for-each-ref", "--format=%(refname)")

    def test_publish_uses_exact_tested_commit_and_plans_before_push(self):
        self.propose()
        branch = "refs/heads/bazel-registry-sonic-swss-" + COMMIT[:12] + "-" + self.base[:12]
        self.assertEqual(self.remote_refs(), branch)
        created = next(call for call in self.calls if call[:3] == ("gh", "pr", "create"))
        body = created[created.index("--body") + 1]
        self.assertIn(VERSION, body)
        self.assertIn("/actions/runs/123", body)
        self.assertIn("Builds/tests have not run", body)
        planner_index = next(i for i, call in enumerate(self.calls) if "ci/registry_ci.py" in call)
        push_index = next(i for i, call in enumerate(self.calls) if "push" in call)
        self.assertLess(planner_index, push_index)
        self.assertNotIn("--force", self.calls[push_index])

    def test_wrong_failed_or_untrusted_source_run_never_publishes(self):
        for variant in (
            {"head_sha": OLD_COMMIT}, {"event": "pull_request"}, {"head_branch": "feature"},
            {"conclusion": "failure"}, {"status": "in_progress"},
            {"path": ".github/workflows/other.yml"},
            {"head_repository": {"full_name": "untrusted/fork"}},
            {"repository": {"full_name": "untrusted/fork"}},
            {"head_repository": None}, {"repository": None},
        ):
            with self.subTest(variant=variant):
                original = copy.deepcopy(self.run_result)
                self.run_result.update(variant)
                with self.assertRaisesRegex(ValueError, "successful upstream"):
                    self.propose()
                self.run_result = original
                self.assertFalse(self.downloads)
                self.assertFalse(self.remote_refs())

    def test_non_opted_in_modules_and_forks_are_rejected(self):
        for module, repository in (("other", REPOSITORY), (MODULE, "untrusted/fork")):
            with self.subTest(module=module, repository=repository):
                with self.assertRaises(ValueError):
                    publisher.configuration(module, repository)

    def test_multiple_module_configuration_fails_instead_of_selecting_first(self):
        modules = json.loads(publisher.CONFIG.read_bytes())
        modules["another-module"] = modules[MODULE]
        publisher.CONFIG.write_bytes(common.json_bytes(modules))
        with self.assertRaisesRegex(ValueError, "sole opted-in module"):
            publisher.configuration(MODULE, REPOSITORY)

    def test_conflicts_beyond_first_page_including_renames_defer_publication(self):
        self.prs = [{"number": 12, "changedFiles": 101, "url": "https://example.invalid/pr/12"}]
        first_page = [{"filename": f"modules/another-module/file-{index}"} for index in range(100)]
        for conflict in (
            {"filename": "modules/sonic-swss/metadata.json"},
            {"filename": "modules/another-module/moved.json",
             "previous_filename": "modules/sonic-swss/metadata.json"},
        ):
            with self.subTest(conflict=conflict):
                self.pr_files[12] = [first_page, [conflict]]
                self.propose()
                self.assertFalse(self.downloads)
                self.assertFalse(self.remote_refs())

    def test_incomplete_or_duplicate_file_listing_blocks_publication(self):
        self.prs = [{"number": 12, "changedFiles": 101, "url": "https://example.invalid/pr/12"}]
        first_page = [{"filename": f"modules/another-module/file-{index}"} for index in range(100)]
        for pages in ([first_page], [first_page, [first_page[0]]]):
            with self.subTest(page_lengths=[len(page) for page in pages]):
                self.pr_files[12] = pages
                with self.assertRaisesRegex(ValueError, "Incomplete file listing"):
                    self.propose()
                self.assertFalse(self.downloads)
                self.assertFalse(self.remote_refs())

    def test_unrelated_open_pr_does_not_block_publication(self):
        self.prs = [{"number": 12, "changedFiles": 1, "url": "https://example.invalid/pr/12"}]
        self.pr_files[12] = [[{"filename": "modules/another-module/metadata.json"}]]
        self.propose()
        self.assertTrue(self.remote_refs())

    def test_out_of_order_successful_run_cannot_publish_older_source(self):
        self.comparison = "behind"
        self.propose()
        self.assertFalse(self.downloads)
        self.assertFalse(self.remote_refs())

    def test_divergent_source_history_requires_review(self):
        self.comparison = "diverged"
        with self.assertRaisesRegex(ValueError, "diverged"):
            self.propose()
        self.assertFalse(self.downloads)
        self.assertFalse(self.remote_refs())

    def test_published_commit_is_idempotent(self):
        self.prepare()
        self.propose()
        self.assertFalse(self.downloads)
        self.assertFalse(self.remote_refs())

    def test_missing_architecture_validation_prevents_publication(self):
        with patch.dict(os.environ, TEST_ARCHITECTURES="amd64"):
            with self.assertRaisesRegex(ValueError, "architecture"):
                self.propose()
        self.assertFalse(self.remote_refs())
        self.assertFalse(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_dry_run_never_pushes_or_opens_a_pr(self):
        self.propose(dry_run=True)
        self.assertFalse(self.remote_refs())
        self.assertFalse(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_retry_after_push_recovers_existing_identical_branch(self):
        def fail_pr(*args, **kwargs):
            if args[:3] == ("gh", "pr", "create"):
                raise subprocess.CalledProcessError(1, args)
            return self.fake_run(*args, **kwargs)
        with patch.object(publisher, "run", fail_pr), patch.object(publisher, "git", self.fake_git), \
                patch.object(publisher, "download_archive", self.fake_download):
            with self.assertRaises(subprocess.CalledProcessError):
                self.propose()
        common.git(self.registry, "reset", "--hard", self.base)
        self.calls.clear()
        self.propose()
        self.assertFalse(any("push" in call for call in self.calls))
        self.assertTrue(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_retry_after_registry_advances_publishes_a_new_validated_branch(self):
        def fail_pr(*args, **kwargs):
            if args[:3] == ("gh", "pr", "create"):
                raise subprocess.CalledProcessError(1, args)
            return self.fake_run(*args, **kwargs)

        with patch.object(publisher, "run", fail_pr), patch.object(publisher, "git", self.fake_git), \
                patch.object(publisher, "download_archive", self.fake_download):
            with self.assertRaises(subprocess.CalledProcessError):
                self.propose()
        previous_branch = self.remote_refs()
        previous_head = common.run("git", "--git-dir=" + str(self.fork), "rev-parse", previous_branch)
        common.git(self.registry, "reset", "--hard", self.base)
        unrelated = self.registry / "modules/another-module/metadata.json"
        unrelated.parent.mkdir()
        unrelated.write_text('{"versions": []}\n')
        common.git(self.registry, "add", ".")
        common.git(self.registry, "commit", "--quiet", "-m", "unrelated registry update")
        baseline = common.git(self.registry, "rev-parse", "HEAD")
        self.calls.clear()
        self.propose()
        branch = "refs/heads/bazel-registry-sonic-swss-" + COMMIT[:12] + "-" + baseline[:12]
        self.assertEqual(set(self.remote_refs().splitlines()), {previous_branch, branch})
        self.assertEqual(common.run("git", "--git-dir=" + str(self.fork), "rev-parse", previous_branch),
                         previous_head)
        self.assertEqual(common.run("git", "--git-dir=" + str(self.fork), "show",
                                    branch + ":modules/another-module/metadata.json"),
                         unrelated.read_text().strip())
        planner = next(args for args in self.calls if "ci/registry_ci.py" in args)
        self.assertEqual(planner[planner.index("--base") + 1], baseline)
        self.assertEqual(planner[planner.index("--published") + 1], baseline)
        created = next(args for args in self.calls if args[:3] == ("gh", "pr", "create"))
        self.assertEqual(created[created.index("--head") + 1],
                         "fixture-bot:" + branch.removeprefix("refs/heads/"))
        push = next(args for args in self.calls if "push" in args)
        self.assertNotIn("--force", push)

    def test_existing_branch_with_unvalidated_changes_is_not_reused(self):
        self.propose()
        planner = self.registry / "ci/registry_ci.py"
        planner.write_text(planner.read_text() + "\n# Unvalidated remote change\n")
        common.git(self.registry, "add", ".")
        common.git(self.registry, "commit", "--quiet", "-m", "unvalidated unrelated change")
        branch = "refs/heads/bazel-registry-sonic-swss-" + COMMIT[:12] + "-" + self.base[:12]
        common.git(self.registry, "push", str(self.fork), "HEAD:" + branch)
        common.git(self.registry, "reset", "--hard", self.base)
        self.calls.clear()
        with self.assertRaisesRegex(ValueError, "different contents"):
            self.propose()
        self.assertEqual(common.git(self.registry, "rev-parse", "FETCH_HEAD:modules/" + MODULE),
                         common.git(self.registry, "rev-parse", "HEAD:modules/" + MODULE))
        self.assertFalse(any("push" in call for call in self.calls))
        self.assertFalse(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_same_tree_with_a_different_parent_is_not_reused(self):
        self.propose()
        branch = self.remote_refs()
        duplicate = common.git(self.registry, "commit-tree", "HEAD^{tree}",
                               "-p", "HEAD", "-m", "same tree with wrong parent")
        common.git(self.registry, "push", str(self.fork), duplicate + ":" + branch)
        common.git(self.registry, "reset", "--hard", self.base)
        self.calls.clear()
        with self.assertRaisesRegex(ValueError, "baseline parent"):
            self.propose()
        self.assertFalse(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_competing_pr_after_planning_defers_creation(self):
        original = publisher.validate_candidate

        def compete(*args):
            original(*args)
            self.prs = [{"number": 12, "changedFiles": 1, "url": "https://example.invalid/pr/12"}]
            self.pr_files[12] = [[{"filename": "modules/" + MODULE + "/metadata.json"}]]

        with patch.object(publisher, "validate_candidate", side_effect=compete):
            self.propose()
        self.assertFalse(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_registry_advancement_after_planning_defers_creation(self):
        original = publisher.validate_candidate

        def advance(*args):
            original(*args)
            self.remote_baseline = "c" * 40

        with patch.object(publisher, "validate_candidate", side_effect=advance):
            self.propose()
        self.assertFalse(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_privileged_phase_does_not_execute_registry_code(self):
        original = publisher.publish_plan

        def publish(*args):
            original_run = publisher.run

            def trusted_run(*command, **kwargs):
                self.assertNotIn("ci/registry_ci.py", command)
                return original_run(*command, **kwargs)

            with patch.object(adapter, "recipe", side_effect=AssertionError("Registry code in publisher")), \
                    patch.object(adapter, "prepare_release", side_effect=AssertionError("Preparing with secret")), \
                    patch.object(publisher, "run", side_effect=trusted_run), \
                    patch.dict(os.environ, GH_TOKEN="fixture-write-token"):
                return original(*args)

        with patch.object(publisher, "publish_plan", side_effect=publish):
            self.propose()
        self.assertTrue(self.remote_refs())

    def test_planning_exports_without_pushing_or_creating_a_pr(self):
        with patch.object(publisher, "publish_plan") as publishing:
            self.propose()
        publishing.assert_called_once()
        self.assertFalse(self.remote_refs())
        self.assertFalse(any(call[:3] == ("gh", "pr", "create") for call in self.calls))

    def test_candidate_bundle_cannot_modify_unrelated_registry_files(self):
        original = publisher.publish_plan

        def tamper(registry, plan_dir, *args):
            proposal = json.loads((plan_dir / "proposal.json").read_bytes())
            common.git(registry, "fetch", "--quiet", str(plan_dir / "candidate.bundle"), "HEAD")
            common.git(registry, "checkout", "--quiet", "--detach", proposal["head"])
            (registry / "unrelated.txt").write_text("unreviewed\n")
            common.git(registry, "add", ".")
            tree = common.git(registry, "write-tree")
            head = common.git(registry, "commit-tree", tree, "-p", proposal["baseline"], "-m", "tampered")
            common.git(registry, "checkout", "--quiet", "--detach", head)
            (plan_dir / "candidate.bundle").unlink()
            common.git(registry, "bundle", "create", str(plan_dir / "candidate.bundle"),
                       proposal["baseline"] + "..HEAD")
            proposal.update(head=head, tree=tree)
            (plan_dir / "proposal.json").write_bytes(common.json_bytes(proposal))
            common.git(registry, "checkout", "--quiet", "--detach", proposal["baseline"])
            return original(registry, plan_dir, *args)

        with patch.object(publisher, "publish_plan", side_effect=tamper):
            with self.assertRaisesRegex(ValueError, "unrelated registry files"):
                self.propose()
        self.assertFalse(self.remote_refs())

    def test_latest_successful_run_can_reconcile_a_deferred_commit(self):
        config, _ = publisher.configuration(MODULE, REPOSITORY)
        with patch.object(publisher, "run", return_value=json.dumps({
            "workflow_runs": [{"head_sha": COMMIT, "id": 123}],
        })) as request:
            self.assertEqual(publisher.latest_successful_run(config), (COMMIT, "123"))
        self.assertIn("event=push&status=success", request.call_args.args[2])
        with patch.object(publisher, "run", return_value='{"workflow_runs":[]}'):
            self.assertIsNone(publisher.latest_successful_run(config))

    def test_pr_template_is_preserved_in_generated_body(self):
        template = self.registry / ".github/pull_request_template.md"
        template.parent.mkdir()
        template.write_text("## Motivation\n<!-- keep this -->\n- [ ] Reviewed\n")
        body = publisher.publication_body(self.registry, MODULE, VERSION,
                                          REPOSITORY, COMMIT, "123", "planner command")
        self.assertTrue(body.startswith(template.read_text()))


class DownloadTest(unittest.TestCase):
    URL = "https://github.com/source/archive/commit.tar.gz"

    def response(self, data=b"expected"):
        response = MagicMock()
        response.__enter__.return_value = response
        response.getcode.return_value = 200
        response.read.side_effect = io.BytesIO(data).read
        return response

    def test_corrupt_download_is_not_accepted(self):
        with patch.object(common.urllib.request, "build_opener") as build_opener:
            build_opener.return_value.open.return_value = self.response(b"corrupt")
            with self.assertRaisesRegex(ValueError, "integrity"):
                common.download_archive({"url": self.URL,
                                         "integrity": common.integrity(b"expected")})
            build_opener.return_value.open.assert_called_once()

    def test_transient_failures_are_retried_before_success(self):
        with patch.object(common.urllib.request, "build_opener") as build_opener, \
                patch.object(common.time, "sleep") as sleep:
            build_opener.return_value.open.side_effect = [
                common.urllib.error.URLError("temporary"), TimeoutError("temporary"), self.response(),
            ]
            self.assertEqual(common.download_archive({
                "url": self.URL, "integrity": common.integrity(b"expected"),
            }), b"expected")
            self.assertEqual(build_opener.return_value.open.call_count, 3)
            self.assertEqual(sleep.call_args_list, [call(1), call(2)])

    def test_exhausted_retries_raise_the_last_error(self):
        for error in (common.urllib.error.URLError("unavailable"), TimeoutError("unavailable")):
            with self.subTest(error=error), \
                    patch.object(common.urllib.request, "build_opener") as build_opener, \
                    patch.object(common.time, "sleep") as sleep:
                build_opener.return_value.open.side_effect = error
                with self.assertRaises(type(error)) as raised:
                    common.download_archive({"url": self.URL})
                self.assertIs(raised.exception, error)
                self.assertEqual(build_opener.return_value.open.call_count, 3)
                self.assertEqual(sleep.call_args_list, [call(1), call(2)])

    def test_permanent_http_errors_are_not_retried_but_transient_http_errors_are(self):
        for status in (401, 403, 404, 429, 503):
            error = common.urllib.error.HTTPError(self.URL, status, "HTTP error", {}, None)
            with self.subTest(status=status), \
                    patch.object(common.urllib.request, "build_opener") as build_opener, \
                    patch.object(common.time, "sleep") as sleep:
                build_opener.return_value.open.side_effect = [error, self.response()]
                if status < 500 and status != 429:
                    with self.assertRaises(common.urllib.error.HTTPError):
                        common.download_archive({"url": self.URL})
                    sleep.assert_not_called()
                    self.assertEqual(build_opener.return_value.open.call_count, 1)
                else:
                    self.assertEqual(common.download_archive({"url": self.URL}), b"expected")
                    sleep.assert_called_once_with(1)

    def test_download_size_limit_is_enforced_without_a_content_length(self):
        with patch.object(common, "MAX_ARCHIVE_BYTES", 8), \
                patch.object(common.urllib.request, "build_opener") as build_opener:
            build_opener.return_value.open.return_value = self.response()
            self.assertEqual(common.download_archive({"url": self.URL}), b"expected")
            build_opener.return_value.open.return_value = self.response(b"too large")
            with self.assertRaisesRegex(ValueError, "size limit"):
                common.download_archive({"url": self.URL})

    def test_module_version_handles_utf8_byte_offsets_and_reports_invalid_declarations(self):
        text = f'module(name = "{MODULE}", repo_name = "caf\u00e9", version = "{OLD_VERSION}")\n'
        self.assertEqual(common.module_version(text, MODULE, VERSION),
                         text.replace(OLD_VERSION, VERSION))
        for malformed in ("module(", f'module(name = "{MODULE}", version = unknown)'):
            with self.assertRaisesRegex(ValueError, "Invalid MODULE.bazel"):
                common.module_version(malformed, MODULE)

    def test_non_https_downloads_are_rejected(self):
        for url in ("file:///untrusted-archive.tar.gz", "http://example.invalid/archive.tar.gz",
                    "ftp://example.invalid/archive.tar.gz", "data:text/plain,unexpected"):
            with self.subTest(url=url):
                with self.assertRaisesRegex(ValueError, "HTTPS"):
                    common.download_archive({"url": url})

    def test_https_redirects_work_but_other_protocols_are_rejected(self):
        for target in ("https://codeload.github.com/archive.tar.gz",
                       "http://example.invalid/archive.tar.gz",
                       "ftp://example.invalid/archive.tar.gz", "file:///untrusted-archive.tar.gz"):
            requested_urls = []

            class RedirectResponse(common.urllib.request.HTTPSHandler):
                def https_open(self, request):
                    requested_urls.append(request.full_url)
                    headers = Message()
                    headers["Location"] = target
                    redirect = request.full_url == DownloadTest.URL
                    response = urllib.response.addinfourl(
                        io.BytesIO(b"" if redirect else b"expected"), headers,
                        request.full_url, 302 if redirect else 200,
                    )
                    response.msg = "Found" if redirect else "OK"
                    return response

            opener = common.urllib.request.build_opener(common.HTTPSOnlyHandler(), RedirectResponse())
            with self.subTest(target=target), \
                    patch.object(common.urllib.request, "build_opener", return_value=opener), \
                    patch.object(common.time, "sleep"):
                if target.startswith("https:"):
                    self.assertEqual(common.download_archive({"url": self.URL}), b"expected")
                    self.assertEqual(requested_urls, [self.URL, target])
                else:
                    with self.assertRaises((ValueError, common.urllib.error.HTTPError)):
                        common.download_archive({"url": self.URL})
                    self.assertTrue(requested_urls)
                    self.assertEqual(set(requested_urls), {self.URL})


class PackagingVariantTest(RegistryFixture):
    def test_complex_module_patch_preserves_non_version_effects(self):
        adapter.CONFIG["mode"] = "patched"
        declaration = common.module_version(DECLARATION, MODULE, OLD_VERSION)
        declaration += (
            f'REVIEWED_VALUE = "{OLD_VERSION}"\n'
            'register_toolchains("@gzip//:toolchain")\n'
        )
        data = adapter.version_patch(DECLARATION, declaration)
        data += "".join(adapter.difflib.unified_diff(
            ["old\n", "\n"], ["new\n", "\n"],
            fromfile="a/packaging.txt", tofile="b/packaging.txt",
        )).encode()
        self.old_archive = archive(OLD_COMMIT, {"packaging.txt": b"old\n\n"})
        self.archive = archive(COMMIT, {"packaging.txt": b"old\n\n"})
        (self.release / "patches" / adapter.PATCH).write_bytes(data)
        source = json.loads((self.release / "source.json").read_bytes())
        source["patches"][adapter.PATCH] = common.integrity(data)
        source["integrity"] = common.integrity(self.old_archive)
        (self.release / "source.json").write_bytes(common.json_bytes(source))
        version = self.prepare()
        checkout = self.directory / "complex-patched-source"
        checkout.mkdir()
        (checkout / "MODULE.bazel").write_text(DECLARATION)
        (checkout / "packaging.txt").write_bytes(b"old\n\n")
        common.run("git", "apply", str(self.module / version / "patches" / adapter.PATCH), cwd=checkout)
        actual = (checkout / "MODULE.bazel").read_text()
        self.assertEqual(actual, common.module_version(declaration, MODULE, version))
        self.assertIn(f'REVIEWED_VALUE = "{OLD_VERSION}"', actual)
        self.assertEqual((checkout / "packaging.txt").read_bytes(), b"new\n\n")

    def test_short_upstream_numeric_versions_are_normalized(self):
        declaration = DECLARATION.replace('"0.0.9"', '"1.2"')
        version = self.prepare(archive=archive(COMMIT, {"MODULE.bazel": declaration.encode()}))
        self.assertEqual(version, "1.2.0-" + COMMIT)

    def test_version_patch_with_different_context_is_validated_by_effect(self):
        declaration = common.module_version(DECLARATION, MODULE, OLD_VERSION)
        data = "".join(adapter.difflib.unified_diff(
            DECLARATION.splitlines(True), declaration.splitlines(True),
            fromfile="a/MODULE.bazel", tofile="b/MODULE.bazel", n=1,
        )).encode()
        (self.release / "patches" / adapter.PATCH).write_bytes(data)
        source = json.loads((self.release / "source.json").read_bytes())
        source["patches"][adapter.PATCH] = common.integrity(data)
        (self.release / "source.json").write_bytes(common.json_bytes(source))
        self.assertEqual(self.prepare(), VERSION)

    def test_native_patch_cannot_hide_a_dependency_change(self):
        declaration = common.module_version(DECLARATION, MODULE, OLD_VERSION)
        data = adapter.version_patch(DECLARATION, declaration.replace('"0.0.45"', '"0.0.46"'))
        (self.release / "patches" / adapter.PATCH).write_bytes(data)
        source = json.loads((self.release / "source.json").read_bytes())
        source["patches"][adapter.PATCH] = common.integrity(data)
        (self.release / "source.json").write_bytes(common.json_bytes(source))
        before = self.snapshot()
        with self.assertRaisesRegex(ValueError, "not a version-only patch"):
            self.prepare()
        self.assertEqual(before, self.snapshot())

    def test_reviewed_registry_dependencies_are_preserved_separately_from_source_metadata(self):
        path = self.release / "MODULE.bazel"
        path.write_text(path.read_text().replace('"0.0.45"', '"0.0.46"'))
        version = self.prepare()
        self.assertIn('"0.0.46"', (self.module / version / "MODULE.bazel").read_text())
        checkout = self.directory / "candidate-source"
        checkout.mkdir()
        (checkout / "MODULE.bazel").write_text(DECLARATION)
        common.run("git", "apply", str(self.module / version / "patches" / adapter.PATCH), cwd=checkout)
        self.assertIn('"0.0.45"', (checkout / "MODULE.bazel").read_text())
        self.assertNotIn('"0.0.46"', (checkout / "MODULE.bazel").read_text())

    def overlay_recipe(self):
        adapter.CONFIG.update(mode="overlay", patches=[], overlay=["MODULE.bazel"])
        source = json.loads((self.release / "source.json").read_bytes())
        source.pop("patches")
        source.pop("patch_strip")
        (self.release / "overlay").mkdir()
        data = (self.release / "MODULE.bazel").read_bytes()
        (self.release / "overlay/MODULE.bazel").write_bytes(data)
        source["overlay"] = {"MODULE.bazel": common.integrity(data)}
        (self.release / "source.json").write_bytes(common.json_bytes(source))

    def test_overlay_recipe_retains_inputs_and_refreshes_release_pins(self):
        self.overlay_recipe()
        integration = self.release / "tests/integration"
        integration.mkdir(parents=True)
        (integration / "MODULE.bazel").write_text(
            f'bazel_dep(name = "{MODULE}", version = "{OLD_VERSION}")\n')
        version = self.prepare()
        directory, source = adapter.recipe(self.registry, version)
        self.assertEqual(source["overlay"]["MODULE.bazel"],
                         common.integrity((directory / "overlay/MODULE.bazel").read_bytes()))
        self.assertIn(version, (directory / "tests/integration/MODULE.bazel").read_text())
        self.assertNotIn(OLD_VERSION, (directory / "tests/integration/MODULE.bazel").read_text())

    def test_changed_overlay_input_is_rejected_without_writing(self):
        self.overlay_recipe()
        before = self.snapshot()
        with self.assertRaisesRegex(ValueError, "hidden by overlays"):
            self.prepare(archive=archive(COMMIT, {
                "MODULE.bazel": DECLARATION.replace('"0.0.9"', '"0.0.10"').encode(),
            }))
        self.assertEqual(before, self.snapshot())

    def test_additional_packaging_patch_is_retained_but_changed_inputs_are_rejected(self):
        name = "0002-build.patch"
        adapter.CONFIG.update(mode="patched", patches=[adapter.PATCH, name])
        patch_data = (
            "--- a/BUILD.bazel\n+++ b/BUILD.bazel\n@@ -1 +1 @@\n"
            "-exports_files(['MODULE.bazel'])\n+exports_files(['MODULE.bazel', 'BUILD.bazel'])\n"
        ).encode()
        (self.release / "patches" / name).write_bytes(patch_data)
        source = json.loads((self.release / "source.json").read_bytes())
        source["patches"][name] = common.integrity(patch_data)
        (self.release / "source.json").write_bytes(common.json_bytes(source))
        before = self.snapshot()
        with self.assertRaisesRegex(ValueError, "invalidate patches"):
            self.prepare(archive=archive(COMMIT, {"BUILD.bazel": b"# new upstream build file\n"}))
        self.assertEqual(before, self.snapshot())
        version = self.prepare()
        self.assertEqual((self.module / version / "patches" / name).read_bytes(), patch_data)

    def sonic_recipe(self):
        old_version = "0.0.9.sonic.3"
        self.release = self.release.rename(self.module / old_version)
        declaration = common.module_version(DECLARATION, MODULE, old_version)
        (self.release / "MODULE.bazel").write_text(
            declaration + f'bazel_dep(name = "unrelated", version = "{old_version}")\n')
        data = adapter.version_patch(DECLARATION, declaration)
        (self.release / "patches" / adapter.PATCH).write_bytes(data)
        source = json.loads((self.release / "source.json").read_bytes())
        source["patches"][adapter.PATCH] = common.integrity(data)
        (self.release / "source.json").write_bytes(common.json_bytes(source))
        (self.module / "metadata.json").write_bytes(common.json_bytes({"versions": [old_version]}))
        return old_version

    def test_sonic_revision_releases_use_source_identity_for_idempotence(self):
        old_version = self.sonic_recipe()
        self.assertEqual(adapter.published_version(self.registry, OLD_COMMIT), old_version)
        version = self.prepare()
        self.assertEqual(version, "0.0.9.sonic.4")
        self.assertIn(f'bazel_dep(name = "unrelated", version = "{old_version}")',
                      (self.module / version / "MODULE.bazel").read_text())
        self.assertEqual(adapter.published_version(self.registry, COMMIT), version)
        with self.assertRaisesRegex(ValueError, "published or yanked"):
            self.prepare()

    def test_yanked_revision_is_reserved_when_allocating_the_next_release(self):
        old_version = self.sonic_recipe()
        self.prepare()
        path = self.module / "metadata.json"
        metadata = json.loads(path.read_bytes())
        metadata["yanked_versions"] = {"0.0.9.sonic.4": "withdrawn"}
        path.write_bytes(common.json_bytes(metadata))
        commit = "c" * 40
        version = adapter.prepare_release(self.registry, commit, archive(commit), self.old_archive)
        self.assertEqual(version, "0.0.9.sonic.5")
        self.assertTrue((self.module / old_version).is_dir())
        self.assertTrue((self.module / "0.0.9.sonic.4").is_dir())

    def test_legacy_recipe_source_is_allowed_but_new_sources_are_canonical(self):
        adapter.CONFIG["legacy_repository"] = "reviewed-owner/" + MODULE
        path = self.release / "source.json"
        source = json.loads(path.read_bytes())
        source["url"] = source["url"].replace(REPOSITORY, adapter.CONFIG["legacy_repository"])
        path.write_bytes(common.json_bytes(source))
        version = self.prepare()
        source = json.loads((self.module / version / "source.json").read_bytes())
        self.assertEqual(source["url"], f"https://github.com/{REPOSITORY}/archive/{COMMIT}.tar.gz")

    def test_corrupt_old_archive_and_symlinked_packaging_are_rejected(self):
        with self.assertRaisesRegex(ValueError, "Previous source integrity"):
            adapter.prepare_release(self.registry, COMMIT, self.archive, b"corrupt")
        path = self.release / "unexpected-link"
        path.symlink_to(self.release / "MODULE.bazel")
        before = self.snapshot()
        with self.assertRaisesRegex(ValueError, "Symlink"):
            self.prepare()
        self.assertEqual(before, self.snapshot())


if __name__ == "__main__":
    unittest.main()
