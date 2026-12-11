#include <assimp/GeometryCollisionSync.h>
#include <assimp/postprocess.h>
#include <gtest/gtest.h>
#include <assimp/Importer.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace Assimp;

namespace {

constexpr float kCubeVertices[8][3] = {
    { -1.0f, -1.0f, -1.0f },
    { 1.0f, -1.0f, -1.0f },
    { 1.0f, 1.0f, -1.0f },
    { -1.0f, 1.0f, -1.0f },
    { -1.0f, -1.0f, 1.0f },
    { 1.0f, -1.0f, 1.0f },
    { 1.0f, 1.0f, 1.0f },
    { -1.0f, 1.0f, 1.0f }
};

constexpr unsigned kCubeTriangles[12][3] = {
    { 0, 1, 2 }, { 0, 2, 3 },
    { 4, 6, 5 }, { 4, 7, 6 },
    { 0, 4, 5 }, { 0, 5, 1 },
    { 3, 2, 6 }, { 3, 6, 7 },
    { 0, 3, 7 }, { 0, 7, 4 },
    { 1, 5, 6 }, { 1, 6, 2 }
};

class TempDirectory {
public:
    explicit TempDirectory(const std::string &label) {
        static std::atomic<unsigned> counter{ 0 };
        path = fs::temp_directory_path() /
               ("assimp_ut_gcs_" + label + "_" + std::to_string(counter.fetch_add(1)));
        fs::create_directories(path);
    }

    ~TempDirectory() {
        std::error_code errorCode;
        fs::remove_all(path, errorCode);
    }

