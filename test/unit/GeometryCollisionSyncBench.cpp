#include <assimp/GeometryCollisionSync.h>
#include <assimp/postprocess.h>
#include <assimp/Importer.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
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

std::string PaddedNumber(std::size_t value, std::size_t width) {
    std::string result = std::to_string(value);
    if (result.size() < width) {
        result.insert(result.begin(), width - result.size(), '0');
    }
    return result;
}

void WriteBenchAsset(const fs::path &path, std::size_t seed) {
    std::ofstream output(path);
    const double offset = static_cast<double>(seed % 128) * 0.001;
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

double MedianMilliseconds(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    if (samples.empty()) {
        return 0.0;
    }
    if (samples.size() % 2 == 1) {
        return samples[samples.size() / 2];
    }
    return (samples[samples.size() / 2 - 1] + samples[samples.size() / 2]) * 0.5;
}

double ElapsedMilliseconds(const std::chrono::steady_clock::time_point &start) {
    return std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(
            std::chrono::steady_clock::now() - start)
            .count();
}

} // namespace

int main(int argc, char **argv) {
    std::size_t assetCount = 10000;
    unsigned int workerThreads = 0;
    int timingRounds = 3;
    std::size_t timingAssetCount = 500;

    if (argc > 1) {
        assetCount = static_cast<std::size_t>(std::strtoull(argv[1], nullptr, 10));
    }
    if (argc > 2) {
        workerThreads = static_cast<unsigned int>(std::atoi(argv[2]));
    }
    if (argc > 3) {
        timingRounds = std::max(1, std::atoi(argv[3]));
    }
    if (argc > 4) {
        timingAssetCount = static_cast<std::size_t>(std::strtoull(argv[4], nullptr, 10));
    }
    assetCount = std::max<std::size_t>(1, assetCount);
    timingAssetCount = std::max<std::size_t>(1, std::min(timingAssetCount, assetCount));

    const fs::path root = fs::temp_directory_path() /
                          ("assimp_geometry_collision_bench_" + PaddedNumber(
                                                                        static_cast<std::size_t>(std::chrono::steady_clock::now().time_since_epoch().count()), 16));
    const fs::path assetDirectory = root / "assets";
    const fs::path checkpointDirectory = root / "checkpoint";
    fs::create_directories(assetDirectory);

    std::vector<std::string> paths;
    std::vector<AssetImportRequest> requests;
    paths.reserve(assetCount);
    requests.reserve(assetCount);

    for (std::size_t index = 0; index < assetCount; ++index) {
        fs::path path = assetDirectory / ("asset_" + PaddedNumber(index, 6) + ".obj");
        WriteBenchAsset(path, index);
        std::string pathString = path.string();
        paths.push_back(pathString);
        requests.push_back({ "asset-" + std::to_string(index), pathString,
                aiProcess_Triangulate, GeometryCollisionOptions() });
    }

    const GeometryCollisionOptions options;
    std::vector<double> baselineSamples;
    std::vector<double> enrichedSamples;
    baselineSamples.reserve(static_cast<std::size_t>(timingRounds));
    enrichedSamples.reserve(static_cast<std::size_t>(timingRounds));

    std::uint64_t checksum = 0;
    for (int round = 0; round < timingRounds; ++round) {
        auto baselineStart = std::chrono::steady_clock::now();
        for (std::size_t index = 0; index < timingAssetCount; ++index) {
            Assimp::Importer importer;
            const aiScene *scene = importer.ReadFile(paths[index].c_str(), aiProcess_Triangulate);
            if (scene == nullptr) {
                std::cerr << "BASELINE_IMPORT_FAIL " << paths[index] << ' ' << importer.GetErrorString() << '\n';
                return 2;
            }
            checksum += static_cast<std::uint64_t>(scene->mNumMeshes);
            checksum += scene->mMeshes[0]->mNumVertices;
        }
        baselineSamples.push_back(ElapsedMilliseconds(baselineStart));

        auto enrichedStart = std::chrono::steady_clock::now();
        for (std::size_t index = 0; index < timingAssetCount; ++index) {
            Assimp::Importer importer;
            const aiScene *scene = importer.ReadFile(paths[index].c_str(), aiProcess_Triangulate);
            if (scene == nullptr) {
                std::cerr << "ENRICHED_IMPORT_FAIL " << paths[index] << ' ' << importer.GetErrorString() << '\n';
                return 2;
            }
            CanonicalGeometrySnapshot snapshot = GeometryCollisionSync::BuildSnapshot(scene, options);
            if (!snapshot.valid) {
                std::cerr << "SNAPSHOT_FAIL " << paths[index] << ' ' << snapshot.error << '\n';
                return 2;
            }
            checksum += snapshot.geometryHash;
        }
        enrichedSamples.push_back(ElapsedMilliseconds(enrichedStart));
    }

    const double baselineMedianMs = MedianMilliseconds(baselineSamples);
    const double enrichedMedianMs = MedianMilliseconds(enrichedSamples);
    const double ratio = baselineMedianMs > 0.0 ? enrichedMedianMs / baselineMedianMs : 0.0;

    AssetBatchOptions batchOptions;
    batchOptions.checkpointDirectory = checkpointDirectory.string();
    batchOptions.workerThreads = workerThreads;
    batchOptions.resumeSucceeded = false;
    ResumableAssetImportCoordinator coordinator(batchOptions);

    auto batchStart = std::chrono::steady_clock::now();
    AssetBatchReport report = coordinator.Run(requests);
    const double batchElapsedMs = ElapsedMilliseconds(batchStart);

    AssetBatchOptions resumeOptions = batchOptions;
    resumeOptions.resumeSucceeded = true;
    ResumableAssetImportCoordinator resumeCoordinator(resumeOptions);
    auto resumeStart = std::chrono::steady_clock::now();
    AssetBatchReport resumeReport = resumeCoordinator.Run(requests);
    const double resumeElapsedMs = ElapsedMilliseconds(resumeStart);

    std::cout << "assets=" << assetCount
              << " timing_assets=" << timingAssetCount
              << " rounds=" << timingRounds
              << " threads=" << (workerThreads == 0 ? std::thread::hardware_concurrency() : workerThreads)
              << " checksum=" << checksum << '\n';
    std::cout << "baseline_median_ms=" << baselineMedianMs << '\n';
    std::cout << "enriched_median_ms=" << enrichedMedianMs << '\n';
    std::cout << "ratio=" << ratio << " threshold=1.20\n";
    std::cout << "batch_status=" << static_cast<int>(report.status)
              << " succeeded=" << report.succeeded
              << " failed=" << report.failed
              << " elapsed_ms=" << batchElapsedMs << '\n';
    std::cout << "resume_skipped=" << resumeReport.skippedSucceeded
              << " resume_failed=" << resumeReport.failed
              << " resume_elapsed_ms=" << resumeElapsedMs << '\n';

    bool gatePassed = ratio <= 1.20 &&
                      report.status == AssetBatchStatus::Completed &&
                      report.failed == 0 && report.succeeded == assetCount &&
                      resumeReport.failed == 0 && resumeReport.skippedSucceeded == assetCount;

    fs::remove_all(root);
    if (!gatePassed) {
        if (report.failed > 0) {
            for (const AssetImportOutcome &outcome : report.outcomes) {
                if (!outcome.Succeeded()) {
                    std::cerr << "BATCH_FAILURE " << outcome.assetId << ' ' << outcome.error << '\n';
                    break;
                }
            }
        }
        std::cerr << "BENCH_FAIL: geometry/collision batch or 1.20x import gate missed\n";
        return 1;
    }

    std::cout << "BENCH_PASS: geometry/collision consistency, 1.20x overhead, recovery and 10k batch gates\n";
    return 0;
}
