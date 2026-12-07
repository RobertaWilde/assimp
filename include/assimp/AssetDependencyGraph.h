#pragma once
#ifndef AI_ASSET_DEPENDENCY_GRAPH_H_INC
#define AI_ASSET_DEPENDENCY_GRAPH_H_INC

#include <assimp/defs.h>
#include <assimp/IOSystem.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Assimp {

/// <summary>
/// Declares whether a dependency is required for a complete import.
/// </summary>
enum class AssetDependencyRequirement : std::uint8_t {
    Required = 0,
    Optional = 1
};

/// <summary>
/// Loading and planning state of an asset or dependency edge.
/// </summary>
enum class AssetLoadState : std::uint8_t {
    Pending = 0,
    Available = 1,
    Missing = 2,
    Corrupt = 3,
    Degraded = 4,
    Cycle = 5,
    Blocked = 6,
    Ready = 7,
    Loaded = 8,
    LoadFailed = 9,
    Skipped = 10
};

/// <summary>
/// Machine-readable reason for a dependency issue or annotation.
/// </summary>
enum class AssetDependencyIssueKind : std::uint8_t {
    None = 0,
    Missing = 1,
    Corrupt = 2,
    CaseCorrected = 3,
    Cycle = 4,
    Blocked = 5,
    ImportFailed = 6
};

/// <summary>
/// Severity of the impact caused by a dependency problem.
/// </summary>
enum class AssetImpactLevel : std::uint8_t {
    None = 0,
    OptionalDegradation = 1,
    RequiredFailure = 2,
    Cycle = 3
};

/// <summary>
/// Broad role of a graph node. Import runners only call Assimp for importable nodes.
/// </summary>
enum class AssetNodeKind : std::uint8_t {
    Generic = 0,
    Asset = 1,
    Model = 2,
    Material = 3,
    Texture = 4,
    Data = 5,
    Directory = 6,
    Unknown = 7
};

/// <summary>
/// Result of a caller-supplied content validation probe.
/// </summary>
struct AssetDependencyValidation {
    bool valid = true;
    std::string error;
};

/// <summary>
/// Validates an existing dependency after path resolution.
/// The validator may open the supplied file through the active IOSystem.
/// </summary>
using AssetDependencyValidator =
    std::function<AssetDependencyValidation(const struct AssetDependencyNode &node, IOSystem &io)>;

/// <summary>
/// Lists immediate directory entries when the active IOSystem does not expose enumeration.
/// </summary>
using AssetDirectoryLister = std::function<std::vector<std::string>(const std::string &directory)>;

/// <summary>
/// A vertex in the asset dependency graph.
/// </summary>
struct AssetDependencyNode {
    std::size_t index = 0;
    std::string id;
    std::string path;
    std::string resolvedPath;
    std::string displayName;
    AssetNodeKind kind = AssetNodeKind::Asset;
    bool importable = false;

    AssetLoadState state = AssetLoadState::Pending;
    AssetDependencyIssueKind issue = AssetDependencyIssueKind::None;
    AssetImpactLevel impact = AssetImpactLevel::None;
    std::string message;
    bool caseCorrected = false;

    std::vector<std::size_t> outgoingEdges;
    std::vector<std::size_t> incomingEdges;
    std::vector<std::size_t> impactingEdgeIndices;
};

/// <summary>
/// A directed asset-to-dependency relationship. The source depends on the target.
/// </summary>
struct AssetDependencyEdge {
    std::size_t index = 0;
    std::size_t source = 0;
    std::size_t target = 0;
    std::string reference;
    std::string resolvedPath;
    AssetDependencyRequirement requirement = AssetDependencyRequirement::Required;

    AssetLoadState state = AssetLoadState::Pending;
    AssetDependencyIssueKind issue = AssetDependencyIssueKind::None;
    AssetImpactLevel impact = AssetImpactLevel::None;
    std::string message;
    bool caseCorrected = false;
};

/// <summary>
/// One recorded dependency problem or informational path correction.
/// </summary>
struct AssetDependencyIssueRecord {
    std::size_t edgeIndex = static_cast<std::size_t>(-1);
    std::size_t sourceNode = static_cast<std::size_t>(-1);
    std::size_t targetNode = static_cast<std::size_t>(-1);
    std::string sourceId;
    std::string dependencyPath;
    AssetDependencyRequirement requirement = AssetDependencyRequirement::Required;
    AssetLoadState state = AssetLoadState::Pending;
    AssetDependencyIssueKind issue = AssetDependencyIssueKind::None;
    AssetImpactLevel impact = AssetImpactLevel::None;
    std::string message;
    bool caseCorrected = false;
};

/// <summary>
/// Impact scope annotation attached to one affected asset node.
/// </summary>
struct AssetImpactAnnotation {
    std::size_t nodeIndex = 0;
    std::string nodeId;
    AssetImpactLevel level = AssetImpactLevel::None;
    std::vector<std::size_t> edgeIndices;
    std::vector<std::size_t> blockingNodeIndices;
};

