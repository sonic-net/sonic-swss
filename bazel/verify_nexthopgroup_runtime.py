"""Check installed fpmsyncd linkage against the owner's runtime/debug TARs."""

import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import tarfile
import tempfile

from verify_protobuf_runtime import (
    SYSTEM_RUNTIME, check_debug, command, require, sha, soname, unpack,
)

TARGETS = {
    "nexthopgroup-runtime.tar": "//dist:libnexthopgroup_runtime",
    "nexthopgroup-debug.tar": "//dist:libnexthopgroup_debug",
}
LIBRARIES = "//bazel:fpmsyncd_runtime_libraries"
SYSTEM_ARCHIVES = {
    "libc6-runtime.tar": "@trixie//libc6:data",
    "libgcc-runtime.tar": "@trixie//libgcc-s1:data",
    "libstdcxx-runtime.tar": "@trixie//libstdc++6:data",
}
SONAME = "libnexthopgroup.so.0"
PAYLOAD = "libnexthopgroup.so.0.0.0"
VERSION = "1.0.0"
MACHINES = {"amd64": 62, "arm64": 183}
MULTIARCH = {"amd64": "x86_64-linux-gnu", "arm64": "aarch64-linux-gnu"}
LOADERS = {"amd64": "ld-linux-x86-64.so.2", "arm64": "ld-linux-aarch64.so.1"}
TARGET_RUNTIME = SYSTEM_RUNTIME | {"libstdc++.so.6", "libgcc_s.so.1"}


def check_needed(program, output):
    needed = re.findall(r"Shared library: \[([^]]+)\]", output)
    owned = [name for name in needed if name.startswith("libnexthopgroup")]
    require(owned == [SONAME], "Expected one DT_NEEDED " + SONAME + " for " + program)
    return sorted(set(needed))


def check_architecture(binary, machine):
    with binary.open("rb") as stream:
        header = stream.read(20)
    require(len(header) == 20 and header[:6] == b"\x7fELF\x02\x01" and
            struct.unpack_from("<H", header, 18)[0] == machine,
            "Wrong ELF architecture: " + str(binary))


def member_path(member):
    path = PurePosixPath(member.name)
    require(not path.is_absolute() and ".." not in path.parts,
            "Unsafe archive path: " + member.name)
    require(member.uid == member.gid == 0, "Non-root archive owner: " + member.name)
    return path


def stage_archive(archive, root):
    seen = set()
    with tarfile.open(archive) as stream:
        for member in stream.getmembers():
            path = member_path(member)
            require(path not in seen, "Duplicate archive path: " + member.name)
            seen.add(path)
            require(member.isfile() or member.isdir() or member.issym(),
                    "Unsafe archive entry type: " + member.name)
            destination = root / path
            require(destination.resolve().is_relative_to(root.resolve()),
                    "Archive entry escapes stage: " + member.name)
            require(not destination.exists() and not destination.is_symlink() or
                    member.isdir() and destination.is_dir() and not destination.is_symlink(),
                    "Archive would overwrite staged payload: " + member.name)
            if member.issym():
                # The extraction filter normalizes links; check the owner link first.
                require(path.name == SONAME and member.linkname == PAYLOAD,
                        "Unexpected owner archive symlink: " + member.name)
                link = PurePosixPath(member.linkname)
                require(not link.is_absolute() and
                        (destination.parent / link).resolve().is_relative_to(root.resolve()),
                        "Unsafe archive symlink: " + member.name)
    unpack(archive, root)


def installed_program(root):
    binary = root / "usr/bin/fpmsyncd"
    require(binary.is_file() and not binary.is_symlink() and binary.stat().st_mode & 0o111,
            "Missing regular installed fpmsyncd executable")
    return binary


def installed_library(root, architecture):
    directory = root / "usr/lib" / MULTIARCH[architecture]
    binary = directory / PAYLOAD
    link = directory / SONAME
    require(link.is_symlink() and os.readlink(link) == PAYLOAD,
            "Missing or changed installed SONAME symlink: " + str(link))
    require(binary.is_file() and not binary.is_symlink() and
            binary.resolve().is_relative_to(root.resolve()) and link.resolve() == binary.resolve(),
            "Missing installed libnexthopgroup payload")
    inventory = {path.relative_to(root).as_posix() for path in root.rglob("libnexthopgroup.so*")}
    expected = {path.relative_to(root).as_posix() for path in (binary, link)}
    require(inventory == expected, "Unexpected libnexthopgroup runtime inventory: " + repr(sorted(inventory)))
    require(soname(binary) == SONAME, "Wrong installed libnexthopgroup SONAME")
    return link


