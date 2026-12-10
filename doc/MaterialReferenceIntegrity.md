# Material Reference Integrity

External assets frequently ship materials whose texture files were never
delivered. The import itself succeeds, but the missing texture leaves the
material with no usable map and the model renders black. Artists then tend to
blame the export tool. The `MaterialReferenceIntegrity` component turns this
silent failure into an exact, bounded diagnostic at import time.

The component lives in `include/assimp/MaterialReferenceIntegrity.h` (public
API) and `code/Material/MaterialReferenceIntegrity.cpp` (implementation). It is
invoked automatically by `Assimp::Importer::ReadFile` /
`ReadFileFromMemory` after scene preprocessing, unless the
`AI_CONFIG_IMPORT_MATERIAL_REFERENCE_CHECK` property is set to `0`. Findings
are written through the active logger and the full report is available from
`Assimp::Importer::GetMaterialReferenceReport()`.

## What it checks

Every `$tex.file` material property is collected once and classified:

| Input class | Kind | Location reported |
| --- | --- | --- |
| Complete reference | no finding | material index/name, texture semantic, slot, raw and resolved path |
| Missing texture | `MissingTexture` | external path probed through `IOSystem`, or `*N` embedded index against `aiScene::mTextures` |
| Cyclic reference | `CyclicReference` | cycle chain (`A -> B -> C -> A`) plus every cycle node location |
| Duplicate reference | `DuplicateReference` | first declaration plus all peer sites; spellings that normalize to the same key (`./a.png`, `a/./b/../a.png`) are grouped |

The same bounded engine validates a generic `MaterialReferenceGraphInput` for
reference chains and alias indirection that are not expressible as
`aiMaterial` properties. It additionally reports `EmptyReference`,
`MalformedReference`, `ChainTooLong`, `IndexCapacityExceeded`,
`ReportCapacityExceeded`, `CorruptedAsset` and `MissingReferenceTarget`.

## Usage

Through the import pipeline (recommended):

```cpp
Assimp::Importer importer;
const aiScene *scene = importer.ReadFile("model.obj", 0);
if (scene != nullptr) {
    const Assimp::MaterialReferenceReport *report =
            importer.GetMaterialReferenceReport();
    if (report != nullptr) {
        for (const auto &issue : report->issues) {
            // The importer already logged each issue at its severity.
            std::printf("[%s] %s\n",
                    Assimp::MaterialReferenceIssueKindToString(issue.kind),
                    issue.message.c_str());
        }
    }
}
```

Directly against a scene, with an injected existence probe (tests and custom
IO):

```cpp
Assimp::MaterialReferenceOptions options;
options.baseDirectory = "/path/to/asset";
Assimp::MaterialReferenceReport report =
        Assimp::ValidateMaterialReferences(scene, options, &myProbe);

Assimp::MaterialReferenceGraphInput graph;
graph.nodes.push_back(Assimp::MaterialReferenceNodeInput{...});
Assimp::MaterialReferenceReport chainReport =
        Assimp::ValidateMaterialReferenceGraph(graph);
```

`MaterialReferenceExistenceProbe` is the only collaborator. The importer adapts
`Assimp::IOSystem` to it; callers can supply an in-memory probe.

## Safety and resource bounds

- All traversal is iterative. Reference chains are walked with an explicit
  depth cap (`maxChainDepth`, default 256, hard ceiling 4096); a chain past the
  cap produces `ChainTooLong` and stops.
- The reference index is a fixed-capacity open-addressing table sized from
  `maxIndexEntries` (default 65536, hard ceiling 1 000 000). When the cap is
  reached the run sets `report.indexCapped`, emits one
  `IndexCapacityExceeded` finding and keeps exact counters; no unbounded index
  growth is possible.
- Reference strings are bounded by `maxPathBytes` (default 4096, hard ceiling
  65536). `aiString` values are copied with a bounded `strnlen` over the inline
  `AI_MAXLEN` buffer and string material properties are decoded with length
  validation before any byte is read.
- The detailed issue vector is capped by `maxIssues` (default 10000); the
  `ReportCapacityExceeded` marker and the exact counters stay observable.
- Null scenes/materials/properties/texture arrays, inconsistent counts and
  undecodable property data produce `CorruptedAsset`/`MalformedReference`
  findings instead of dereferencing invalid pointers. The import hook catches
  every exception, so a diagnostic failure can never turn a successful import
  into a failure.
- The entry points touch no mutable global state. They are safe to call
  concurrently from multiple threads on distinct scenes or on the same const
  scene; the built-in `IOSystem` probe is stateless and the logger is mutex
  protected. Each thread uses its own `Assimp::Importer`, as required by the
  library.

## Performance

The scan is a single linear pass with expected O(n) indexing; path
normalization has a one-allocation fast path for ordinary relative references.
The standalone gate `material_reference_integrity_bench` builds a realistic
OBJ+MTL asset (thousands of materials/texture references plus a large mesh) and
compares `Importer::ReadFile` with the check disabled versus enabled using
total time over alternating runs. It exits non-zero when the enabled/disabled
ratio exceeds 1.10. On the reference machine (GCC 15, Ninja, Release) the
measured ratio was about 1.04-1.08 across repeated runs.

## Verification

- Unit tests: `test/unit/utMaterialReferenceIntegrity.cpp` contains 24 cases
  covering the four input classes, forged paths and traversal payloads, embedded
  references, cycles (including a 500-node cycle and self loops), long chains
  and the depth cap, the index entry cap (200k declarations against a 4096 entry
  cap), the issue cap, corrupted/null structures and inflated `aiString`
  lengths, plus concurrent validation of one shared const scene and concurrent
  imports with independent `Importer` instances.
- Full suite: with the prescribed configuration
  (`cmake -G Ninja -DASSIMP_BUILD_TESTS=ON -DASSIMP_WARNINGS_AS_ERRORS=ON -S . -B build`),
  `./build/bin/unit` reports `783 tests from 125 test suites ... [PASSED] 783`;
  the new hook runs on every import exercised by the existing suite as well.
- Overhead gate: `cmake --build build --target material_reference_integrity_bench &&
  ./build/bin/material_reference_integrity_bench`. The gate prints
  `BENCH_PASS: material reference integrity stays within 1.10x of the import path`
  with a measured total-time ratio of 1.037, 1.044 and 1.077 on repeated
  Release runs (and 1.022 in the default unoptimized build on the heavy
  geometry workload). The micro section reports the component scan against a
  minimal naive scanner for reference only.
- Memory/UB: the 24 cases pass under `-fsanitize=address,undefined` with no
  AddressSanitizer or UBSan report.
- Thread safety: the two concurrency cases pass under
  `-fsanitize=thread` with no data-race report. The run also exposed a
  pre-existing race in `DefaultLogger::WriteToStreams` on the repeat-deduplication
  state when many threads imported concurrently under the snapshot's default
  `ASSIMP_BUILD_SINGLETHREADED` configuration (the guarded file-scope mutex is
  compiled out there); `WriteToStreams` now serializes on a function-local
  mutex that exists in every build configuration, which makes the concurrent
  import path race-free as well.
