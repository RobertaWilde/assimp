/*
 * Geometry and collision consistency plus resumable batch import for assets
 * exported by an editor and consumed by a runtime.
 */
#pragma once
#ifndef AI_GEOMETRY_COLLISION_SYNC_H_INC
#define AI_GEOMETRY_COLLISION_SYNC_H_INC

#include <assimp/scene.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Assimp {

enum class GeometryCollisionRole : std::uint8_t {
    Render,
    CollisionProxy,
    RenderAndCollision
};

enum class GeometryMismatchKind : std::uint8_t {
    None,
    InvalidScene,
    MissingMeshInstance,
    ExtraMeshInstance,
    VertexCount,
    TriangleCount,
    Topology,
    Coordinate,
    Bounds,
    CollisionSet
};

enum class AssetImportState : std::uint8_t {
    Pending,
    Running,
    Succeeded,
    Failed
};

enum class AssetBatchStatus : std::uint8_t {
    Completed,
    Canceled,
    HasFailures
};

/// <summary>Options controlling canonical extraction and comparison.</summary>
struct GeometryCollisionOptions {
    /// <summary>Absolute coordinate tolerance in model units.</summary>
    double coordinateTolerance = 1e-5;

    /// <summary>Relative tolerance multiplied by the larger coordinate magnitude.</summary>
    double relativeTolerance = 1e-6;

    /// <summary>Bake each node's world transform into its mesh vertices.</summary>
    bool bakeNodeTransforms = true;

    /// <summary>Fan-triangulate polygons while building canonical triangles.</summary>
    bool triangulatePolygons = true;

    /// <summary>Use render geometry as the collision proxy when no named collision mesh exists.</summary>
    bool useRenderMeshesAsCollision = true;

    /// <summary>
    /// Lower-case name substrings identifying explicit collision proxies.
    /// Empty selects the built-in editor/engine naming conventions.
    /// </summary>
    std::vector<std::string> collisionNameTokens;

    std::size_t maxMeshInstances = 1'000'000;
    std::uint64_t maxVerticesPerInstance = 100'000'000;
    std::uint64_t maxTrianglesPerInstance = 100'000'000;
};

/// <summary>Compact aggregate measurements for one canonical scene.</summary>
struct GeometryCollisionMetrics {
    bool valid = false;
    std::string error;
    std::size_t meshInstances = 0;
    std::size_t collisionInstances = 0;
    std::uint64_t vertexCount = 0;
    std::uint64_t triangleCount = 0;
    std::uint64_t collisionTriangleCount = 0;
    std::uint64_t geometryHash = 0;
    std::uint64_t collisionHash = 0;
    aiVector3D boundsMin;
    aiVector3D boundsMax;
    bool boundsValid = false;
};

struct CanonicalTriangle {
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    std::uint32_t c = 0;
};

/// <summary>One transformed node/mesh instance in canonical order.</summary>
struct CanonicalMeshRecord {
    std::string stableId;
    std::string nodePath;
    std::string meshName;
    GeometryCollisionRole role = GeometryCollisionRole::Render;
    bool isCollision = false;
    std::size_t sourceMeshIndex = 0;
    aiAABB bounds;
    std::vector<aiVector3D> vertices;
    std::vector<CanonicalTriangle> triangles;
    std::uint64_t geometryHash = 0;
    std::uint64_t topologyHash = 0;
    std::uint64_t shapeHash = 0;
};

/// <summary>Deterministic geometry and collision representation of an aiScene.</summary>
struct CanonicalGeometrySnapshot : GeometryCollisionMetrics {
    std::vector<CanonicalMeshRecord> meshes;
};

/// <summary>One localized geometry or collision difference.</summary>
struct GeometryCollisionDifference {
    GeometryMismatchKind kind = GeometryMismatchKind::None;
    std::string stableId;
    std::string message;
    double expected = 0.0;
    double actual = 0.0;
    double tolerance = 0.0;
    bool collisionChannel = false;
};

/// <summary>Result of comparing an editor-side and runtime-side canonical scene.</summary>
struct GeometryCollisionReport {
    bool geometryConsistent = false;
    bool collisionConsistent = false;
    bool consistent = false;
    double maxAbsoluteCoordinateError = 0.0;
    double maxRelativeCoordinateError = 0.0;
    GeometryCollisionMetrics editor;
    GeometryCollisionMetrics runtime;
    std::vector<GeometryCollisionDifference> differences;
};

/// <summary>
/// Builds deterministic geometry/collision fingerprints and compares editor and
/// runtime assets without relying on editor-only scene state.
/// </summary>
class ASSIMP_API GeometryCollisionSync {
public:
    static CanonicalGeometrySnapshot BuildSnapshot(
            const aiScene *scene,
            const GeometryCollisionOptions &options = GeometryCollisionOptions());

    static GeometryCollisionReport Compare(
            const aiScene *editorScene,
            const aiScene *runtimeScene,
            const GeometryCollisionOptions &options = GeometryCollisionOptions());

