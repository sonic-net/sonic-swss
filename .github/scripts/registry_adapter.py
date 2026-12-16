#!/usr/bin/env python3
"""Prepare commit-pinned candidates without silently changing reviewed packaging."""

import ast
import difflib
import io
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile
import tempfile

from registry_common import (
    PublicationPending, integrity, json_bytes, module_version, read_file, require, run, sha256,
)


SETTINGS = json.loads(read_file(Path(__file__).with_name("registry-modules.json")))
require(isinstance(SETTINGS, dict) and len(SETTINGS) == 1,
        "This repository adapter requires exactly one opted-in module")
MODULE, CONFIG = next(iter(SETTINGS.items()))
UPSTREAM = CONFIG["repository"]
VERSION = re.compile(r"([0-9]+)\.([0-9]+)\.([0-9]+)(?:\.sonic\.([0-9]+)|-([0-9a-f]{40}))")
PATCH = "0001-module-version.patch"
SOURCE_FILES = {"MODULE.bazel", "BUILD.bazel"}


def version_key(version):
    match = VERSION.fullmatch(version)
    require(match is not None, "Unsupported registry version convention")
    return tuple(int(part) for part in match.groups()[:3]) + (int(match.group(4) or 0),)


def versions(registry):
    metadata = json.loads(read_file(registry / "modules" / MODULE / "metadata.json"))
    entries = metadata.get("versions")
    require(isinstance(entries, list) and entries
            and all(isinstance(item, str) and VERSION.fullmatch(item) for item in entries)
            and len(entries) == len(set(entries)), "Unsupported registry versions")
    yanked = metadata.get("yanked_versions", {})
    require(isinstance(yanked, dict) and set(yanked) <= set(entries), "Invalid yanked registry versions")
    active = [item for item in entries if item not in yanked]
    require(active, "All registry versions are yanked")
    return metadata, sorted(active, key=version_key)


def source_commit(source, version):
    allowed = {UPSTREAM, CONFIG["legacy_repository"]}
    match = re.fullmatch(r"https://github\.com/([^/]+/[^/]+)/archive/([0-9a-f]{40})\.tar\.gz",
                         source.get("url", ""))
    require(match is not None and match.group(1) in allowed,
            "Source must identify an allowed repository and full commit")
    commit = match.group(2)
    require(source.get("strip_prefix") == MODULE + "-" + commit, "Unexpected source strip prefix")
    snapshot = VERSION.fullmatch(version)
    require(snapshot is not None and (snapshot.group(5) is None or snapshot.group(5) == commit),
            "Registry version and source commit disagree")
    return commit


def published_version(registry, commit):
    _, active = versions(registry)
    matches = []
    for version in active:
        source = json.loads(read_file(registry / "modules" / MODULE / version / "source.json"))
        if source_commit(source, version) == commit:
            matches.append(version)
    if not matches:
        raise PublicationPending("No published registry version for " + commit)
    return matches[-1]


def safe_relative(name):
    path = PurePosixPath(name)
    require(isinstance(name, str) and name and not path.is_absolute()
            and "\\" not in name and all(part not in ("", ".", "..") for part in name.split("/")),
            "Unsafe packaging path: " + str(name))
    return name


def recipe(registry, version):
    directory = registry / "modules" / MODULE / version
    require(directory.is_dir() and not directory.is_symlink()
            and directory.resolve().is_relative_to(registry.resolve()), "Unsafe registry release directory")
    require(all(not path.is_symlink() for path in directory.rglob("*")), "Symlink in registry recipe")
    source = json.loads(read_file(directory / "source.json"))
    source_commit(source, version)
    keys = {"url", "strip_prefix", "integrity"}
    for field in ("patches", "overlay"):
        expected = CONFIG[field]
        if expected:
            keys.add(field)
        require(isinstance(source.get(field, {}), dict)
                and set(source.get(field, {})) == set(expected),
                "Source recipe changed; manual packaging review is required")
        for name, digest in source.get(field, {}).items():
            safe_relative(name)
            require(integrity(read_file(directory / field / name)) == digest,
                    "Packaging integrity mismatch: " + name)
    if CONFIG["patches"]:
        keys.add("patch_strip")
        require(type(source.get("patch_strip")) is int and source["patch_strip"] == 1,
                "Unexpected patch strip level")
    require(set(source) == keys, "Source schema changed; manual packaging review is required")
    require(module_version(read_file(directory / "MODULE.bazel").decode(), MODULE) == version,
            "Registry module differs from its release")
    presubmit = json.loads(read_file(directory / "presubmit.json"))
    architectures = presubmit.get("architectures") if isinstance(presubmit, dict) else None
    require(isinstance(architectures, list) and architectures
            and all(isinstance(item, str) for item in architectures),
            "Invalid presubmit.json: architectures must be a non-empty list of strings")
    require(set(architectures) == set(CONFIG["architectures"]),
            "Reviewed registry architectures changed")
    if presubmit.get("generated_module_overlay"):
        run("python3", "-B", "ci/registry_ci.py", "sync-module", "--module", MODULE,
            "--version", version, "--check", cwd=registry)
    elif "MODULE.bazel" in source.get("overlay", {}):
        require(read_file(directory / "overlay/MODULE.bazel") == read_file(directory / "MODULE.bazel"),
                "Registry module and source overlay disagree")
    return directory, source


