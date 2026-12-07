#include "UnitTestPCH.h"

#include <assimp/AssetDependencyGraph.h>
#include <assimp/AssetDependencyImportRunner.h>
#include <assimp/DefaultIOSystem.h>
#include <assimp/Importer.hpp>
#include <assimp/MemoryIOWrapper.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#    include <process.h>
#else
#    include <unistd.h>
#endif

namespace Assimp {
namespace {

constexpr const char *kSimpleObj =
    "# Minimal triangle for dependency runner tests\n"
    "v 0.0 0.0 0.0\n"
    "v 1.0 0.0 0.0\n"
    "v 0.0 1.0 0.0\n"
    "f 1 2 3\n";

int CurrentProcessId() {
#if defined(_WIN32)
    return _getpid();
#else
    return getpid();
#endif
}

class InMemoryDependencyIOSystem : public IOSystem {
public:
    void AddFile(const std::string &path, std::string content = "asset-bytes") {
        m_files.emplace(path, std::move(content));
    }

    bool Exists(const char *pFile) const override {
        return pFile != nullptr && m_files.find(pFile) != m_files.end();
    }

    char getOsSeparator() const override {
        return '/';
    }

    IOStream *Open(const char *pFile, const char * /*pMode*/ = "rb") override {
        auto found = m_files.find(pFile == nullptr ? "" : pFile);
        if (found == m_files.end()) {
            return nullptr;
        }
        return new MemoryIOStream(reinterpret_cast<const uint8_t *>(found->second.data()),
            found->second.size());
    }

    void Close(IOStream *pFile) override {
        delete pFile;
    }

private:
    std::unordered_map<std::string, std::string> m_files;
};

class TempAssetDirectory {
public:
    explicit TempAssetDirectory(const std::string &label) {
        const std::string uniqueSuffix = std::to_string(CurrentProcessId()) + "_" +
            std::to_string(reinterpret_cast<std::uintptr_t>(this));
        m_path = std::filesystem::temp_directory_path() /
            ("assimp_dependency_test_" + label + "_" + uniqueSuffix);
        std::filesystem::create_directories(m_path);
    }

    ~TempAssetDirectory() {
        std::error_code error;
        std::filesystem::remove_all(m_path, error);
    }

    std::string Path(const std::string &relative) const {
        return (m_path / relative).string();
    }

