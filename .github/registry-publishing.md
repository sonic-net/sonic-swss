# Reviewed Bazel registry publication for sonic-swss

After successful upstream `Bazel` push CI on `master`, the publisher proposes a source-commit-pinned candidate in `sonic-net/sonic-bazel-registry`. It never auto-merges. Six-hour reconciliation retries deferred work; manual dispatch defaults to dry-run. Forks and pull requests run only the publisher unit tests, never the publishing job.

Maintainers must make `GH_TOKEN` available as an Actions secret, with permission to push to `mssonicbld/sonic-bazel-registry` and open upstream registry PRs. No new credential is needed for the unprivileged tests.

The adapter retains the reviewed `native` recipe, existing integration tests, and amd64, arm64 validation. It verifies checksums and exact successful upstream CI provenance. It refuses to overwrite a changed bot branch, republish yanked sources, race an open module PR, or select snapshots by SHA ordering. Branch names include source and registry baseline SHAs so a failed PR creation can recover after unrelated registry updates.

Changed module dependencies, patched upstream inputs, overlaid upstream files, runtime attestations, source schema, or architectures require a manual registry recipe update. Legacy fork archive URLs are accepted only from the explicitly configured reviewed repository; new candidates always use the canonical source repository. A source comparison that cannot establish forward ancestry fails closed. Publication does not update downstream dependency pins or buildimage submodule pins.

## Local validation

```bash
python3 -B -m unittest discover -s .github/scripts -p 'registry_test.py'
python3 -B .github/scripts/publish_registry.py \
    --module sonic-swss --repository sonic-net/sonic-swss \
    --fork YOUR_USER/sonic-bazel-registry --dry-run
```

The live dry-run requires authenticated `gh`, downloads source archives, and runs the real registry planner; it does not push or create a registry PR. An existing module PR or an already-published source is a successful skip. The registry PR's builds and external-consumer tests must pass before merge.
