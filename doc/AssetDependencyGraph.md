# Asset Dependency Graph and Partial Import

Assimp's dependency graph API performs a pre-import pass over an explicit asset/dependency graph. It records the
requiredness of every relationship, resolves paths through the active `IOSystem`, detects cycles, propagates failure
and degradation through the reverse dependency closure, and produces a deterministic dependency-first order.

The graph is format-independent. Format importers, package manifests, build tools, or application code can populate
the graph with references such as `obj -> mtl -> texture`, `gltf -> buffer/image`, or `scene -> external data`.

## Core model

- `AssetDependencyNode` is an asset or dependency file.
- `AssetDependencyEdge` is a directed `source -> target` relationship.
- `AssetDependencyRequirement::Required` means the source cannot be considered complete without the target.
- `AssetDependencyRequirement::Optional` means a missing or invalid target can be downgraded.
- `AssetLoadState` records `Pending`, `Available`, `Missing`, `Corrupt`, `Degraded`, `Cycle`, `Blocked`, `Ready`,
  `Loaded`, `LoadFailed`, or `Skipped`.
- `AssetDependencyReport` contains issue records, impact annotations, counts, cycle nodes, and load order.

`AssetDependencyGraph::Resolve()` must be called before `AssetDependencyImportRunner::Run()`.

## Example

```cpp
#include <assimp/AssetDependencyGraph.h>
#include <assimp/AssetDependencyImportRunner.h>
#include <assimp/DefaultIOSystem.h>
#include <assimp/Importer.hpp>

using namespace Assimp;

AssetDependencyGraph graph;

const std::size_t model = graph.AddAsset(
    "hero", "/assets/hero/hero.obj", AssetNodeKind::Model, true);

const std::size_t materialEdge = graph.AddDependency(
    model, "hero.mtl", AssetDependencyRequirement::Required);
const std::size_t material = graph.Edges()[materialEdge].target;

graph.AddDependency(material, "textures/hero_diffuse.png",
    AssetDependencyRequirement::Optional, "hero-diffuse", AssetNodeKind::Texture);

AssetDependencyResolveOptions options;
options.probeOpenability = true;
// Optional content validation can reject truncated or wrong-format files:
options.validator = [](const AssetDependencyNode& node, IOSystem& io) {
    if (node.kind != AssetNodeKind::Texture) {
        return AssetDependencyValidation{};
    }
    IOStream* stream = io.Open(node.resolvedPath.c_str(), "rb");
    if (stream == nullptr) {
        return AssetDependencyValidation{false, "cannot open texture"};
    }
    char magic[4] = {};
    const size_t read = stream->Read(magic, 1, sizeof(magic));
    io.Close(stream);
    if (read != sizeof(magic)) {
        return AssetDependencyValidation{false, "truncated texture"};
    }
    return AssetDependencyValidation{};
};

DefaultIOSystem io;
const AssetDependencyReport& report = graph.Resolve(io, options);

for (const AssetDependencyIssueRecord& issue : report.issues) {
    // Missing required dependencies, corrupt optional files, case corrections, and cycles.
    (void)issue.message;
}

Importer importer;
AssetDependencyImportRunner runner(importer);
AssetImportRunResult result = runner.Run(graph);

if (result.partialSuccess) {
    // Successful scenes are owned by result.outcomes[i].scene.
}
```

## Semantics

- A missing required dependency marks its direct source `Blocked`; blockage propagates backwards through required edges.
- A missing or corrupt optional dependency marks the affected asset `Degraded`; the runner still imports it when
  `AssetImportRunOptions::importDegraded` is enabled.
- Cycles are found with strongly connected components. By default they are reported and included in a deterministic
  break order. Set `blockRequiredCycles` to block cyclic required components instead.
- Path separators and lexical `.`/`..` segments are normalized. When an exact path does not exist, the resolver can
  match path components case-insensitively using directory entries or a supplied `AssetDirectoryLister`.
- `GetAffectedDependents(node)` returns the transitive reverse closure for impact-scope queries.

## Performance

Graph analysis is linear in the number of nodes and edges: cycle detection, propagation, impact annotation, and order
construction all use adjacency lists and visited marks. Path probes are cached by normalized path; directory listings
are cached per directory. The unit test
`utAssetDependencyGraph.ResolvesTenThousandAssetsWithin300Milliseconds` builds 10,000 assets and 9,999 dependencies
and enforces a 300 ms resolution budget.