    void Write(const std::string &relative, const std::string &content) const {
        const std::filesystem::path filePath = m_path / relative;
        std::filesystem::create_directories(filePath.parent_path());
        std::ofstream stream(filePath, std::ios::binary | std::ios::trunc);
        stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

private:
    std::filesystem::path m_path;
};

bool ContainsIndex(const std::vector<std::size_t> &indices, std::size_t value) {
    return std::find(indices.begin(), indices.end(), value) != indices.end();
}

const AssetDependencyIssueRecord *FindIssue(const AssetDependencyReport &report,
    AssetDependencyIssueKind kind, std::size_t targetNode = static_cast<std::size_t>(-1)) {
    for (const AssetDependencyIssueRecord &issue : report.issues) {
        if (issue.issue == kind && (targetNode == static_cast<std::size_t>(-1) ||
            issue.targetNode == targetNode)) {
            return &issue;
        }
    }
    return nullptr;
}

} // namespace

TEST(utAssetDependencyGraph, DetectsCyclicDependenciesAndKeepsResolutionBounded) {
    InMemoryDependencyIOSystem io;
    io.AddFile("/graph/a.model", kSimpleObj);
    io.AddFile("/graph/b.model", kSimpleObj);

    AssetDependencyGraph graph;
    const std::size_t nodeA = graph.AddAsset("a", "/graph/a.model", AssetNodeKind::Model, true);
    const std::size_t nodeB = graph.AddAsset("b", "/graph/b.model", AssetNodeKind::Model, true);
    graph.AddEdge(nodeA, nodeB, AssetDependencyRequirement::Required, "b.model");
    graph.AddEdge(nodeB, nodeA, AssetDependencyRequirement::Required, "a.model");

    AssetDependencyResolveOptions options;
    options.probeOpenability = false;
    options.useCaseInsensitivePathFallback = false;

    const AssetDependencyReport &report = graph.Resolve(io, options);

    EXPECT_TRUE(report.resolved);
    EXPECT_EQ(report.cycleNodeCount, 2u);
    EXPECT_EQ(report.cycleEdgeCount, 2u);
    EXPECT_EQ(report.loadOrder.size(), 2u);
    EXPECT_NE(FindIssue(report, AssetDependencyIssueKind::Cycle), nullptr);
    EXPECT_EQ(graph.Nodes()[nodeA].state, AssetLoadState::Cycle);
    EXPECT_EQ(graph.Nodes()[nodeB].state, AssetLoadState::Cycle);

    const std::vector<std::size_t> affected = graph.GetAffectedDependents(nodeA);
    EXPECT_TRUE(ContainsIndex(affected, nodeA));
    EXPECT_TRUE(ContainsIndex(affected, nodeB));
}

TEST(utAssetDependencyGraph, RecordsMissingRequiredDependencyAndMarksImpactScope) {
    InMemoryDependencyIOSystem io;
    io.AddFile("/batch/root.obj", kSimpleObj);

    AssetDependencyGraph graph;
    const std::size_t root = graph.AddAsset("root", "/batch/root.obj", AssetNodeKind::Model, true);
    const std::size_t missingEdge = graph.AddDependency(root, "missing/material.mtl",
        AssetDependencyRequirement::Required, "missing-material", AssetNodeKind::Material);
    const std::size_t missingDependency = graph.Edges()[missingEdge].target;

    AssetDependencyResolveOptions options;
    options.probeOpenability = false;
    options.useCaseInsensitivePathFallback = false;

    const AssetDependencyReport &report = graph.Resolve(io, options);

    EXPECT_EQ(graph.Nodes()[missingDependency].state, AssetLoadState::Missing);
    EXPECT_EQ(graph.Nodes()[root].state, AssetLoadState::Blocked);
    EXPECT_TRUE(report.hasBlockingFailures);
    EXPECT_EQ(report.missingNodeCount, 1u);
    EXPECT_EQ(report.blockedNodeCount, 1u);

    const AssetDependencyIssueRecord *issue =
        FindIssue(report, AssetDependencyIssueKind::Missing, missingDependency);
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->requirement, AssetDependencyRequirement::Required);
    EXPECT_EQ(issue->impact, AssetImpactLevel::RequiredFailure);

    const std::vector<std::size_t> affected = graph.GetAffectedDependents(missingDependency);
    EXPECT_TRUE(ContainsIndex(affected, missingDependency));
    EXPECT_TRUE(ContainsIndex(affected, root));
    EXPECT_FALSE(graph.IsReadyForImport(root));
}

TEST(utAssetDependencyGraph, DegradesCorruptOptionalDependencyWithoutBlockingAsset) {
    InMemoryDependencyIOSystem io;
    io.AddFile("/assets/root.obj", kSimpleObj);
    io.AddFile("/assets/textures/corrupt.png", "BAD!");

    AssetDependencyGraph graph;
    const std::size_t root = graph.AddAsset("root", "/assets/root.obj", AssetNodeKind::Model, true);
    const std::size_t corruptEdge = graph.AddDependency(root, "textures/corrupt.png",
        AssetDependencyRequirement::Optional, "corrupt-texture", AssetNodeKind::Texture);

    AssetDependencyResolveOptions options;
    options.useCaseInsensitivePathFallback = false;
    options.validator = [](const AssetDependencyNode &node, IOSystem &fileIO) -> AssetDependencyValidation {
        if (node.kind != AssetNodeKind::Texture) {
            return AssetDependencyValidation{};
        }
        IOStream *stream = fileIO.Open(node.resolvedPath.c_str(), "rb");
        if (stream == nullptr) {
            return AssetDependencyValidation{false, "cannot open texture"};
        }
        char magic[4] = {};
        const size_t readCount = stream->Read(magic, 1, sizeof(magic));
        fileIO.Close(stream);
        if (readCount != sizeof(magic) || std::string(magic, sizeof(magic)) != "GOOD") {
            return AssetDependencyValidation{false, "texture magic validation failed"};
        }
        return AssetDependencyValidation{};
    };

    const AssetDependencyReport &report = graph.Resolve(io, options);
    const std::size_t corruptDependency = graph.Edges()[corruptEdge].target;

    EXPECT_EQ(graph.Nodes()[corruptDependency].state, AssetLoadState::Corrupt);
    EXPECT_EQ(graph.Nodes()[root].state, AssetLoadState::Degraded);
    EXPECT_EQ(report.corruptNodeCount, 1u);
    EXPECT_EQ(report.degradedNodeCount, 1u);
    EXPECT_FALSE(report.hasBlockingFailures);
    EXPECT_TRUE(graph.IsReadyForImport(root));

    const AssetDependencyIssueRecord *issue =
        FindIssue(report, AssetDependencyIssueKind::Corrupt, corruptDependency);
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->requirement, AssetDependencyRequirement::Optional);
    EXPECT_EQ(issue->impact, AssetImpactLevel::OptionalDegradation);
}