    fs::path path;
};

void AddCubeMesh(aiScene *scene, const std::string &name, double scale, std::size_t meshIndex) {
    auto *mesh = new aiMesh();
    mesh->mName = aiString(name);
    mesh->mNumVertices = 8;
    mesh->mVertices = new aiVector3D[8];
    for (unsigned int index = 0; index < 8; ++index) {
        mesh->mVertices[index] = aiVector3D(
                static_cast<ai_real>(kCubeVertices[index][0] * scale),
                static_cast<ai_real>(kCubeVertices[index][1] * scale),
                static_cast<ai_real>(kCubeVertices[index][2] * scale));
    }

    mesh->mNumFaces = 12;
    mesh->mFaces = new aiFace[12];
    for (unsigned int faceIndex = 0; faceIndex < 12; ++faceIndex) {
        mesh->mFaces[faceIndex].mNumIndices = 3;
        mesh->mFaces[faceIndex].mIndices = new unsigned int[3];
        for (unsigned int corner = 0; corner < 3; ++corner) {
            mesh->mFaces[faceIndex].mIndices[corner] = kCubeTriangles[faceIndex][corner];
        }
    }

    scene->mMeshes[meshIndex] = mesh;
}

std::unique_ptr<aiScene> MakeCubeScene(
        double renderScale = 1.0,
        double collisionScale = 1.0,
        bool explicitCollision = true,
        const std::string &renderName = "RenderCube",
        const std::string &collisionName = "CollisionBox") {
    auto scene = std::make_unique<aiScene>();
    scene->mRootNode = new aiNode("Root");
    scene->mRootNode->mTransformation = aiMatrix4x4();

    const unsigned int meshCount = explicitCollision ? 2u : 1u;
    scene->mNumMeshes = meshCount;
    scene->mMeshes = new aiMesh *[meshCount]();
    AddCubeMesh(scene.get(), renderName, renderScale, 0);

    auto *renderNode = new aiNode(renderName + "Node");
    renderNode->mParent = scene->mRootNode;
    renderNode->mNumMeshes = 1;
    renderNode->mMeshes = new unsigned int[1]{ 0 };

    if (explicitCollision) {
        AddCubeMesh(scene.get(), collisionName, collisionScale, 1);
        auto *collisionNode = new aiNode(collisionName + "Node");
        collisionNode->mParent = scene->mRootNode;
        collisionNode->mNumMeshes = 1;
        collisionNode->mMeshes = new unsigned int[1]{ 1 };

        scene->mRootNode->mNumChildren = 2;
        scene->mRootNode->mChildren = new aiNode *[2]{ renderNode, collisionNode };
    } else {
        scene->mRootNode->mNumChildren = 1;
        scene->mRootNode->mChildren = new aiNode *[1]{ renderNode };
    }

    return scene;
}

void WriteCubeObj(const fs::path &path, double offset = 0.0) {
    std::ofstream output(path);
    output << "# generated geometry/collision consistency fixture\n";
    for (const auto &vertex : kCubeVertices) {
        output << "v " << vertex[0] + offset << ' ' << vertex[1] + offset << ' ' << vertex[2] + offset << '\n';
    }
    for (const auto &vertex : kCubeVertices) {
        output << "v " << vertex[0] * 0.5 + offset << ' '
               << vertex[1] * 0.5 + offset << ' '
               << vertex[2] * 0.5 + offset << '\n';
    }

    output << "o RenderCube\n";
    for (const auto &triangle : kCubeTriangles) {
        output << "f " << triangle[0] + 1 << ' ' << triangle[1] + 1 << ' ' << triangle[2] + 1 << '\n';
    }

    output << "o CollisionBox\n";
    for (const auto &triangle : kCubeTriangles) {
        output << "f " << triangle[0] + 9 << ' ' << triangle[1] + 9 << ' ' << triangle[2] + 9 << '\n';
    }
}

std::string FirstFailure(const AssetBatchReport &report) {
    for (const AssetImportOutcome &outcome : report.outcomes) {
        if (!outcome.Succeeded()) {
            return outcome.assetId + ": " + outcome.error;
        }
    }
    return report.error;
}

bool HasDifferenceKind(const GeometryCollisionReport &report, GeometryMismatchKind kind, bool collision = false) {
    for (const GeometryCollisionDifference &difference : report.differences) {
        if (difference.kind == kind && (!collision || difference.collisionChannel)) {
            return true;
        }
    }
    return false;
}

std::string ReportDetails(const GeometryCollisionReport &report) {
    std::string result = "editor meshes=" + std::to_string(report.editor.meshInstances) +
                         " vertices=" + std::to_string(report.editor.vertexCount) +
                         " triangles=" + std::to_string(report.editor.triangleCount) +
                         " collisionTriangles=" + std::to_string(report.editor.collisionTriangleCount) +
                         " hash=" + GeometryCollisionSync::FormatHash(report.editor.geometryHash) +
                         " | runtime meshes=" + std::to_string(report.runtime.meshInstances) +
                         " vertices=" + std::to_string(report.runtime.vertexCount) +
                         " triangles=" + std::to_string(report.runtime.triangleCount) +
                         " collisionTriangles=" + std::to_string(report.runtime.collisionTriangleCount) +
                         " hash=" + GeometryCollisionSync::FormatHash(report.runtime.geometryHash);
    for (const GeometryCollisionDifference &difference : report.differences) {
        result += "\n  - ";
        result += GeometryCollisionSync::MismatchKindName(difference.kind);
        result += " collision=";
        result += difference.collisionChannel ? "1" : "0";
        result += " id=" + difference.stableId;
        result += " expected=" + std::to_string(difference.expected);
        result += " actual=" + std::to_string(difference.actual);
        result += " tol=" + std::to_string(difference.tolerance);
        result += " message=" + difference.message;
    }
    return result;
}

} // namespace

TEST(utGeometryCollisionSync, IdenticalScenesProduceSameCanonicalFingerprint) {
    auto editor = MakeCubeScene();
    auto runtime = MakeCubeScene();

    CanonicalGeometrySnapshot editorSnapshot = GeometryCollisionSync::BuildSnapshot(editor.get());
    CanonicalGeometrySnapshot runtimeSnapshot = GeometryCollisionSync::BuildSnapshot(runtime.get());

    ASSERT_TRUE(editorSnapshot.valid) << editorSnapshot.error;
    ASSERT_TRUE(runtimeSnapshot.valid) << runtimeSnapshot.error;
    EXPECT_EQ(editorSnapshot.meshInstances, runtimeSnapshot.meshInstances);
    EXPECT_EQ(editorSnapshot.vertexCount, runtimeSnapshot.vertexCount);
    EXPECT_EQ(editorSnapshot.triangleCount, runtimeSnapshot.triangleCount);
    EXPECT_EQ(editorSnapshot.geometryHash, runtimeSnapshot.geometryHash);
    EXPECT_EQ(editorSnapshot.collisionHash, runtimeSnapshot.collisionHash);

    GeometryCollisionReport report = GeometryCollisionSync::Compare(editor.get(), runtime.get());
    EXPECT_TRUE(report.geometryConsistent) << report.differences.size();
    EXPECT_TRUE(report.collisionConsistent);
    EXPECT_TRUE(report.consistent);
    EXPECT_EQ(report.differences.size(), 0u);
}

