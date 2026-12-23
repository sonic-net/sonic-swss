"""Regressions for the installed libnexthopgroup runtime boundary."""

import io
import json
import os
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import verify_nexthopgroup_runtime as verifier
from verify_protobuf_runtime import check_debug


SONAME = "libnexthopgroup.so.0"
PAYLOAD = "libnexthopgroup.so.0.0.0"
MULTIARCH = {"amd64": "x86_64-linux-gnu", "arm64": "aarch64-linux-gnu"}
MACHINES = {"amd64": 62, "arm64": 183}
LOADERS = {"amd64": "ld-linux-x86-64.so.2", "arm64": "ld-linux-aarch64.so.1"}


def elf(machine=62, suffix=b"runtime"):
    header = bytearray(20)
    header[:6] = b"\x7fELF\x02\x01"
    struct.pack_into("<H", header, 18, machine)
    return bytes(header) + suffix


def write_tar(path, entries):
    with tarfile.open(path, "w") as archive:
        for name, data, kind in entries:
            member = tarfile.TarInfo(name)
            member.uid = member.gid = 0
            if kind == "symlink":
                member.type = tarfile.SYMTYPE
                member.linkname = data
                archive.addfile(member)
            elif kind == "hardlink":
                member.type = tarfile.LNKTYPE
                member.linkname = data
                archive.addfile(member)
            elif kind == "directory":
                member.type = tarfile.DIRTYPE
                archive.addfile(member)
            else:
                member.size = len(data)
                member.mode = 0o755
                archive.addfile(member, io.BytesIO(data))


class NexthopgroupRuntimeTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.stage = self.root / "stage"
        self.stage.mkdir()
        self.library_directory = "usr/lib/" + MULTIARCH["amd64"]

    def archive(self, entries, name="owner.tar"):
        path = self.root / name
        write_tar(path, entries)
        return path

    def owner(self, link=PAYLOAD, payload=None):
        entries = [(self.library_directory + "/" + PAYLOAD,
                    elf() if payload is None else payload, "file")]
        if link is not None:
            entries.append((self.library_directory + "/" + SONAME, link, "symlink"))
        return self.archive(entries)

    def test_needed_requires_one_expected_dynamic_edge(self):
        valid = "Shared library: [" + SONAME + "]\nShared library: [libc.so.6]"
        self.assertEqual(verifier.check_needed("fpmsyncd", valid), ["libc.so.6", SONAME])
        for output in ("Shared library: [libc.so.6]", "", valid + valid,
                       valid + "\nShared library: [libnexthopgroup.so.1]"):
            with self.subTest(output=output), self.assertRaisesRegex(ValueError, "DT_NEEDED"):
                verifier.check_needed("fpmsyncd", output)

    def test_architecture_rejects_wrong_cpu_and_truncated_elf(self):
        binary = self.root / "binary"
        for payload in (elf(183), b"\x7fELF", b"not ELF", elf().replace(b"\x02\x01", b"\x02\x02", 1)):
            binary.write_bytes(payload)
            with self.subTest(payload=payload), self.assertRaisesRegex(ValueError, "architecture"):
                verifier.check_architecture(binary, 62)
        binary.write_bytes(elf())
        verifier.check_architecture(binary, 62)

    def test_owner_requires_the_exact_soname_symlink(self):
        verifier.stage_archive(self.owner(), self.stage)
        with patch.object(verifier, "soname", return_value=SONAME):
            installed = verifier.installed_library(self.stage, "amd64")
        self.assertTrue(installed.is_symlink())
        self.assertEqual(installed.resolve().name, PAYLOAD)
        for link in (None, "missing.so", "./" + PAYLOAD, "/usr/lib/" + PAYLOAD):
            with self.subTest(link=link), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                with self.assertRaises((ValueError, tarfile.FilterError)):
                    verifier.stage_archive(self.owner(link), root)
                    with patch.object(verifier, "soname", return_value=SONAME):
                        verifier.installed_library(root, "amd64")

    def test_owner_rejects_a_regular_soname_alias_and_competing_library(self):
        entries = [(self.library_directory + "/" + PAYLOAD, elf(), "file"),
                   (self.library_directory + "/" + SONAME, elf(), "file")]
        verifier.stage_archive(self.archive(entries), self.stage)
        with patch.object(verifier, "soname", return_value=SONAME), self.assertRaisesRegex(ValueError, "symlink"):
            verifier.installed_library(self.stage, "amd64")
        (self.stage / self.library_directory / SONAME).unlink()
        (self.stage / self.library_directory / SONAME).symlink_to(PAYLOAD)
        (self.stage / self.library_directory / "libnexthopgroup.so.1").write_bytes(elf())
        with patch.object(verifier, "soname", return_value=SONAME), self.assertRaisesRegex(ValueError, "runtime inventory"):
            verifier.installed_library(self.stage, "amd64")

    def test_wrong_owner_soname_is_rejected(self):
        verifier.stage_archive(self.owner(), self.stage)
        with patch.object(verifier, "soname", return_value="libnexthopgroup.so.1"), self.assertRaisesRegex(ValueError, "SONAME"):
            verifier.installed_library(self.stage, "amd64")

    def test_archives_reject_unsafe_entries_links_and_duplicate_paths(self):
        unsafe = [
            [("../outside", b"bad", "file")],
            [("/absolute", b"bad", "file")],
            [("usr/lib/escape", "../../../outside", "symlink")],
            [("usr/lib/escape", "/outside", "symlink")],
            [("usr/lib/escape", "outside", "hardlink")],
            [("usr/lib/payload", b"first", "file"), ("./usr/lib/payload", b"second", "file")],
        ]
        for entries in unsafe:
            with self.subTest(entries=entries), self.assertRaises((ValueError, tarfile.FilterError)):
                verifier.stage_archive(self.archive(entries), self.stage)
        self.assertFalse((self.root / "outside").exists())

    def test_debug_archive_cannot_overwrite_owner_runtime(self):
        verifier.stage_archive(self.owner(), self.stage)
        changed = self.archive([(self.library_directory + "/" + PAYLOAD, elf(suffix=b"changed"), "file")], "debug.tar")
        with self.assertRaisesRegex(ValueError, "overwrite"):
            verifier.stage_archive(changed, self.stage)

    def test_installed_program_must_be_a_regular_executable(self):
        for entries in ([], [("usr/bin/fpmsyncd", "other", "symlink")],
                        [("usr/bin/fpmsyncd", elf(), "file"), ("./usr/bin/fpmsyncd", elf(), "file")]):
            with self.subTest(entries=entries), self.assertRaises(ValueError):
                verifier.stage_archive(self.archive(entries), self.stage)
                verifier.installed_program(self.stage)

    def test_loader_rejects_host_runfiles_and_undeclared_fallbacks(self):
        verifier.stage_archive(self.owner(), self.stage)
        installed = self.stage / self.library_directory / SONAME
        libc = self.stage / "libc.so.6"
        libc.write_bytes(elf())
        expected = {SONAME: installed, "libc.so.6": libc}
        output = SONAME + " => " + str(installed) + " (0x0)\nlibc.so.6 => " + str(libc) + " (0x0)\nlinux-vdso.so.1 (0x0)"
        verifier.check_loaded("fpmsyncd", output, expected)
        for wrong in (output.replace(str(installed), "/usr/lib/" + SONAME),
                      output.replace(str(installed), "/bazel/runfiles/" + SONAME),
                      output.replace(str(libc), "/lib/libc.so.6"),
                      output + "\nlibother.so => /usr/lib/libother.so (0x0)",
                      output + "\n" + SONAME + " => " + str(installed) + " (0x0)",
                      "libc.so.6 => " + str(libc) + " (0x0)",
                      output + "\nlibother.so => not found"):
            with self.subTest(output=wrong), self.assertRaises(ValueError):
                verifier.check_loaded("fpmsyncd", wrong, expected)

    def test_system_runtime_copies_target_elf_not_absolute_debian_symlinks(self):
        archive = self.archive([
            (self.library_directory + "/libc.so.6", elf(), "file"),
            (self.library_directory + "/" + LOADERS["amd64"], elf(), "file"),
            ("usr/lib64/" + LOADERS["amd64"], "/lib/x86_64-linux-gnu/" + LOADERS["amd64"], "symlink"),
        ], "libc.tar")
        with patch.object(verifier, "soname", side_effect=lambda path, required=False: path.name):
            libraries = verifier.stage_system_runtime([archive], self.stage, "amd64")
        self.assertEqual(set(libraries), {"libc.so.6", LOADERS["amd64"]})
        self.assertTrue(all(path.is_file() and not path.is_symlink() for path in libraries.values()))
        self.assertFalse((self.stage / "usr/lib64").exists())
        wrong = self.archive([(self.library_directory + "/libc.so.6", elf(183), "file")], "wrong-libc.tar")
        with patch.object(verifier, "soname", return_value="libc.so.6"), self.assertRaisesRegex(ValueError, "architecture"):
            verifier.stage_system_runtime([wrong], self.stage, "amd64")

    def test_system_runtime_accepts_versioned_stdc_and_skips_unused_libc_objects(self):
        archive = self.archive([
            (self.library_directory + "/libstdc++.so.6.0.33", elf(), "file"),
            (self.library_directory + "/libstdc++.so.6", "libstdc++.so.6.0.33", "symlink"),
            (self.library_directory + "/libnss_files.so.2", elf(), "file"),
        ], "libstdcxx.tar")
        with patch.object(verifier, "soname", return_value="libstdc++.so.6"):
            installed = verifier.stage_system_runtime([archive], self.stage, "amd64")
        self.assertEqual(set(installed), {"libstdc++.so.6"})
        self.assertFalse(installed["libstdc++.so.6"].is_symlink())

    def test_target_archives_reject_unsafe_paths_and_conflicting_payloads(self):
        for entries in ([('../outside', elf(), 'file')], [('/absolute', elf(), 'file')]):
            with self.subTest(entries=entries), self.assertRaises(ValueError):
                verifier.stage_system_runtime([self.archive(entries)], self.stage, "amd64")
        first = self.archive([(self.library_directory + "/libc.so.6", elf(), "file")], "first.tar")
        second = self.archive([(self.library_directory + "/libc.so.6", elf(suffix=b"different"), "file")], "second.tar")
        with patch.object(verifier, "soname", return_value="libc.so.6"), self.assertRaisesRegex(ValueError, "Conflicting"):
            verifier.stage_system_runtime([first, second], self.stage, "amd64")

    def fixture(self, architecture="amd64"):
        machine = MACHINES[architecture]
        directory = "usr/lib/" + MULTIARCH[architecture]
        runtime = self.archive([("usr/bin/fpmsyncd", elf(machine), "file")], "swss.tar")
        owner = self.archive([(directory + "/" + PAYLOAD, elf(machine), "file"),
                              (directory + "/" + SONAME, PAYLOAD, "symlink")], "owner-runtime.tar")
        debug = self.archive([("usr/lib/debug/.build-id/ab/cdef.debug", elf(machine, b"symbols"), "file")], "owner-debug.tar")
        system = self.archive([(directory + "/" + name, elf(machine), "file")
                               for name in (LOADERS[architecture], "libc.so.6", "libstdc++.so.6", "libgcc_s.so.1")], "system.tar")
        declared = self.root / "libdependency.so.1"
        declared.write_bytes(elf(machine, b"dependency"))
        toolchain = self.root / "libstdc++.so.6"
        toolchain.write_bytes(elf(183 if machine == 62 else 62, b"execution-toolchain"))
        linked = self.root / SONAME
        linked.write_bytes(elf(machine, b"ordinary-release-link"))
        return runtime, [declared, toolchain, linked], {"nexthopgroup-runtime.tar": owner, "nexthopgroup-debug.tar": debug}, [system]

    def fake_command(self, calls, architecture="amd64"):
        def command(*args, env=None):
            calls.append((args, env))
            if args[0] == "readelf":
                path = Path(args[-1])
                if args[1] == "-l":
                    interpreter = "/lib64/" + LOADERS[architecture] if architecture == "amd64" else "/lib/" + LOADERS[architecture]
                    return "Requesting program interpreter: " + interpreter + "]"
                if path.name == "fpmsyncd":
                    return "Shared library: [" + SONAME + "]\nShared library: [libc.so.6]"
                return "Library soname: [" + (SONAME if path.name == PAYLOAD else path.name) + "]"
            self.assertIn("--list", args)
            library_path = args[args.index("--library-path") + 1].split(":")
            owned = Path(library_path[0]) / SONAME
            system = next(Path(path) for path in library_path if (Path(path) / "libc.so.6").exists())
            return SONAME + " => " + str(owned) + " (0x0)\nlibc.so.6 => " + str(system / "libc.so.6") + " (0x0)"
        return command

    def test_validate_uses_target_loader_without_executing_programs(self):
        for architecture in MACHINES:
            with self.subTest(architecture=architecture):
                runtime, libraries, archives, system = self.fixture(architecture)
                calls = []
                pair = {"debug_path": "usr/lib/debug/.build-id/ab/cdef.debug", "build_id": "abcdef"}
                with patch.object(verifier, "command", side_effect=self.fake_command(calls, architecture)), \
                        patch.object(verifier, "soname", side_effect=lambda path, required=True: SONAME if path.name == PAYLOAD else path.name), \
                        patch.object(verifier, "check_debug", return_value=pair), \
                        patch.dict(os.environ, {"LD_PRELOAD": "/evil.so", "LD_AUDIT": "/audit.so", "LD_LIBRARY_PATH": "/host", "LD_DEBUG_OUTPUT": "/hidden", "RUNFILES_DIR": "/runfiles", "TEST_SRCDIR": "/runfiles"}):
                    report = verifier.validate(self.root, runtime, libraries, archives, system, architecture)
                self.assertEqual(set(report["programs"]), {"fpmsyncd"})
                self.assertNotIn("public_c_api", report)
                self.assertEqual(report["architecture"], architecture)
                loader_calls = [(args, env) for args, env in calls if args[0] != "readelf"]
                self.assertEqual(len(loader_calls), 1)
                self.assertEqual(sum("--list" in args for args, _ in loader_calls), 1)
                for args, environment in loader_calls:
                    self.assertIn("system-libraries/" + LOADERS[architecture], args[0])
                    self.assertEqual(args[1:3], ("--inhibit-rpath", ""))
                    self.assertNotIn("/host", environment["LD_LIBRARY_PATH"])
                    self.assertEqual(environment["LD_BIND_NOW"], "1")
                    for key in ("LD_PRELOAD", "LD_AUDIT", "LD_DEBUG_OUTPUT", "RUNFILES_DIR", "TEST_SRCDIR"):
                        self.assertNotIn(key, environment)
                listed, environment = loader_calls[0]
                self.assertTrue(listed[-1].endswith("usr/bin/fpmsyncd"))
                self.assertNotIn("LD_DEBUG", environment)
                self.assertEqual([entry["soname"] for entry in report["declared_libraries"]], ["libdependency.so.1"])

    def test_validate_propagates_debug_mismatch(self):
        fixture = self.fixture()
        message = "Missing matching dependency symbols"
        with patch.object(verifier, "soname", side_effect=lambda path, required=True: SONAME if path.name == PAYLOAD else path.name), \
                patch.object(verifier, "check_debug", side_effect=ValueError(message)), \
                self.assertRaisesRegex(ValueError, message):
            verifier.validate(self.root, *fixture, "amd64")

    def test_validate_rejects_missing_target_loader_and_wrong_debug_architecture(self):
        runtime, libraries, archives, system = self.fixture()
        write_tar(system[0], [(self.library_directory + "/libc.so.6", elf(), "file")])
        with patch.object(verifier, "soname", side_effect=lambda path, required=True: SONAME if path.name == PAYLOAD else path.name), \
                patch.object(verifier, "check_debug", return_value={"debug_path": "usr/lib/debug/.build-id/ab/cdef.debug"}), \
                self.assertRaisesRegex(ValueError, "target runtime"):
            verifier.validate(self.root, runtime, libraries, archives, system, "amd64")
        runtime, libraries, archives, system = self.fixture()
        write_tar(archives["nexthopgroup-debug.tar"], [("usr/lib/debug/.build-id/ab/cdef.debug", elf(183), "file")])
        with patch.object(verifier, "soname", side_effect=lambda path, required=True: SONAME if path.name == PAYLOAD else path.name), \
                patch.object(verifier, "check_debug", return_value={"debug_path": "usr/lib/debug/.build-id/ab/cdef.debug"}), \
                self.assertRaisesRegex(ValueError, "architecture"):
            verifier.validate(self.root, runtime, libraries, archives, system, "amd64")


class BuildIntegrationTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.source = self.root / "checkout"
        self.source.mkdir()
        (self.source / "MODULE.bazel").write_text("module(name='fixture')")
        self.execution_root = self.root / "execroot/fixture"
        self.execution_root.mkdir(parents=True)
        (self.execution_root / "MODULE.bazel").symlink_to(self.source / "MODULE.bazel")
        (self.execution_root / "bazel-out").mkdir()
        (self.source / "bazel-out").symlink_to(self.execution_root / "bazel-out")
        external = self.root / "external"
        external.mkdir()
        (self.execution_root / "external").symlink_to(external)
        self.files = {}
        targets = list(verifier.TARGETS.values()) + list(verifier.SYSTEM_ARCHIVES.values()) + [verifier.LIBRARIES]
        for index, label in enumerate(targets):
            path = external / (str(index) + ".data")
            path.write_bytes(elf(suffix=label.encode()))
            self.files[label] = "external/" + path.name
        self.calls = []
        self.runtime = self.source / "swss.tar"
        self.runtime.write_bytes(b"runtime fixture")
        self.evidence = self.root / "evidence"

    def bazel_run(self, args, capture=False, log=None):
        self.calls.append(args)
        if args[1] == "cquery":
            return self.files[args[-2]] + "\n"
        self.assertEqual(args[1], "build")
        return ""

    def build(self):
        return verifier.build_and_validate(self.source, ["bazel"], ["--config=release"], self.bazel_run,
                                           "amd64", self.runtime, self.evidence)

    def test_build_queries_only_runtime_inputs_then_retains_evidence(self):
        with patch.object(verifier, "validate", return_value={"architecture": "amd64"}) as validate:
            report = self.build()
        built = self.calls[0]
        targets = set(verifier.TARGETS.values()) | set(verifier.SYSTEM_ARCHIVES.values()) | {verifier.LIBRARIES}
        self.assertEqual(set(built[3:]), targets)
        self.assertEqual({args[-2] for args in self.calls[1:]}, targets)
        args = validate.call_args.args
        self.assertEqual(args[0], self.execution_root)
        self.assertEqual(args[1], self.runtime)
        self.assertEqual(set(args[3]), set(verifier.TARGETS))
        self.assertEqual(len(args[4]), 3)
        self.assertEqual(json.loads((self.evidence / "nexthopgroup-runtime.json").read_text()), report)
        self.assertEqual({item["target"] for item in report["target_runtime_archives"]}, set(verifier.SYSTEM_ARCHIVES.values()))

    def test_missing_duplicate_and_unsafe_cquery_outputs_fail_without_validation(self):
        target = next(iter(verifier.TARGETS.values()))
        for output in ("", "../outside", "/absolute", "external/missing", self.files[target] + "\n" + self.files[target]):
            with self.subTest(output=output), patch.object(verifier, "validate") as validate, self.assertRaises(ValueError):
                self.files[target] = output
                self.build()
            validate.assert_not_called()

    def test_validation_failure_is_not_suppressed_or_recorded_as_success(self):
        with patch.object(verifier, "validate", side_effect=ValueError("Loader failure")), self.assertRaisesRegex(ValueError, "Loader failure"):
            self.build()
        self.assertFalse((self.evidence / "nexthopgroup-runtime.json").exists())