def stage_system_runtime(archives, root, architecture):
    directory = root / "system-libraries"
    directory.mkdir(exist_ok=True)
    installed = {}
    for archive in archives:
        seen = set()
        with tarfile.open(archive) as stream:
            for member in stream.getmembers():
                path = member_path(member)
                require(path not in seen, "Duplicate target runtime archive path: " + member.name)
                seen.add(path)
                if not member.isfile():
                    continue
                if path.parent.as_posix() not in ("usr/lib/" + MULTIARCH[architecture],
                                                 "lib/" + MULTIARCH[architecture]):
                    continue
                if path.name not in TARGET_RUNTIME and not path.name.startswith("libstdc++.so.6."):
                    continue
                payload = stream.extractfile(member)
                require(payload is not None, "Missing target runtime archive payload")
                data = payload.read()
                if not data.startswith(b"\x7fELF"):
                    continue
                # Debian's absolute loader symlink is not safe in a temporary root.
                with tempfile.TemporaryDirectory(prefix="swss-target-elf-") as temporary:
                    binary = Path(temporary) / path.name
                    binary.write_bytes(data)
                    check_architecture(binary, MACHINES[architecture])
                    name = soname(binary, required=False)
                    require(name in TARGET_RUNTIME, "Unexpected target system runtime: " + name)
                    destination = directory / name
                    require(not destination.exists() or sha(destination) == sha(binary),
                            "Conflicting target system runtime: " + name)
                    shutil.copyfile(binary, destination)
                    destination.chmod(0o755)
                    installed[name] = destination
    return installed


def check_loaded(program, output, expected):
    require("not found" not in output, "Unresolved shared dependency for " + program)
    loaded = re.findall(r"^\s*(\S+) => (\S+)", output, re.MULTILINE)
    seen = set()
    for name, path in loaded:
        name = Path(name).name
        require(name not in seen and name in expected,
                "Unexpected loaded library for " + program + ": " + name)
        seen.add(name)
        require(Path(path).resolve() == expected[name].resolve(),
                program + " loaded library outside the staged owner/target closure: " + path)
    for path in re.findall(r"^\s*(/\S+) \(0x[0-9a-f]+\)", output, re.MULTILINE):
        name = Path(path).name
        require(name in expected and Path(path).resolve() == expected[name].resolve(),
                "Loader outside staged target closure: " + path)
    require(SONAME in seen, program + " did not load the installed owner library")