    static GeometryCollisionReport CompareFiles(
            const std::string &editorPath,
            const std::string &runtimePath,
            unsigned int postProcessFlags = 0,
            const GeometryCollisionOptions &options = GeometryCollisionOptions());

    static GeometryCollisionReport VerifyExportRoundTrip(
            const aiScene *editorScene,
            const std::string &exportedPath,
            const std::string &formatId,
            unsigned int runtimePostProcessFlags = 0,
            const GeometryCollisionOptions &options = GeometryCollisionOptions());

    static bool IsCollisionName(
            const std::string &name,
            const GeometryCollisionOptions &options = GeometryCollisionOptions());

    static std::string FormatHash(std::uint64_t hash);
    static const char *MismatchKindName(GeometryMismatchKind kind);
};

/// <summary>Durable state record for one asset in a resumable batch.</summary>
struct ImportCheckpointRecord {
    std::uint64_t sequence = 0;
    std::string assetId;
    std::string path;
    AssetImportState state = AssetImportState::Pending;
    int attempts = 0;
    std::uint64_t geometryHash = 0;
    std::uint64_t collisionHash = 0;
    std::uint64_t vertexCount = 0;
    std::uint64_t triangleCount = 0;
    std::uint64_t timestampNs = 0;
    std::string error;
};

/// <summary>Append-only JSON-line-like checkpoint journal with process-local locking.</summary>
class ASSIMP_API ImportCheckpointStore {
public:
    explicit ImportCheckpointStore(std::string checkpointDirectory);
    ~ImportCheckpointStore();

    ImportCheckpointStore(const ImportCheckpointStore &) = delete;
    ImportCheckpointStore &operator=(const ImportCheckpointStore &) = delete;

    bool IsOpen() const;
    std::string JournalPath() const;
    std::vector<ImportCheckpointRecord> LoadRecords() const;
    void Append(const ImportCheckpointRecord &record);

    /// <summary>Marks stale Running records from an interrupted process as Pending.</summary>
    std::vector<std::string> RecoverInterrupted();

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

/// <summary>One asset request for the resumable coordinator.</summary>
struct AssetImportRequest {
    /// <summary>Stable checkpoint key. Empty uses path.</summary>
    std::string assetId;
    std::string path;
    unsigned int postProcessFlags = 0;
    GeometryCollisionOptions geometryOptions;
};

/// <summary>Per-asset outcome. The scene is owned only when retainScenes is enabled.</summary>
struct AssetImportOutcome {
    std::string assetId;
    std::string path;
    AssetImportState state = AssetImportState::Pending;
    bool recovered = false;
    bool skippedSucceeded = false;
    int attempts = 0;
    std::uint64_t elapsedNanoseconds = 0;
    std::string error;
    GeometryCollisionMetrics metrics;
    std::unique_ptr<aiScene> scene;

    bool Succeeded() const {
        return state == AssetImportState::Succeeded;
    }
};

/// <summary>Options for a concurrent, checkpointed asset batch.</summary>
struct AssetBatchOptions {
    std::string checkpointDirectory = "assimp_import_checkpoint";

    /// <summary>Zero selects the hardware concurrency count.</summary>
    unsigned int workerThreads = 0;
    bool resumeSucceeded = true;
    bool retainScenes = false;
    std::function<void(const AssetImportOutcome &)> onOutcome;
};

/// <summary>Aggregate batch result. Outcomes retain request order.</summary>
struct AssetBatchReport {
    AssetBatchStatus status = AssetBatchStatus::Completed;
    std::string error;
    std::size_t requested = 0;
    std::size_t succeeded = 0;
    std::size_t failed = 0;
    std::size_t pending = 0;
    std::size_t recovered = 0;
    std::size_t skippedSucceeded = 0;
    std::uint64_t elapsedNanoseconds = 0;
    std::vector<AssetImportOutcome> outcomes;
};

/// <summary>
/// Runs asset imports with a fresh Importer per asset, bounded worker pool,
/// durable checkpoint transitions and deterministic geometry/collision metrics.
/// </summary>
class ASSIMP_API ResumableAssetImportCoordinator {
public:
    explicit ResumableAssetImportCoordinator(AssetBatchOptions options = AssetBatchOptions());
    ~ResumableAssetImportCoordinator();

    ResumableAssetImportCoordinator(const ResumableAssetImportCoordinator &) = delete;
    ResumableAssetImportCoordinator &operator=(const ResumableAssetImportCoordinator &) = delete;

    AssetBatchReport Run(const std::vector<AssetImportRequest> &requests);
    AssetImportOutcome ImportOne(const AssetImportRequest &request) const;
    std::vector<ImportCheckpointRecord> CheckpointRecords() const;
    std::vector<std::string> RecoverInterrupted();

    void Cancel();
    bool IsCanceled() const;
    const AssetBatchOptions &GetOptions() const;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace Assimp

#endif // AI_GEOMETRY_COLLISION_SYNC_H_INC