TEST(utGeometryCollisionSync, CollisionScaleMismatchIsReportedOnCollisionChannel) {
    auto editor = MakeCubeScene(1.0, 1.0);
    auto runtime = MakeCubeScene(1.0, 0.5);

    GeometryCollisionReport report = GeometryCollisionSync::Compare(editor.get(), runtime.get());
    EXPECT_FALSE(report.consistent);
    EXPECT_FALSE(report.collisionConsistent);
    EXPECT_TRUE(HasDifferenceKind(report, GeometryMismatchKind::Coordinate, true));
    EXPECT_TRUE(HasDifferenceKind(report, GeometryMismatchKind::Bounds, true));

    bool foundCollisionRecord = false;
    for (const GeometryCollisionDifference &difference : report.differences) {
        if (difference.stableId.find("CollisionBox") != std::string::npos && difference.collisionChannel) {
            foundCollisionRecord = true;
        }
    }
    EXPECT_TRUE(foundCollisionRecord);
}

TEST(utGeometryCollisionSync, RenderMismatchCanBeSeparatedFromExplicitCollision) {
    GeometryCollisionOptions options;
    options.useRenderMeshesAsCollision = false;

    auto editor = MakeCubeScene(1.0, 1.0);
    auto runtime = MakeCubeScene(2.0, 1.0);

    GeometryCollisionReport report = GeometryCollisionSync::Compare(editor.get(), runtime.get(), options);
    EXPECT_FALSE(report.geometryConsistent);
    EXPECT_TRUE(report.collisionConsistent);
    EXPECT_FALSE(report.consistent);
    EXPECT_TRUE(HasDifferenceKind(report, GeometryMismatchKind::Coordinate, false));
}

TEST(utGeometryCollisionSync, ToleranceAcceptsFloatRoundTripNoiseButRejectsLargeScaleError) {
    GeometryCollisionOptions options;
    options.coordinateTolerance = 1e-5;
    options.relativeTolerance = 1e-6;

    auto closeEditor = MakeCubeScene(1.0);
    auto closeRuntime = MakeCubeScene(1.0 + 1e-7);
    GeometryCollisionReport closeReport =
            GeometryCollisionSync::Compare(closeEditor.get(), closeRuntime.get(), options);
    EXPECT_TRUE(closeReport.consistent) << closeReport.differences.size();

    auto farEditor = MakeCubeScene(1.0);
    auto farRuntime = MakeCubeScene(1.0 + 1e-3);
    GeometryCollisionReport farReport =
            GeometryCollisionSync::Compare(farEditor.get(), farRuntime.get(), options);
    EXPECT_FALSE(farReport.consistent);
    EXPECT_GT(farReport.maxAbsoluteCoordinateError, 1e-4);
}

TEST(utGeometryCollisionSync, InvalidIndicesAndNonFiniteCoordinatesAreRejected) {
    auto indexedScene = MakeCubeScene();
    indexedScene->mMeshes[0]->mFaces[0].mIndices[0] = 999;
    CanonicalGeometrySnapshot invalidIndex = GeometryCollisionSync::BuildSnapshot(indexedScene.get());
    EXPECT_FALSE(invalidIndex.valid);
    EXPECT_NE(invalidIndex.error.find("index"), std::string::npos);

    auto finiteScene = MakeCubeScene();
    finiteScene->mMeshes[0]->mVertices[0].x = std::numeric_limits<ai_real>::quiet_NaN();
    CanonicalGeometrySnapshot nonFinite = GeometryCollisionSync::BuildSnapshot(finiteScene.get());
    EXPECT_FALSE(nonFinite.valid);
    EXPECT_NE(nonFinite.error.find("finite"), std::string::npos);

    GeometryCollisionReport nullReport = GeometryCollisionSync::Compare(nullptr, nullptr);
    EXPECT_FALSE(nullReport.consistent);
    EXPECT_TRUE(HasDifferenceKind(nullReport, GeometryMismatchKind::InvalidScene));
}