class PackagingIntegrationTest(unittest.TestCase):
    def test_package_validation_invokes_nexthopgroup_after_swss_and_libteam(self):
        import ci_runtime_package as ci

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            (root / ".bazelversion").write_text("8.5.1")
            (root / "MODULE.bazel.lock").write_text("{}")
            contract = root / "contract.json"
            contract.write_text("{}")
            xml = root / "bazel-testlogs/crates/countersyncd/common_rust_test/test.xml"
            xml.parent.mkdir(parents=True)
            xml.write_text("<testsuite/>")
            runtime = root / "swss-runtime.tar"
            write_tar(runtime, [("usr/bin/orchagent", elf(), "file")])
            debug = root / "swss-debug.tar"
            write_tar(debug, [])
            artifacts = root / "artifacts"
            order = []

            def run(args, capture=False, log=None):
                if args[:2] == ["dpkg", "--print-architecture"]:
                    return "amd64"
                if args == ["bazel", "--version"]:
                    return "bazel 8.5.1"
                if args[:2] == ["bazel", "cquery"]:
                    return str(runtime if args[-2] == ci.TARGETS["runtime"] else debug)
                if args[:3] == ["bazel", "mod", "graph"]:
                    return '{"fixture": {}}'
                return ""

            def verify(*args):
                order.append("swss")
                return {"native_contract": {"sha256": "fixture"}, "installed_files": 1, "elf_pairs": [], "gdb": []}

            def dependency(name):
                def validate(*args):
                    order.append(name)
                    return {"status": "passed"}
                return validate

            argv = ["ci_runtime_package", "--architecture", "amd64", "--artifact-directory", str(artifacts), "--native-contract", str(contract)]
            with patch.object(ci, "ROOT", root), patch.object(ci, "run", side_effect=run), \
                    patch.object(ci.platform, "system", return_value="Linux"), \
                    patch.object(ci.platform, "machine", return_value="x86_64"), \
                    patch.object(ci.platform, "freedesktop_os_release", return_value={"ID": "debian", "VERSION_CODENAME": "trixie"}), \
                    patch.object(ci, "read_contract", return_value=({}, {"sha256": "fixture"})), \
                    patch.object(ci, "verify", side_effect=verify), \
                    patch.object(ci, "verify_rust_dependencies", return_value={}), \
                    patch.object(ci, "build_and_validate", side_effect=dependency("protobuf")), \
                    patch.object(ci, "validate_libteam", side_effect=dependency("libteam")), \
                    patch.object(ci, "validate_nexthopgroup", side_effect=dependency("nexthopgroup")) as nhg, \
                    patch.object(sys, "argv", argv), patch("builtins.print"):
                ci.main()
            self.assertEqual(order, ["swss", "protobuf", "libteam", "nexthopgroup"])
            self.assertEqual(nhg.call_args.args[-2:], (artifacts / runtime.name, artifacts / "nexthopgroup"))
            report = json.loads((artifacts / "validation.json").read_text())
            self.assertEqual(report["nexthopgroup_runtime"], {"status": "passed"})