def validate(execution_root, runtime, libraries, archives, system_archives, architecture):
    machine = MACHINES[architecture]
    with tempfile.TemporaryDirectory(prefix="swss-nexthopgroup-runtime-") as temporary:
        root = Path(temporary)
        system = stage_system_runtime(system_archives, root, architecture)
        required = {LOADERS[architecture], "libc.so.6", "libstdc++.so.6", "libgcc_s.so.1"}
        require(required <= set(system), "Missing staged target runtime: " + repr(sorted(required - set(system))))
        declared = root / "declared-libraries"
        declared.mkdir()
        inputs = []
        skipped = []
        linked_owner = False
        for library in libraries:
            with library.open("rb") as stream:
                if stream.read(4) != b"\x7fELF":
                    continue
            name = soname(library, required=False)
            record = {"soname": name, "source": str(library.relative_to(execution_root)), "sha256": sha(library)}
            if name in TARGET_RUNTIME:
                skipped.append(dict(record, reason="use target Debian runtime, not execution toolchain libraries"))
                continue
            check_architecture(library, machine)
            if name.startswith("libnexthopgroup"):
                require(name == SONAME, "Competing declared libnexthopgroup runtime: " + name)
                linked_owner = True
                skipped.append(dict(record, reason="use installed owner runtime/debug pair"))
                continue
            require(PurePosixPath(name).name == name and name not in (".", ".."),
                    "Unsafe declared SONAME: " + name)
            destination = declared / name
            require(not destination.exists() or sha(destination) == sha(library),
                    "Conflicting declared shared library: " + name)
            shutil.copyfile(library, destination)
            inputs.append(record)
        require(linked_owner, "Declared fpmsyncd closure is missing libnexthopgroup")
        stage_archive(runtime, root)
        for archive in archives.values():
            stage_archive(archive, root)
        installed = installed_library(root, architecture)
        check_architecture(installed, machine)
        pair = check_debug(installed.resolve(), root, machine)
        check_architecture(root / pair["debug_path"], machine)
        binary = installed_program(root)
        environment = {key: value for key, value in os.environ.items()
                       if not key.startswith("LD_") and key not in
                       ("RUNFILES_DIR", "RUNFILES_MANIFEST_FILE", "TEST_SRCDIR", "GLIBC_TUNABLES")}
        environment["LD_BIND_NOW"] = "1"
        environment["LD_LIBRARY_PATH"] = ":".join(map(str, [installed.parent, declared, root / "system-libraries"]))
        native_loader = [str(system[LOADERS[architecture]]), "--inhibit-rpath", "",
                         "--library-path", environment["LD_LIBRARY_PATH"]]
        expected = dict(system, **{path.name: path for path in declared.iterdir()})
        expected[SONAME] = installed
        check_architecture(binary, machine)
        needed = check_needed("fpmsyncd", command("readelf", "-d", str(binary)))
        interpreter = re.search(r"Requesting program interpreter: ([^]]+)",
                                command("readelf", "-l", str(binary)))
        require(interpreter and Path(interpreter[1]).name == LOADERS[architecture],
                "Unexpected target ELF interpreter: fpmsyncd")
        output = command(*native_loader, "--list", str(binary), env=environment)
        check_loaded("fpmsyncd", output, expected)
        programs = {"fpmsyncd": {"sha256": sha(binary), "needed": needed,
                                "loader": output.replace(str(root), "<stage>")}}
        return {
            "architecture": architecture,
            "library_version": VERSION,
            "soname": SONAME,
            "programs": programs,
            "loader_command": [part.replace(str(root), "<stage>") for part in native_loader],
            "dependency_debug_pairs": [pair],
            "declared_libraries": inputs,
            "skipped_library_inputs": skipped,
            "system_libraries": {name: sha(path) for name, path in system.items()},
            "scope": (
                "Installed fpmsyncd dependency selection with owner runtime/debug "
                "TARs and a target Debian loader closure. No SWSS daemon or test "
                "program is started; default image search "
                "paths, Redis and forwarding behavior are not verified."
            ),
        }


def build_and_validate(source, bazel, options, run, architecture, runtime, evidence):
    evidence.mkdir(parents=True, exist_ok=True)
    run(bazel + ["build"] + options + list(TARGETS.values()) + list(SYSTEM_ARCHIVES.values()) + [LIBRARIES],
        log=evidence / "build.log")
    output_link = source / "bazel-out"
    require(output_link.is_symlink(), "Missing Bazel output symlink")
    execution_root = output_link.resolve(strict=True).parent
    require(execution_root.parent.name == "execroot" and
            (execution_root / "MODULE.bazel").samefile(source / "MODULE.bazel"),
            "Bazel output symlink does not identify this checkout execution root")

    def outputs(target):
        paths = [PurePosixPath(path) for path in
                 run(bazel + ["cquery"] + options + [target, "--output=files"], capture=True).splitlines()]
        require(paths and all(not path.is_absolute() and ".." not in path.parts for path in paths),
                "Missing or unsafe Bazel outputs: " + target)
        files = [execution_root / path for path in paths]
        require(all(path.is_file() for path in files), "Missing Bazel output files: " + target)
        return files

    archives = {}
    for name, label in TARGETS.items():
        files = outputs(label)
        require(len(files) == 1, "Expected one dependency archive: " + label)
        archives[name] = evidence / name
        shutil.copyfile(files[0], archives[name])
    system_archives = []
    for name, label in SYSTEM_ARCHIVES.items():
        files = outputs(label)
        require(len(files) == 1, "Expected one target runtime archive: " + label)
        destination = evidence / name
        shutil.copyfile(files[0], destination)
        system_archives.append(destination)
    report = validate(execution_root, runtime, outputs(LIBRARIES), archives, system_archives, architecture)
    report["archives"] = {name: {"target": TARGETS[name], "sha256": sha(path)} for name, path in archives.items()}
    report["target_runtime_archives"] = [{"target": SYSTEM_ARCHIVES[path.name], "path": path.name, "sha256": sha(path)}
                                        for path in system_archives]
    (evidence / "nexthopgroup-runtime.json").write_text(json.dumps(report, indent=2) + "\n")
    return report