def archive_files(archive, commit, names):
    records = {}
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:gz") as stream:
        for member in stream:
            path = PurePosixPath(member.name)
            require(path.parts and not path.is_absolute() and ".." not in path.parts
                    and path.parts[0] == MODULE + "-" + commit, "Unexpected source archive path")
            name = "/".join(path.parts[1:])
            if name in names and not member.isdir():
                require(member.isfile() and name not in records, "Unsafe or duplicate source: " + name)
                records[name] = (member.mode & 0o111, stream.extractfile(member).read())
    return records


def version_patch(original, published):
    return "".join(difflib.unified_diff(
        original.splitlines(keepends=True), published.splitlines(keepends=True),
        fromfile="a/MODULE.bazel", tofile="b/MODULE.bazel",
    )).encode()


def patched_paths(directory, source):
    names = set()
    for patch in source.get("patches", {}):
        data = read_file(directory / "patches" / patch).decode()
        require("GIT binary patch" not in data, "Binary packaging patches require manual review")
        paths = []
        for line in data.splitlines():
            if line.startswith(("--- ", "+++ ")):
                name = line[4:].split("\t")[0]
                if name != "/dev/null":
                    require(name.startswith(("a/", "b/")), "Unsupported patch filename")
                    paths.append(safe_relative(name[2:]))
        require(paths, "Packaging patch has no supported paths")
        names.update(paths)
    return names


def validate_version_patch(directory, name, original, version):
    data = read_file(directory / "patches" / name)
    marker = data.find(b"--- a/MODULE.bazel\n")
    require(marker >= 0 and all(
        not line or line[:1] in (b" ", b"+", b"-", b"@")
        or line == b"\\ No newline at end of file"
        for line in data[marker:].splitlines()),
            "Existing packaging is not a version-only patch; manual review is required")
    with tempfile.TemporaryDirectory(prefix="registry-patch-") as temporary:
        checkout = Path(temporary)
        (checkout / "MODULE.bazel").write_text(original)
        run("git", "apply", str(directory / "patches" / name), cwd=checkout)
        require((checkout / "MODULE.bazel").read_text() == module_version(original, MODULE, version),
                "Existing packaging is not a version-only patch; manual review is required")


def stamp_references(data, previous, version):
    text = data.decode()
    lines = data.splitlines(keepends=True)
    replacements = []
    for node in ast.walk(ast.parse(text)):
        if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
                and node.func.id in ("module", "bazel_dep", "single_version_override")):
            continue
        keywords = {item.arg: item.value for item in node.keywords}
        name = keywords.get("module_name" if node.func.id == "single_version_override" else "name")
        if not (isinstance(name, ast.Constant) and name.value == MODULE and "version" in keywords):
            continue
        value = keywords["version"]
        require(isinstance(value, ast.Constant) and value.value == previous,
                "Registry consumer has an unexpected source version")
        start = sum(map(len, lines[:value.lineno - 1])) + value.col_offset
        end = sum(map(len, lines[:value.end_lineno - 1])) + value.end_col_offset
        replacements.append((start, end))
    for start, end in sorted(replacements, reverse=True):
        data = data[:start] + json.dumps(version).encode() + data[end:]
    return data


def stamp_packaging_patch(template, destination, source, before, previous, version):
    patches = list(source.get("patches", {}))
    module_patches = [index for index, name in enumerate(patches)
                      if b"+++ b/MODULE.bazel\n" in read_file(template / "patches" / name)]
    if not module_patches:
        return
    last = module_patches[-1]
    with tempfile.TemporaryDirectory(prefix="registry-module-patch-") as temporary:
        checkout = Path(temporary)
        run("git", "init", "--quiet", str(checkout))
        for name, (executable, data) in before.items():
            path = checkout / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
            path.chmod(0o755 if executable else 0o644)
        for index, name in enumerate(patches[:last + 1]):
            if index == last:
                run("git", "add", "--all", cwd=checkout)
                base = run("git", "write-tree", cwd=checkout)
            run("git", "apply", str(template / "patches" / name), cwd=checkout)
        path = checkout / "MODULE.bazel"
        text = path.read_text()
        if module_version(text, MODULE) == previous:
            path.write_text(module_version(text, MODULE, version))
            run("git", "add", "--all", cwd=checkout)
            patch_data = subprocess.check_output(
                ("git", "-c", "color.ui=false", "diff", "--cached", "--binary", "--no-renames", base),
                cwd=checkout,
            )
            (destination / "patches" / patches[last]).write_bytes(patch_data)