TEST(utAssetDependencyGraph, ResolvesDifferentPathCaseOnCaseSensitiveFilesystem) {
    TempAssetDirectory directory("path_case");
    directory.Write("case_assets/model.obj", kSimpleObj);
    directory.Write("case_assets/textures/diffuse.png", "valid-image-bytes");

    AssetDependencyGraph graph;
    const std::string rootPath = directory.Path("Case_Assets/Model.OBJ");
    const std::size_t root = graph.AddAsset("case-root", rootPath, AssetNodeKind::Model, true);
    const std::size_t caseEdge = graph.AddDependency(root, "Textures/Diffuse.PNG",
        AssetDependencyRequirement::Required);

    const AssetDependencyResolveOptions options;
    DefaultIOSystem fileIO;
    const AssetDependencyReport &report = graph.Resolve(fileIO, options);
    const AssetDependencyEdge &edge = graph.Edges()[caseEdge];

    EXPECT_EQ(edge.state, AssetLoadState::Available);
    EXPECT_FALSE(report.hasBlockingFailures);
    EXPECT_NE(edge.resolvedPath.find("case_assets/textures/diffuse.png"), std::string::npos);

#if defined(__linux__)
    EXPECT_TRUE(edge.caseCorrected);
    EXPECT_EQ(edge.issue, AssetDependencyIssueKind::CaseCorrected);
    EXPECT_TRUE(graph.Nodes()[root].caseCorrected);
    const AssetDependencyIssueRecord *issue =
        FindIssue(report, AssetDependencyIssueKind::CaseCorrected, edge.target);
    ASSERT_NE(issue, nullptr);
    EXPECT_TRUE(issue->caseCorrected);
#else
    EXPECT_TRUE(edge.caseCorrected || edge.issue == AssetDependencyIssueKind::None);
#endif
}