/// <summary>
/// Immutable-ish result of pre-import dependency resolution and impact analysis.
/// </summary>
struct AssetDependencyReport {
    std::size_t nodeCount = 0;
    std::size_t edgeCount = 0;
    std::size_t requiredEdgeCount = 0;
    std::size_t optionalEdgeCount = 0;
    std::size_t availableNodeCount = 0;
    std::size_t missingNodeCount = 0;
    std::size_t corruptNodeCount = 0;
    std::size_t degradedEdgeCount = 0;
    std::size_t cycleEdgeCount = 0;
    std::size_t cycleNodeCount = 0;
    std::size_t blockedNodeCount = 0;
    std::size_t degradedNodeCount = 0;
    bool resolved = false;
    bool hasBlockingFailures = false;
    std::chrono::nanoseconds resolutionTime{0};

    std::vector<AssetDependencyIssueRecord> issues;
    std::vector<AssetImpactAnnotation> impacts;
    std::vector<std::size_t> loadOrder;
    std::vector<std::size_t> cyclicNodeIndices;

    bool HasIssues() const {
        return !issues.empty();
    }

    bool HasBlockingFailures() const {
        return hasBlockingFailures;
    }
};

/// <summary>
/// Controls pre-import path probing, case compatibility, validation, and cycle policy.
/// </summary>
struct AssetDependencyResolveOptions {
    std::string baseDirectory;
    bool useCaseInsensitivePathFallback = true;
    bool probeOpenability = true;
    AssetDependencyValidator validator;
    AssetDirectoryLister listDirectory;

    /// <summary>Report cycles and emit a deterministic break order, or treat required cycles as blocking.</summary>
    bool blockRequiredCycles = false;
};

/// <summary>
/// Explicit asset-dependency graph with pre-import resolution, partial-failure planning,
/// cycle detection, and transitive impact annotation.
/// </summary>
class ASSIMP_API AssetDependencyGraph {
public:
    AssetDependencyGraph() = default;
    AssetDependencyGraph(const AssetDependencyGraph &) = default;
    AssetDependencyGraph &operator=(const AssetDependencyGraph &) = default;
    ~AssetDependencyGraph() = default;

    /// <summary>Adds a fully described node and returns its stable index.</summary>
    std::size_t AddNode(AssetDependencyNode node);

    /// <summary>Adds an asset node. Model/asset nodes are importable by default.</summary>
    std::size_t AddAsset(std::string id, std::string path,
        AssetNodeKind kind = AssetNodeKind::Asset, bool importable = true);

    /// <summary>Adds a dependency edge and creates its target node when no target id is supplied.</summary>
    std::size_t AddDependency(std::size_t source, const std::string &reference,
        AssetDependencyRequirement requirement = AssetDependencyRequirement::Required,
        const std::string &targetId = std::string(),
        AssetNodeKind targetKind = AssetNodeKind::Unknown);

    /// <summary>Adds a directed edge between two existing nodes.</summary>
    std::size_t AddEdge(std::size_t source, std::size_t target,
        AssetDependencyRequirement requirement = AssetDependencyRequirement::Required,
        const std::string &reference = std::string());

    const std::vector<AssetDependencyNode> &Nodes() const {
        return m_nodes;
    }

    std::vector<AssetDependencyNode> &Nodes() {
        return m_nodes;
    }

    const std::vector<AssetDependencyEdge> &Edges() const {
        return m_edges;
    }

    const AssetDependencyReport &Report() const {
        return m_report;
    }

    std::size_t FindNode(const std::string &id) const;
    std::size_t FindNodeByPath(const std::string &path) const;

    /// <summary>Resolves all paths and computes states, cycles, partial-success labels, impact, and order.</summary>
    const AssetDependencyReport &Resolve(IOSystem &io,
        const AssetDependencyResolveOptions &options = AssetDependencyResolveOptions());

    /// <summary>Returns the transitive reverse closure: all assets that directly or indirectly depend on nodeIndex.</summary>
    std::vector<std::size_t> GetAffectedDependents(std::size_t nodeIndex) const;

    /// <summary>Returns the transitive forward closure: all dependencies reachable from nodeIndex.</summary>
    std::vector<std::size_t> GetDependencyClosure(std::size_t nodeIndex) const;

    /// <summary>True when the node can be handed to Assimp after preflight.</summary>
    bool IsReadyForImport(std::size_t nodeIndex) const;

    /// <summary>Updates a node state after an actual import attempt.</summary>
    void MarkNodeLoadState(std::size_t nodeIndex, AssetLoadState state,
        AssetDependencyIssueKind issue, const std::string &message);

    /// <summary>Converts a requirement enum to a stable lowercase string.</summary>
    static const char *RequirementToString(AssetDependencyRequirement requirement);

    /// <summary>Converts a load state enum to a stable lowercase string.</summary>
    static const char *LoadStateToString(AssetLoadState state);

    /// <summary>Converts an issue kind to a stable lowercase string.</summary>
    static const char *IssueToString(AssetDependencyIssueKind issue);

private:
    std::vector<AssetDependencyNode> m_nodes;
    std::vector<AssetDependencyEdge> m_edges;
    std::unordered_map<std::string, std::size_t> m_nodeIds;
    AssetDependencyReport m_report;
};

} // namespace Assimp

#endif // AI_ASSET_DEPENDENCY_GRAPH_H_INC
