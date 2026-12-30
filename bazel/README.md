# SWSS Bazel CI validation

For build commands and routine source, dependency or program changes, start
with the [maintainer guide](../tools/bazel/README.md). Normal builds load the
maintained component BUILD files directly. These helpers validate the same
feature in CI and should be updated alongside its build definitions.

## Run the production checks

Run helper tests without configuring Automake or compiling SWSS:

```sh
python3 -m unittest discover -s bazel/tests -v
```

Before building locally, run the same input preparation used by native CI and
C++ CodeQL from the repository root:

```sh
bash bazel/ci_downloader.sh
```

The script verifies the pinned shared GitHub reader, Cosmos manifest and public
downloader configuration before running the reader. It prepares the complete
five-file Cosmos set, including both ARM64 launcher names, with the original
sizes and hashes. Only after verification succeeds does it publish the downloader
configuration and `--distdir` in
`artifacts/validation/swss-github-inputs.bazelrc`. The tracked `.bazelrc` imports
these defaults before submodule configuration and
`.bazelrc.user`, so an existing private downloader configuration takes precedence.
The script leaves `.bazelrc.user` unchanged. Repeated preparation replaces the
generated defaults instead of appending settings; failed preparation leaves them
unchanged. Local inputs and caches live under `artifacts/swss-github-inputs`;
CI uses `$RUNNER_TEMP/swss-github-inputs`. The bootstrap hashes and member receipts
are retained under `artifacts/validation` in both cases. Repeated invocations
verify and reuse matching cached files.

Stop if preparation fails. Raw bootstrap URLs must return HTTP 200 without a
redirect, and the shared reader checks every asset redirect and selected member.
This supplies the declared Cosmos bytes; it does not disable all build network
access. Bazel can fall back to declared URLs if a distdir input is later removed
or changed, and unrelated downloads retain their existing configuration.