def prepare_release(registry, commit, archive, old_archive):
    require(re.fullmatch(r"[0-9a-f]{40}", commit), "Expected full upstream commit SHA")
    metadata, active = versions(registry)
    require(not any(item.endswith("-" + commit) for item in metadata["versions"]),
            "Source commit is already published or yanked")
    for item in metadata["versions"]:
        registered = json.loads(read_file(registry / "modules" / MODULE / item / "source.json"))
        require(source_commit(registered, item) != commit, "Source commit is already published or yanked")
    previous = active[-1]
    template, old_source = recipe(registry, previous)
    require(integrity(old_archive) == old_source["integrity"], "Previous source integrity mismatch")
    old_commit = source_commit(old_source, previous)
    presubmit = json.loads(read_file(template / "presubmit.json"))
    preparation = presubmit.get("test_runtime_preparation")
    guarded = set(old_source.get("overlay", {})) | patched_paths(template, old_source) | SOURCE_FILES
    if preparation:
        guarded.add(safe_relative(preparation["script"]))
    before = archive_files(old_archive, old_commit, guarded)
    after = archive_files(archive, commit, guarded)
    supplied = set(old_source.get("overlay", {}))
    require(SOURCE_FILES <= before.keys() | supplied and SOURCE_FILES <= after.keys() | supplied,
            "Source inventory is incomplete")
    original = before.get("MODULE.bazel")
    upstream = after.get("MODULE.bazel")
    if original is not None and upstream is not None:
        original, upstream = original[1].decode(), upstream[1].decode()
        require(module_version(upstream, MODULE, module_version(original, MODULE)) == original,
                "Module metadata changed; update the registry consumer recipe manually")
    else:
        require(original is None and upstream is None, "Upstream module declaration changed")
        original = upstream = read_file(template / "MODULE.bazel").decode()
    if preparation:
        require(preparation["script"] in after
                and sha256(after[preparation["script"]][1]) == preparation["sha256"],
                "Runtime preparation script changed; update the registry presubmit manually")
    if CONFIG["mode"] == "native":
        require(set(old_source["patches"]) == {CONFIG["patches"][0]}
                and patched_paths(template, old_source) == {"MODULE.bazel"},
                "Native packaging must contain only a module version patch")
        validate_version_patch(template, CONFIG["patches"][0], original, previous)
    else:
        protected = set(old_source.get("overlay", {})) | patched_paths(template, old_source)
        require(all(before.get(name) == after.get(name) for name in protected),
                "Upstream changes would be hidden by overlays or invalidate patches; manual review required")
    major, minor, patch, revision, _ = VERSION.fullmatch(previous).groups()
    if revision is not None:
        series = (int(major), int(minor), int(patch))
        allocated = [version_key(item)[3] for item in metadata["versions"]
                     if version_key(item)[:3] == series]
        version = f"{major}.{minor}.{patch}.sonic.{max(allocated) + 1}"
    else:
        native_version = module_version(upstream, MODULE)
        native = VERSION.fullmatch(native_version) or re.fullmatch(
            r"([0-9]+)(?:\.([0-9]+))?(?:\.([0-9]+))?", native_version)
        require(native is not None, "Unsupported upstream version convention")
        numbers = max((int(major), int(minor), int(patch) + 1),
                      tuple(int(part or 0) for part in native.groups()[:3]))
        version = ".".join(map(str, numbers)) + "-" + commit
    destination = template.parent / version
    require(not destination.exists(), "Registry candidate already exists")
    shutil.copytree(template, destination)
    for path in destination.rglob("*"):
        if path.is_file() and path.name == "MODULE.bazel":
            path.write_bytes(stamp_references(read_file(path), previous, version))
    source = dict(old_source, url=f"https://github.com/{UPSTREAM}/archive/{commit}.tar.gz",
                  strip_prefix=MODULE + "-" + commit, integrity=integrity(archive))
    if CONFIG["mode"] == "native":
        declaration = module_version(upstream, MODULE, version)
        (destination / "patches" / CONFIG["patches"][0]).write_bytes(version_patch(upstream, declaration))
    elif CONFIG["mode"] == "patched":
        stamp_packaging_patch(template, destination, old_source, before, previous, version)
    for field in ("patches", "overlay"):
        if field in source:
            source[field] = {name: integrity(read_file(destination / field / name)) for name in source[field]}
    (destination / "source.json").write_bytes(json_bytes(source))
    (destination / "README.md").write_text(
        f"# {MODULE} {version}\n\nSource: https://github.com/{UPSTREAM}/commit/{commit}\n\n"
        f"Retains reviewed packaging and consumer tests from `{previous}`.\n"
        "Registry CI must build and test this candidate before merging.\n"
    )
    metadata["versions"].append(version)
    (template.parent / "metadata.json").write_bytes(json_bytes(metadata))
    if presubmit.get("generated_module_overlay"):
        run("python3", "-B", "ci/registry_ci.py", "sync-module", "--module", MODULE,
            "--version", version, cwd=registry)
    recipe(registry, version)
    return version