TEST(utGeometryCollisionSync, FileComparisonAndExportRoundTripStayConsistent) {
    TempDirectory directory("file_roundtrip");
    fs::path editorPath = directory.path / "editor.obj";
    fs::path runtimePath = directory.path / "runtime.obj";
    WriteCubeObj(editorPath, 0.0);
    WriteCubeObj(runtimePath, 0.0);

    GeometryCollisionOptions options;
    options.coordinateTolerance = 1e-4;
    GeometryCollisionReport fileReport = GeometryCollisionSync::CompareFiles(
            editorPath.string(), runtimePath.string(), aiProcess_Triangulate, options);
    EXPECT_TRUE(fileReport.consistent) << fileReport.differences.size();

    auto scene = MakeCubeScene(1.0, 1.0, true, "EditorRender", "EditorCollision");
    fs::path exportedPath = directory.path / "exported.obj";
    GeometryCollisionReport roundTrip = GeometryCollisionSync::VerifyExportRoundTrip(
            scene.get(), exportedPath.string(), "obj", aiProcess_Triangulate, options);
    EXPECT_TRUE(roundTrip.consistent)
            << ReportDetails(roundTrip);
    EXPECT_TRUE(fs::exists(exportedPath));
}

TEST(utGeometryCollisionSync, CheckpointStoreRecoversStaleRunningRecord) {
    TempDirectory directory("checkpoint_recovery");
    ImportCheckpointStore store(directory.path.string());

    ImportCheckpointRecord succeeded;
    succeeded.assetId = "asset-a";
    succeeded.path = (directory.path / "a.obj").string();
    succeeded.state = AssetImportState::Succeeded;
    succeeded.attempts = 1;
    succeeded.geometryHash = 0x1234;
    store.Append(succeeded);

    ImportCheckpointRecord running;
    running.assetId = "asset-b";
    running.path = (directory.path / "b.obj").string();
    running.state = AssetImportState::Running;
    running.attempts = 1;
    store.Append(running);

    ImportCheckpointRecord pending;
    pending.assetId = "asset-c";
    pending.path = (directory.path / "c.obj").string();
    pending.state = AssetImportState::Pending;
    store.Append(pending);

    std::vector<std::string> recovered = store.RecoverInterrupted();
    EXPECT_EQ(recovered, std::vector<std::string>{ "asset-b" });

    std::vector<ImportCheckpointRecord> records = store.LoadRecords();
    std::unordered_map<std::string, AssetImportState> latest;
    for (const ImportCheckpointRecord &record : records) {
        latest[record.assetId] = record.state;
    }
    EXPECT_EQ(latest["asset-a"], AssetImportState::Succeeded);
    EXPECT_EQ(latest["asset-b"], AssetImportState::Pending);
    EXPECT_EQ(latest["asset-c"], AssetImportState::Pending);
}