To reproduce native CI, first [configure Automake and record its build contract](native-build-contract.md#configure-the-native-source-inventory)
in a native Debian Trixie environment. Then run from the repository root:

```sh
python3 bazel/ci_production.py build \
  --architecture amd64 \
  --native-contract /absolute/path/to/native-build-contract.json \
  --artifact-directory /absolute/path/to/empty-output-directory
```

Use `--architecture arm64` on a native ARM64 host. Add `--mode clean` to use a
fresh Bazel output base, disable action-result reuse and run the normal process
sandbox. The [workflow](../.github/workflows/bazel.yml) supports the same mode
through its `clean` input or a `Bazel-Clean: true` trailer on the PR head commit.

## What CI checks

### Merge-queue policy and rollout

The Bazel workflow runs on PRs, pushes to `master`, and `merge_group` events.
The separate `Merge readiness` workflow reports a commit status named
`Merge readiness` using code checked out from the trusted default branch,
never code from a PR or queue branch.

On PR heads, the status preserves the existing mandatory checks: the Azure
pipeline and its AMD64, ARM64, ARMHF, Docker and VS-test checks, EasyCLA,
Semgrep, and VS coverage. Bazel is **not mandatory on PRs**. If a required
check has reported against the test-merge commit, that result takes precedence
only over the same producer's PR-head result. Other producers' head results
remain required. Expected GitHub App identities are preserved for
EasyCLA, Semgrep and coverage.

On queue commits, the status requires successful `Bazel production (AMD64)`
and `Bazel production (ARM64)` jobs, and ignores the PR-only checks. Skipped,
cancelled or neutral Bazel jobs do not satisfy the queue policy. Other workflows
do not subscribe to `merge_group`; the Azure push trigger already includes
only `master` and release branches, not `gh-readonly-queue/*`.

The reporter reconciles only the PRs identified by a CI event or its
commit-associated PR lookup. Bazel merge-group workflow events reconcile
only their queue SHA, without enumerating PRs or queue refs. There are no
scheduled or full-repository scans. Manual runs require a `pull_request`
number; rerun the relevant CI workflow to retry queue reconciliation.
A read-only job resolves the publication SHAs first. Report jobs serialize
fresh evaluation and publication by destination SHA across PR-head,
test-merge, and manual events, with independent jobs for unrelated SHAs.
This avoids holding a hosted runner while waiting for
Azure pipelines that can exceed GitHub's six-hour job limit. Missing or pending
results never pass the gate. Unchanged gate states are not reposted; a missing
pending status is published explicitly. Evaluations sharing a head SHA are
combined conservatively, retaining test-merge precedence as input. Actions checks
must come from the intended workflow; independent producers cannot mask failures.
PR reconciliation failures revoke known PR-head statuses without invalidating
independently evaluated queue commits; queue errors are isolated per SHA.
Event PR metadata and an independent associated-PR lookup identify affected
heads without repository-wide discovery, including test-merge-to-head mapping.
Queue readiness requires the latest Bazel merge-group run/attempt to complete
successfully and all configured gates to pass; unfinished or missing gates
cannot reuse an earlier run's success. Run metadata is rechecked after reading
the latest jobs. Delayed events from older executions cannot override
verified completion of the current run. A queue SHA also identified as a PR head in the event payload is blocked
because one status cannot represent both policies independently.
Revocation remains best effort if all target discovery or status writes fail.

**Activation blocked:** GitHub Actions is a shared app, not a unique identity
for this reporter. Another workflow can emit a check named `Merge readiness`.
Do not replace existing required checks or activate aggregate enforcement until
a separately trusted reporter identity is configured. This decision is deferred;
the steps below describe the intended rollout, not permission to activate it now.

After this change is merged, a repository administrator must:

1. Run `Merge readiness` manually with a `pull_request` number and verify its status.
2. Replace the individual required status checks in the `master` protection
   rule with **only** `Merge readiness`, selecting GitHub Actions as its source.
   Do not additionally require the individual Bazel checks: that would also
   make Bazel mandatory on PRs. Keep review and other non-CI protections.
3. Enable **Require merge queue** for `master`, with an allowed merge method
   such as squash. Start with build concurrency 1, merge limits 1, and a
   180-minute status timeout to allow the 90-minute Bazel jobs plus runner
   scheduling and status reconciliation.
4. Enqueue a test PR. Verify both Bazel jobs build the queue SHA, the
   `Merge readiness` status passes on that SHA, and PR-only CI is not rerun
   or awaited in the queue.

These settings are not changed by merging a workflow PR. Do not remove the
existing required checks before the reporter is available on `master`. If new
mandatory PR checks are introduced later, update `PR_CHECKS` in
`.github/scripts/merge_readiness.py` as part of the same policy change.

Run the gate's focused tests locally with:

```sh
python3 -m unittest discover -s .github/scripts/tests -v
```

### Production validation

The Bazel workflow builds the normal Trixie release configuration on native
AMD64 and ARM64 runners. It queries production programs through
`//dist:cpp_binaries`, builds each label and the aggregate, and verifies exactly
one executable per program. It checks ELF architecture, position-independent
executable format, RELRO and immediate symbol binding. Both architectures run
`//gcovpreload:gcovpreload_test` with test-result reuse disabled to prove the
constructor-only preload library installs its signal handlers at startup.
The workflow also runs the pinned Buildifier formatting check.

Each job configures Automake independently. The
[native contract comparison](native-build-contract.md) checks the selected
programs and sources, target compiler/linker options, local include order and
mapped dependency labels against the configured Bazel targets. It rejects
missing or extra programs and sources. The full reference documents the JSON
schema, option classifications, reviewed toolchain boundary and intentional
differences.

The uploaded inspection bundle contains executables, build/test logs, the
resolved module graph and generated `MODULE.bazel.lock`, the native contract,
the configured production graph and rule capture, the comparison result, and
a JSON build receipt binding inputs and outputs to checksums and the checkout
revision. Local builds, Bazel CI and C++ CodeQL use SONiC registry `main` plus
BCR, including the published `libteam@1.31.0.sonic.1` module. CI requires an
unchanged tracked `.bazelrc` and records the observed registry revision alongside
the declared and effective configurations, without rewriting the endpoint.
The shared reader, manifest and public downloader configuration are pinned
together in `bazel/ci_downloader.sh`, independently of the module catalog. The
build receipt hashes the effective configuration. The generated module graph and
lock record the selected direct and transitive dependency versions.

Standalone SWSS builds use the checksum-pinned Sairedis source archive in
[MODULE.bazel](../MODULE.bazel) so its SAI stub generator runs on the execution
platform. Bazel applies this archive override only when SWSS is the root
workspace. Downstream builds that import SWSS resolve Sairedis through their own
root configuration.

The comparison does not inspect toolchain actions, response files, transitive
provider paths, external header precedence, native link ordering or runtime
equivalence. DEBUG, ASAN, GCOV, Rust and Cargo settings remain outside the
native C++ comparison.

## Rust validation

Each native AMD64/ARM64 job also builds `countersyncd` in the release
configuration, executes its version command and runs
`//crates/countersyncd:common_rust_test`. The test creates and clones a native
Common string, drops the original and roundtrips the surviving value through
SWSS's JSON serializer. This checks native linkage and shared Serde traits
without starting Redis.

The public test stages Common's declared runtime archive before executing the
Rust test binary, including ZeroMQ's transitive `libsodium.so.23` dependency.
The internal binary is private and tagged `manual` so wildcard test selections
do not also run it without that runtime. The version check uses the same
owner-provided runtime helper; the production binary and package stay unchanged.

The job inspects the declared Rust dependencies of both the program and test.
It requires Common's public library target and the `serde` and `serde_core`
targets provided by the registry-published `sonic-rust-deps` module. Both Common
and SWSS declare their Rust library dependencies directly through that module,
so sharing also holds when they are dependencies of another build. Common no
longer re-exports Serde. Keep the direct list in
`crates/countersyncd/BUILD.bazel` aligned with its Cargo manifest; the shared
module owns the pinned third-party crate graph and its feature union.
The graph report also retains configuration IDs; host tools and target
libraries may compile separate artifacts of the same shared target. The `sonic-swss-rust-metadata-*` artifacts retain the
program, test results, resolved target lists, tracked Cargo inputs and generated
`MODULE.bazel.lock`. No preparation script or `Cargo.Bazel.lock` is needed.

To repeat the Rust checks on native Debian Trixie:

```sh
bazel test --config=release --test_output=errors \
  //crates/countersyncd:countersyncd \
  //crates/countersyncd:common_rust_test
runtime_test_tmpdir="$(mktemp -d /tmp/sonic-swss-runtime.XXXXXX)"
bazel run --config=release --run_under="/usr/bin/env TEST_TMPDIR=$runtime_test_tmpdir" \
  //crates/countersyncd:countersyncd_with_runtime -- --version
python3 bazel/verify_rust_dependencies.py \
  --architecture amd64 --artifact-directory artifacts/rust
```

On native ARM64, add `--config=aarch64` to the Bazel commands and use
`--architecture arm64`. These checks cover the program's build and Common
interface; they do not start the daemon or validate a container image.

## Runtime and debug package validation

Each native AMD64/ARM64 production job builds the runtime and detached-symbol
targets and checks all 65 installed files and 30 ELF/debug pairs, including C++
and Rust source lookup with GDB. Package validation is part of the production
check, after the independent C++ and Rust artifacts have been uploaded.

To build, validate and retain the same package evidence locally, configure
Automake and [record the native contract](native-build-contract.md#configure-the-native-source-inventory)
first, then run in native Debian Trixie:

```sh
python3 bazel/ci_runtime_package.py \
  --architecture amd64 \
  --native-contract /absolute/path/to/native-build-contract.json \
  --artifact-directory /absolute/path/to/empty-package-output-directory
```

Use `--architecture arm64` on a native ARM64 host. To inspect already-built
tars for installed paths, data bytes, ownership, permissions, ELF architecture,
build IDs, debug-link checksums and GDB source-line lookup, run:

```sh
python3 bazel/verify_runtime_package.py --architecture amd64 \
  --native-contract /absolute/path/to/native-build-contract.json \
  --runtime bazel-bin/dist/swss_pkg_rttar.tar \
  --debug bazel-bin/dist/swss_pkg.debug_symbols.tar
```

Use `bazel cquery --config=release //dist:swss_pkg --output=files` and the
`.debug_symbols` target for exact paths when the output layout differs. The
verifier requires a contract from the same checkout revision and native
architecture. It compares every installed path, mode and data file with the
native inventory and `debian/swss.install`.

The `sonic-swss-packages-amd64` and `sonic-swss-packages-arm64` artifacts contain
the runtime tar, matching symbols, native contract, validation report, resolved
module graph, generated lockfile, build log and dependency runtime evidence.
They also retain the Common/Serde test and graph results used by package
validation. Their manifest records the tested revision, native architecture,
target platform and file hashes. These tars do not establish full daemon
runtime or installed-image behavior.

## Source Protobuf runtime validation

SWSS and DASH share the source-built Protobuf 3.21.12 runtime from
`protobuf-legacy`, whose consumer target links `libprotobuf.so.32`. DASH's
compiler is built from the same upstream release. SWSS's APT dependency set
does not import Protobuf headers or runtime libraries. The selected Common
ZeroMQ transport uses its binary serializer; the selected SAI Redis libraries
do not enable the optional gRPC/DASH-SAI backend.

Native CI also runs `//bazel:protobuf_runtime_test` against orchagent's declared
dependency set. It serializes a DASH message and verifies that the loaded
Protobuf functions belong to one shared runtime. CI checks the actual orchagent
executable with the native loader's `--list` option using separately staged
source-built DASH and Protobuf runtime archives. The ELF bytes remain unchanged.
For this temporary stage, `--inhibit-rpath ""` and `--library-path` select the
staged libraries, and exact path checks reject fallback to another Protobuf or
DASH library. The native test also executes DASH serialization against these
packaged libraries.

Package CI repeats these checks on `usr/bin/orchagent` extracted from the SWSS
runtime tar. It stages DASH and Protobuf archives separately, executes the DASH
serialization probe and verifies the dependencies' matching debug pairs. The
package report records this as `protobuf_runtime`; retained dependency artifacts
live under `dependencies/`. SWSS's installed payload stays unchanged.

This does not check complete orchagent relocation, default installed-system
library search paths or Redis/SAI daemon behavior. Package and RPATH checks
remain separate. Both dependencies' matching debug archives, ELF identities,
build IDs and debug checksums are retained with the evidence. SWSS's installed
inventory stays separate from these dependency payloads.

## CodeQL coverage

The C++ CodeQL job builds the production programs, selected GCOV preload
sources and the DASH/Protobuf runtime test after analyzer initialization, with
action caches disabled. Test programs compile without execution; packaging
remains in native CI. The extraction receipt reads the retained production
graph from its own build receipt and requires both native test source files
alongside those production sources. It verifies the graph hash, checkout
revision and build-definition digest without configuring Automake.

Tracing excludes the pinned SAI and shared build-tools preparation actions,
which start no C/C++ compiler, so CodeQL's preload does not enter their strict
runtime dependency checks. This exception matches exact preparation scripts,
output paths, architectures and archive arguments; a Lua regression check runs
before analyzer initialization. SAI metadata and SWSS sources compile in
separate Bazel actions with the standard C++ matchers active. The receipt
requires extraction of all selected tracked sources and records additional
and excluded paths. It does not claim historical analyzer parity or runtime
coverage.

## Helper ownership

| Helper | Purpose |
| --- | --- |
| [native_build_contract.py](native_build_contract.py) | Reads configured Automake sources, install paths and compiler/linker settings into an independent JSON contract. |
| [production_graph.py](production_graph.py) | Captures configured Bazel programs and sources for native comparison and CodeQL coverage. |
| [compare_build_contract.py](compare_build_contract.py) | Compares the retained native contract and configured Bazel rules. |
| [ci_production.py](ci_production.py) | Builds, inspects and records production outputs and their validation receipts. |
| [verify_protobuf_runtime.py](verify_protobuf_runtime.py) | Checks staged DASH and Protobuf runtime libraries. |
| [verify_rust_dependencies.py](verify_rust_dependencies.py) | Checks that countersyncd and its Common test use the owning library and one set of Serde targets. |
| [verify_runtime_package.py](verify_runtime_package.py) | Validates installed SWSS files and matching C++/Rust debug symbols against the native contract. |
| [ci_runtime_package.py](ci_runtime_package.py) | Builds and validates runtime/debug archives, including installed-orchagent Protobuf checks, and records package evidence. |

## Source-owned libteam

`teamsyncd` uses the registry's SONiC-patched `libteam` and `libteamdctl`
providers. `tlm_teamd` uses only `libteamdctl` plus its existing Jansson
provider; `teammgrd` has no libteam link dependency. The independent Automake
contract comparison verifies these public provider mappings. Host
`libteam-dev` is still used when configuring that independent Make baseline;
it is not a Bazel compilation or runtime input.

`//dist:libteam_runtime` and `//dist:libteam_debug` expose the two owner's TAR
pairs for image consumers. They remain separate from `//dist:swss_pkg`.
`//dist:runtime_packages.json` consumes library-only owner metadata, so it does
not advertise `libteam-utils` or install the owner's tools. Image integration
must install these exact runtime TARs and matching debug TARs alongside SWSS;
this source PR does not change any Docker image.

The existing package CI runs `@libteam//:consumer_test` with test-result reuse
disabled, retains the four TARs and their hashes, verifies both ELF/debug
pairs, and checks installed `teamsyncd` and `tlm_teamd` loader resolution
against those TARs. It rejects host libteam fallback and checks that
`teammgrd` has no libteam dependency. It uses the native Trixie loader and a
temporary library search path, without starting the SWSS daemons. Full-image
search paths, service startup and forwarding remain image-integration checks.

No libFIB dependency is introduced: the earlier SWSS native-closure audit
found no selected source, configured link argument or installed ELF edge to
libFIB. Recheck that evidence when adding an actual FIB API consumer; FRR's
independent libFIB producer and prerequisites remain separate.