class DebugPairTest(unittest.TestCase):
    def test_build_id_dwarf_and_debuglink_crc_must_match(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            binary = root / PAYLOAD
            binary.write_bytes(elf())
            debug = root / "usr/lib/debug/.build-id/ab/cdef.debug"
            debug.parent.mkdir(parents=True)
            debug.write_bytes(elf(suffix=b"DWARF"))

            def run(*args, env=None):
                if args[:2] == ("readelf", "-n"):
                    return "Build ID: abcdef\n"
                if args[:2] == ("readelf", "-SW"):
                    return ".debug_info" if Path(args[-1]) == debug else ".gnu_debuglink"
                if args[0] == "objcopy":
                    name = debug.name.encode() + b"\0"
                    raw = name + b"\0" * (-len(name) % 4) + struct.pack("<I", zlib.crc32(debug.read_bytes()))
                    Path(args[2].split("=", 1)[1]).write_bytes(raw)
                    return ""
                raise AssertionError(args)

            with patch("verify_protobuf_runtime.command", side_effect=run):
                pair = check_debug(binary, root, 62)
            self.assertEqual(pair["build_id"], "abcdef")
            for mismatch in ("id", "dwarf", "crc"):
                def changed(*args, env=None):
                    if mismatch == "id" and args[:2] == ("readelf", "-n") and Path(args[-1]) == debug:
                        return "Build ID: 123456\n"
                    if mismatch == "dwarf" and args[:2] == ("readelf", "-SW") and Path(args[-1]) == debug:
                        return ""
                    result = run(*args, env=env)
                    if mismatch == "crc" and args[0] == "objcopy":
                        section = Path(args[2].split("=", 1)[1])
                        section.write_bytes(section.read_bytes()[:-4] + b"\0" * 4)
                    return result
                with self.subTest(mismatch=mismatch), patch("verify_protobuf_runtime.command", side_effect=changed), self.assertRaises(ValueError):
                    check_debug(binary, root, 62)


if __name__ == "__main__":
    unittest.main()