TEST(utGeometryCollisionSync, CoordinatorResumesSucceededAndRecoversInterruptedTask) {
    TempDirectory directory("coordinator_resume");
    fs::path bPath = directory.path / "b.obj";
    fs::path cPath = directory.path / "c.obj";
    WriteCubeObj(bPath, 1.0);
    WriteCubeObj(cPath, 2.0);

    ImportCheckpointStore checkpoint(directory.path.string());
    ImportCheckpointRecord succeeded;
    succeeded.assetId = "asset-a";
    succeeded.path = (directory.path / "missing-a.obj").string();
    succeeded.state = AssetImportState::Succeeded;
    succeeded.attempts = 1;
    succeeded.geometryHash = 42;
    checkpoint.Append(succeeded);

    ImportCheckpointRecord running;
    running.assetId = "asset-b";
    running.path = bPath.string();
    running.state = AssetImportState::Running;
    running.attempts = 1;
    checkpoint.Append(running);

    std::vector<AssetImportRequest> requests = {
        { "asset-a", (directory.path / "missing-a.obj").string(), aiProcess_Triangulate, {} },
        { "asset-b", bPath.string(), aiProcess_Triangulate, {} },
        { "asset-c", cPath.string(), aiProcess_Triangulate, {} }
    };

    AssetBatchOptions options;
    options.checkpointDirectory = directory.path.string();
    options.workerThreads = 2;
    ResumableAssetImportCoordinator coordinator(options);

    AssetBatchReport report = coordinator.Run(requests);
    EXPECT_EQ(report.status, AssetBatchStatus::Completed);
    EXPECT_EQ(report.requested, 3u);
    EXPECT_EQ(report.failed, 0u) << FirstFailure(report);
    EXPECT_EQ(report.succeeded, 3u);
    EXPECT_EQ(report.skippedSucceeded, 1u);
    EXPECT_EQ(report.recovered, 1u);

    std::unordered_map<std::string, ImportCheckpointRecord> latest;
    for (const ImportCheckpointRecord &record : coordinator.CheckpointRecords()) {
        latest[record.assetId] = record;
    }
    EXPECT_EQ(latest["asset-a"].state, AssetImportState::Succeeded);
    EXPECT_EQ(latest["asset-b"].state, AssetImportState::Succeeded);
    EXPECT_EQ(latest["asset-c"].state, AssetImportState::Succeeded);
}

TEST(utGeometryCollisionSync, ConcurrentImportsKeepPerAssetFingerprintsIsolated) {
    TempDirectory directory("concurrent_isolation");
    constexpr std::size_t assetCount = 64;
    std::vector<AssetImportRequest> requests;
    std::unordered_map<std::string, std::uint64_t> expectedHashes;
    requests.reserve(assetCount);
    expectedHashes.reserve(assetCount * 2);

    for (std::size_t index = 0; index < assetCount; ++index) {
        fs::path path = directory.path / ("asset_" + std::to_string(index) + ".obj");
        WriteCubeObj(path, static_cast<double>(index) * 0.01);

        Assimp::Importer importer;
        const aiScene *scene = importer.ReadFile(path.string(), aiProcess_Triangulate);
        ASSERT_NE(scene, nullptr) << importer.GetErrorString();
        CanonicalGeometrySnapshot snapshot = GeometryCollisionSync::BuildSnapshot(scene);
        ASSERT_TRUE(snapshot.valid) << snapshot.error;

        std::string assetId = "asset-" + std::to_string(index);
        expectedHashes[assetId] = snapshot.geometryHash;
        requests.push_back({ assetId, path.string(), aiProcess_Triangulate, {} });
    }

    AssetBatchOptions options;
    options.checkpointDirectory = (directory.path / "checkpoint").string();
    options.workerThreads = 16;
    options.resumeSucceeded = false;
    ResumableAssetImportCoordinator coordinator(options);

    AssetBatchReport report = coordinator.Run(requests);
    EXPECT_EQ(report.status, AssetBatchStatus::Completed);
    EXPECT_EQ(report.failed, 0u) << FirstFailure(report);
    EXPECT_EQ(report.succeeded, assetCount);
    EXPECT_EQ(report.outcomes.size(), assetCount);

    for (const AssetImportOutcome &outcome : report.outcomes) {
        ASSERT_TRUE(outcome.Succeeded()) << outcome.assetId << ": " << outcome.error;
        auto expected = expectedHashes.find(outcome.assetId);
        ASSERT_NE(expected, expectedHashes.end());
        EXPECT_EQ(outcome.metrics.geometryHash, expected->second) << outcome.assetId;
    }
}