TEST(utAssetDependencyGraph, BatchImportReturnsPartialSuccessAndKeepsSuccessfulScene) {
    TempAssetDirectory directory("batch_partial_success");
    directory.Write("good.obj", kSimpleObj);
    directory.Write("blocked.obj", kSimpleObj);
    directory.Write("textures/corrupt.png", "BAD!");

    AssetDependencyGraph graph;
    const std::size_t goodRoot = graph.AddAsset("good-root", directory.Path("good.obj"),
        AssetNodeKind::Model, true);
    const std::size_t blockedRoot = graph.AddAsset("blocked-root", directory.Path("blocked.obj"),
        AssetNodeKind::Model, true);
    const std::size_t missingEdge = graph.AddDependency(blockedRoot, "missing/material.mtl",
        AssetDependencyRequirement::Required);
    const std::size_t corruptEdge = graph.AddDependency(goodRoot, "textures/corrupt.png",
        AssetDependencyRequirement::Optional, "corrupt-texture", AssetNodeKind::Texture);

    AssetDependencyResolveOptions options;
    options.validator = [](const AssetDependencyNode &node, IOSystem &fileIO) -> AssetDependencyValidation {
        if (node.kind != AssetNodeKind::Texture) {
            return AssetDependencyValidation{};
        }
        IOStream *stream = fileIO.Open(node.resolvedPath.c_str(), "rb");
        if (stream == nullptr) {
            return AssetDependencyValidation{false, "cannot open texture"};
        }
        char magic[4] = {};
        const size_t readCount = stream->Read(magic, 1, sizeof(magic));
        fileIO.Close(stream);
        if (readCount != sizeof(magic) || std::string(magic, sizeof(magic)) != "GOOD") {
            return AssetDependencyValidation{false, "corrupt optional texture"};
        }
        return AssetDependencyValidation{};
    };

    DefaultIOSystem fileIO;
    const AssetDependencyReport &report = graph.Resolve(fileIO, options);
    ASSERT_TRUE(report.hasBlockingFailures);
    EXPECT_EQ(graph.Nodes()[goodRoot].state, AssetLoadState::Degraded);
    EXPECT_EQ(graph.Nodes()[blockedRoot].state, AssetLoadState::Blocked);

    Importer importer;
    AssetDependencyImportRunner runner(importer);
    const AssetImportRunResult result = runner.Run(graph);

    EXPECT_EQ(result.requested, 2u);
    EXPECT_EQ(result.succeeded, 1u);
    EXPECT_EQ(result.skipped, 1u);
    EXPECT_EQ(result.failed, 0u);
    EXPECT_EQ(result.degradedSucceeded, 1u);
    EXPECT_TRUE(result.partialSuccess);
    EXPECT_EQ(result.outcomes.size(), 2u);

    const AssetImportOutcome *goodOutcome = nullptr;
    const AssetImportOutcome * blockedOutcome = nullptr;
    for (const AssetImportOutcome &outcome : result.outcomes) {
        if (outcome.nodeIndex == goodRoot) {
            goodOutcome = &outcome;
        } else if (outcome.nodeIndex == blockedRoot) {
            blockedOutcome = &outcome;
        }
    }

    ASSERT_NE(goodOutcome, nullptr);
    EXPECT_TRUE(goodOutcome->succeeded);
    EXPECT_TRUE(goodOutcome->degraded);
    ASSERT_NE(goodOutcome->scene, nullptr);
    EXPECT_GT(goodOutcome->scene->mNumMeshes, 0u);
    EXPECT_EQ(graph.Nodes()[goodRoot].state, AssetLoadState::Loaded);

    ASSERT_NE(blockedOutcome, nullptr);
    EXPECT_FALSE(blockedOutcome->attempted);
    EXPECT_FALSE(blockedOutcome->succeeded);
    EXPECT_EQ(blockedOutcome->finalState, AssetLoadState::Skipped);
    EXPECT_EQ(graph.Nodes()[blockedRoot].state, AssetLoadState::Skipped);

    const std::size_t missingDependency = graph.Edges()[missingEdge].target;
    const std::vector<std::size_t> affected = graph.GetAffectedDependents(missingDependency);
    EXPECT_TRUE(ContainsIndex(affected, blockedRoot));
    EXPECT_EQ(graph.Edges()[corruptEdge].requirement, AssetDependencyRequirement::Optional);
}

TEST(utAssetDependencyGraph, ResolvesTenThousandAssetsWithin300Milliseconds) {
    constexpr std::size_t kAssetCount = 10000;
    InMemoryDependencyIOSystem io;
    AssetDependencyGraph graph;
    std::vector<std::size_t> assets;
    assets.reserve(kAssetCount);

    for (std::size_t i = 0; i < kAssetCount; ++i) {
        const std::string path = "/perf/assets/asset_" + std::to_string(i) + ".model";
        assets.push_back(graph.AddAsset("asset_" + std::to_string(i), path,
            AssetNodeKind::Model, true));
        io.AddFile(path, "performance-asset");
    }
    for (std::size_t i = 1; i < kAssetCount; ++i) {
        graph.AddEdge(assets[i], assets[i - 1], AssetDependencyRequirement::Required);
    }

    AssetDependencyResolveOptions options;
    options.probeOpenability = false;
    options.useCaseInsensitivePathFallback = false;

    const auto startedAt = std::chrono::steady_clock::now();
    const AssetDependencyReport &report = graph.Resolve(io, options);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startedAt);

    std::cout << "AssetDependencyGraph 10,000-asset resolution: " << elapsed.count()
              << " ms (report timer "
              << std::chrono::duration_cast<std::chrono::milliseconds>(report.resolutionTime).count()
              << " ms)\n";

    EXPECT_EQ(report.nodeCount, kAssetCount);
    EXPECT_EQ(report.edgeCount, kAssetCount - 1);
    EXPECT_FALSE(report.hasBlockingFailures);
    EXPECT_EQ(report.loadOrder.size(), kAssetCount);
    EXPECT_LT(elapsed, std::chrono::milliseconds(300));
    EXPECT_LT(report.resolutionTime, std::chrono::nanoseconds(300'000'000));
}

} // namespace Assimp
