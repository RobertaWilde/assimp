#pragma once
#ifndef AI_ASSET_DEPENDENCY_IMPORT_RUNNER_H_INC
#define AI_ASSET_DEPENDENCY_IMPORT_RUNNER_H_INC

#include <assimp/AssetDependencyGraph.h>
#include <assimp/scene.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace Assimp {

class Importer;

/// <summary>
/// Result of attempting to import one graph node. Successful scenes are orphaned from Importer
/// and owned by this outcome.
/// </summary>
struct AssetImportOutcome {
    std::size_t nodeIndex = static_cast<std::size_t>(-1);
    std::string id;
    std::string path;
    bool attempted = false;
    bool succeeded = false;
    bool degraded = false;
    bool cyclic = false;
    AssetLoadState plannedState = AssetLoadState::Pending;
    AssetLoadState finalState = AssetLoadState::Pending;
    AssetDependencyIssueKind issue = AssetDependencyIssueKind::None;
    std::string error;
    std::unique_ptr<aiScene> scene;
};

/// <summary>
/// Options for dependency-aware batch import.
/// </summary>
struct AssetImportRunOptions {
    /// <summary>When empty, every graph node marked importable or modeled as Model/Asset is selected.</summary>
    std::vector<std::size_t> rootNodeIndices;

    unsigned int postProcessFlags = 0;
    bool importDegraded = true;
    bool importCyclic = true;
    bool stopOnFirstFailure = false;
};

/// <summary>
/// Aggregated batch result. Failures and skips are recorded per asset instead of aborting the batch.
/// </summary>
struct AssetImportRunResult {
    std::size_t requested = 0;
    std::size_t attempted = 0;
    std::size_t succeeded = 0;
    std::size_t failed = 0;
    std::size_t skipped = 0;
    std::size_t degradedSucceeded = 0;
    std::size_t cyclicSucceeded = 0;
    bool partialSuccess = false;
    bool completed = false;
    std::vector<AssetImportOutcome> outcomes;
};

/// <summary>
/// Runs an already resolved dependency graph through an Assimp Importer while preserving partial success.
/// </summary>
class ASSIMP_API AssetDependencyImportRunner {
public:
    explicit AssetDependencyImportRunner(Importer &importer);

    /// <summary>
    /// Imports selected nodes in dependency-first order. The graph must have been resolved first.
    /// </summary>
    AssetImportRunResult Run(AssetDependencyGraph &graph,
        const AssetImportRunOptions &options = AssetImportRunOptions());

private:
    Importer &m_importer;
};

} // namespace Assimp

#endif // AI_ASSET_DEPENDENCY_IMPORT_RUNNER_H_INC
