# Verified Incremental Resource Updates

`IncrementalUpdate` builds and applies content-addressed resource patches for a
complete asset tree (models, materials, textures, animation data and metadata).
It is intended for the failure mode where a path-based delta misses a renamed,
moved or partially replaced resource, leaving the installed game with missing
files and forcing a full reinstall.

The public API is in `include/assimp/IncrementalUpdate.h`; the implementation is
in `code/Common/IncrementalUpdate.cpp`.

## Update Model

A patch is built from two complete directories:

- `baseDirectory`: the exact version currently installed on the device;
- `targetDirectory`: the complete new version, identical to a full package.

The patch embeds the complete target manifest (`path`, `size`, SHA-256) plus the
base manifest hash. It stores only new literals and changed blocks; unchanged
files become zero-payload copy operations. The applier constructs a separate
target tree and never writes into the base tree.

```cpp
Assimp::IncrementalPatchBuildOptions buildOptions;
buildOptions.blockSize = 64u * 1024u;
buildOptions.packageBudgetRatio = 0.30;
buildOptions.enforceBudget = true;

Assimp::IncrementalPatchBuildReport buildReport;
if (!Assimp::IncrementalUpdate::BuildPatch(
            "/build/content/v41",
            "/build/content/v42",
            "/build/content/v41-to-v42.aipk",
            buildOptions,
            buildReport)) {
    // report.error explains whether the hard limit or accepted budget failed
}

Assimp::IncrementalPatchApplyOptions applyOptions;
applyOptions.stateDirectory = "/game/update-state";
applyOptions.verifyBaseManifest = true;
applyOptions.verifyTargetAfterApply = true;

Assimp::IncrementalPatchApplyReport applyReport;
if (!Assimp::IncrementalUpdate::ApplyPatch(
            "/game/downloads/v41-to-v42.aipk",
            "/game/content/v41",
            "/game/content/v42.staging",
            applyOptions,
            applyReport)) {
    // The base tree is untouched. Calling ApplyPatch again resumes.
}
```

`VerifyTargetDirectory` performs a full SHA-256 verification of an installed
target tree against the manifest embedded in the patch.

## Requirements Mapping

### Complete resources, identical to a full package

- The patch contains every target path, not only changed paths.
- Deleted resources are recorded explicitly; applying to a dedicated existing
  directory prunes files that are absent from the target manifest.
- Every copy, literal, delta and hard link is checked against the target
  SHA-256 before it becomes visible under its final path.
- The final gate checks the exact path set and sizes, so missing and unexpected
  files both fail the update.
- `VerifyTargetDirectory` re-hashes the complete target tree and reports
  missing, unexpected, size-mismatched and hash-mismatched resources.

Tests cover renames, additions, deletions, changed files, stale-file pruning,
wrong base versions and byte-for-byte equality with the full package.

### Package size stays inside the budget

The builder uses four levels of reuse:

1. unchanged path and content: zero-payload copy;
2. identical content at another path (rename/move): zero-payload copy;
3. changed file with matching blocks: base-block references plus literal blocks;
4. otherwise: one literal file.

For a new path with no exact match, the builder estimates deltas against up to
eight same-size base resources and chooses the smallest literal payload. This
is what prevents a renamed texture from being shipped as a full new texture.

`packageBudgetBytes` sets an absolute budget and `packageBudgetRatio` sets a
budget relative to the full package. Both are clamped by hard limits. With
`enforceBudget = true`, a build that misses the budget removes its partial output
and fails instead of publishing an oversized package.

### Update time stays within 1.30x of the full-install baseline

- Unchanged files are hard-linked when the filesystem supports it, with a copy
  fallback.
- A resource is hashed once: while it is written, or through the verified base
  manifest for a hard link. The final structural gate does not re-read every
  file.
- Journal records are buffered and only flushed at checkpoints, interruption
  and completion.
- Staging and verification happen outside the base tree.

The standalone `incremental_update_bench` gate models a full-package baseline
that verifies the source package, installs every file and verifies the target.
The patch path verifies its base, applies the patch and verifies the target.
The gate exits non-zero above `1.30x`.

### Resume after interruption

The journal lives outside the base and target trees (by default
`targetDirectory + ".aipk-state"`). Each operation is content-verified on
resume; a journal record is an accelerator, not a substitute for file integrity.
Completed files are skipped, missing or corrupt files are rebuilt, and partial
`.aipk-part-*` files are pruned before the next attempt.

`interruptAfterCompletedOperations` and `interruptAfterPayloadBytes` provide
deterministic interruption points for tests. The base tree is never modified by
an interrupted or failed apply.

### Ten thousand devices with no failures

`incremental_update_bench` creates an independent base, target, patch and state
directory for each device, applies the same patch, verifies the target manifest
and counts failures. It stops with a non-zero exit code on the first failed
device or any verification mismatch.

## Package Integrity

The patch is a bounded binary container with:

- a magic value and format version;
- the full-package byte count;
- the base and target manifest SHA-256 values;
- the complete target manifest;
- copy, delta, add and remove operations;
- literal payload bytes;
- a SHA-256 over the complete body, stored as a footer.

Before any target file is materialized, the parser validates the checksum,
counts, path lengths, operation coverage, segment bounds, segment totals and
base-version hash. The applier also rejects base/target overlap and state
directories inside either content tree.

## Resource Bounds

- resources, file bytes, package bytes and path bytes are clamped to hard
  ceilings;
- only regular files are considered resources;
- symlinks in a target staging tree are removed during pruning;
- absolute paths, drive-qualified paths, empty components and `..` traversal
  are rejected;
- one applier should own a target/state pair at a time; different devices can
  apply concurrently.

## Verification

```bash
cmake -G Ninja -DASSIMP_BUILD_TESTS=ON -DASSIMP_WARNINGS_AS_ERRORS=ON \
  -DASSIMP_BUILD_ASSIMP_TOOLS=OFF -DASSIMP_BUILD_SAMPLES=OFF \
  -DBUILD_SHARED_LIBS=ON -S . -B build
cmake --build build --target unit incremental_update_bench --parallel 16

LD_LIBRARY_PATH=$PWD/build/bin ./build/bin/unit \
  --gtest_filter='utIncrementalUpdate.*'

LD_LIBRARY_PATH=$PWD/build/bin ./build/bin/incremental_update_bench \
  --devices 10000 --timing-devices 500 --files 16 --file-size 8192 \
  --changed-files 2 --budget-ratio 0.30
```

Recorded results on the validation host:

- full package: `139264` bytes;
- patch: `20304` bytes (`14.6%`), accepted budget `41779` bytes (`30%`);
- baseline average: `3.386 ms`; patch average: `2.566 ms`; ratio `0.758`;
- devices: `10000`; device failures: `0`; gate: `PASS`;
- full unit suite: `769` tests passed;
- targeted ASan/UBSan run: `10/10` tests passed with no sanitizer report.

Timing varies with host load; rerun the gate on the target machine rather than
treating one sample as a hardware-independent guarantee.