TEST(utGeometryCollisionSync, CanceledBatchCanResumeWithoutLosingCompletedAssets) {
    TempDirectory directory("cancel_resume");
    constexpr std::size_t assetCount = 400;
    std::vector<AssetImportRequest> requests(assetCount);
    for (std::size_t index = 0; index < assetCount; ++index) {
        fs::path path = directory.path / ("asset_" + std::to_string(index) + ".obj");
        WriteCubeObj(path, static_cast<double>(index % 32) * 0.01);
        requests[index] = { "asset-" + std::to_string(index), path.string(), aiProcess_Triangulate, {} };
    }

    AssetBatchOptions firstOptions;
    firstOptions.checkpointDirectory = (directory.path / "checkpoint").string();
    firstOptions.workerThreads = 8;
    firstOptions.resumeSucceeded = true;

    ResumableAssetImportCoordinator *coordinatorPointer = nullptr;
    std::atomic<unsigned> completedCallbacks{ 0 };
    firstOptions.onOutcome = [&](const AssetImportOutcome &) {
        if (completedCallbacks.fetch_add(1, std::memory_order_relaxed) == 0 && coordinatorPointer != nullptr) {
            coordinatorPointer->Cancel();
        }
    };

    ResumableAssetImportCoordinator firstCoordinator(firstOptions);
    coordinatorPointer = &firstCoordinator;
    AssetBatchReport firstReport = firstCoordinator.Run(requests);
    EXPECT_EQ(firstReport.status, AssetBatchStatus::Canceled);
    EXPECT_EQ(firstReport.failed, 0u) << FirstFailure(firstReport);
    EXPECT_GT(firstReport.succeeded, 0u);
    EXPECT_LT(firstReport.succeeded, assetCount);

    AssetBatchOptions secondOptions;
    secondOptions.checkpointDirectory = firstOptions.checkpointDirectory;
    secondOptions.workerThreads = 8;
    secondOptions.resumeSucceeded = true;
    ResumableAssetImportCoordinator secondCoordinator(secondOptions);
    AssetBatchReport secondReport = secondCoordinator.Run(requests);

    EXPECT_EQ(secondReport.status, AssetBatchStatus::Completed);
    EXPECT_EQ(secondReport.failed, 0u) << FirstFailure(secondReport);
    EXPECT_EQ(secondReport.succeeded, assetCount);
    EXPECT_GT(secondReport.skippedSucceeded, 0u);

    std::unordered_map<std::string, AssetImportState> latest;
    for (const ImportCheckpointRecord &record : secondCoordinator.CheckpointRecords()) {
        latest[record.assetId] = record.state;
    }
    EXPECT_EQ(latest.size(), assetCount);
    for (const auto &entry : latest) {
        EXPECT_EQ(entry.second, AssetImportState::Succeeded) << entry.first;
    }
}

TEST(utGeometryCollisionSync, TenThousandAssetsBatchImportHasNoFailures) {
    TempDirectory directory("ten_thousand");
    constexpr std::size_t assetCount = 10000;
    std::vector<AssetImportRequest> requests;
    requests.reserve(assetCount);

    for (std::size_t index = 0; index < assetCount; ++index) {
        std::string number = std::to_string(index);
        number.insert(number.begin(), 5 - std::min<std::size_t>(5, number.size()), '0');
        fs::path path = directory.path / ("asset_" + number + ".obj");
        WriteCubeObj(path, static_cast<double>(index % 128) * 0.001);
        requests.push_back({ "asset-" + std::to_string(index), path.string(), aiProcess_Triangulate, {} });
    }

    AssetBatchOptions options;
    options.checkpointDirectory = (directory.path / "checkpoint").string();
    options.workerThreads = 16;
    options.resumeSucceeded = false;

    ResumableAssetImportCoordinator coordinator(options);
    const auto started = std::chrono::steady_clock::now();
    AssetBatchReport report = coordinator.Run(requests);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);

    EXPECT_EQ(report.requested, assetCount);
    EXPECT_EQ(report.status, AssetBatchStatus::Completed);
    EXPECT_EQ(report.failed, 0u) << FirstFailure(report);
    EXPECT_EQ(report.succeeded, assetCount);
    EXPECT_EQ(report.outcomes.size(), assetCount);

    std::unordered_map<std::string, AssetImportState> latest;
    latest.reserve(assetCount * 2);
    for (const ImportCheckpointRecord &record : coordinator.CheckpointRecords()) {
        latest[record.assetId] = record.state;
    }
    EXPECT_EQ(latest.size(), assetCount);
    for (const auto &entry : latest) {
        EXPECT_EQ(entry.second, AssetImportState::Succeeded) << entry.first;
    }

    std::cout << "TenThousandAssets elapsed_ms=" << elapsed.count()
              << " checkpoint_records=" << coordinator.CheckpointRecords().size() << '\n';
}
