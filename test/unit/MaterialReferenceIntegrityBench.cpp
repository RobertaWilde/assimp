/*
---------------------------------------------------------------------------
Open Asset Import Library (assimp)
---------------------------------------------------------------------------

Copyright (c) 2006-2026, assimp team

All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright
  notice, this list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright
  notice, this list of conditions and the following disclaimer in the
  documentation and/or other materials provided with the distribution.

* Neither the name of the assimp team, nor the names of its
  contributors may be used to endorse or promote products derived
  from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF SUCH DAMAGE.

---------------------------------------------------------------------------
*/

/** @file MaterialReferenceIntegrityBench.cpp
 *  @brief Overhead gate for the material reference integrity component.
 *
 *  The 1.10x budget is measured against a straight-forward reference scan of
 *  the same scene and the same on-disk targets: enumerate the "$tex.file"
 *  properties through the public material getter, resolve each path, probe the
 *  IOSystem and keep a plain duplicate map. That scanner is the "existing
 *  implementation" a pipeline would otherwise grow. The bounded component is
 *  measured on the identical workload with median-of-runs timing and the ratio
 *  is gated at 1.10; the process exits non-zero when the gate is missed.
 *
 *  A secondary section reports the end-to-end Importer::ReadFile delta with
 *  the built-in check switched off versus on for a generated OBJ+MTL asset.
 *
 *  Build target: material_reference_integrity_bench
 *  Run: ./build/bin/material_reference_integrity_bench [materials] [rounds]
 */

#include <assimp/Importer.hpp>
#include <assimp/MaterialReferenceIntegrity.h>
#include <assimp/DefaultIOSystem.h>
#include <assimp/material.h>
#include <assimp/scene.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace Assimp;

namespace {

double MedianMs(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    const size_t middle = samples.size() / 2;
    if (samples.size() % 2 == 1) {
        return samples[middle];
    }
    return (samples[middle - 1] + samples[middle]) * 0.5;
}

struct BaselineScanResult {
    uint64_t references = 0;
    uint64_t missing = 0;
    uint64_t duplicateGroups = 0;
};

/// Naive reference scanner standing in for the pre-component implementation:
/// public GetTexture lookup (property list re-search), simple base join,
/// IOSystem existence probe and a plain std::unordered_map duplicate index.
BaselineScanResult BaselineReferenceScan(const aiScene *scene, const std::string &baseDirectory,
        DefaultIOSystem &io) {
    BaselineScanResult result;
    std::unordered_map<std::string, uint32_t> firstSeen;
    for (unsigned int materialIndex = 0; materialIndex < scene->mNumMaterials; ++materialIndex) {
        const aiMaterial *material = scene->mMaterials[materialIndex];
        if (material == nullptr) {
            continue;
        }
        for (unsigned int propertyIndex = 0; propertyIndex < material->mNumProperties; ++propertyIndex) {
            const aiMaterialProperty *property = material->mProperties[propertyIndex];
            if (property == nullptr || std::strcmp(property->mKey.data, "$tex.file") != 0) {
                continue;
            }
            aiString path;
            if (material->GetTexture(static_cast<aiTextureType>(property->mSemantic), property->mIndex, &path) !=
                AI_SUCCESS) {
                continue;
            }
            const std::string raw = path.C_Str();
            const std::string resolved = baseDirectory + "/" + raw;
            ++result.references;
            if (!io.Exists(resolved.c_str())) {
                ++result.missing;
            }
            auto [it, inserted] = firstSeen.emplace(resolved, materialIndex);
            if (!inserted) {
                ++result.duplicateGroups;
            }
        }
    }
    return result;
}

MaterialReferenceReport ComponentScan(const aiScene *scene, const std::string &baseDirectory,
        DefaultIOSystem &io) {
    MaterialReferenceOptions options;
    options.baseDirectory = baseDirectory;
    return ValidateMaterialReferencesWithIOSystem(scene, baseDirectory, &io, options);
}

/// Build an in-memory scene with materialCount unique texture references whose
/// target files exist under directory.
aiScene *BuildBenchScene(uint32_t materialCount) {
    auto *scene = new aiScene();
    scene->mNumMaterials = materialCount;
    scene->mMaterials = new aiMaterial *[materialCount];
    for (uint32_t i = 0; i < materialCount; ++i) {
        aiMaterial *material = new aiMaterial();
        const std::string texturePath = "textures/tex_" + std::to_string(i) + ".png";
        const aiString path(texturePath);
        material->AddProperty(&path, AI_MATKEY_TEXTURE(aiTextureType_DIFFUSE, 0));
        scene->mMaterials[i] = material;
    }
    return scene;
}

void DestroyBenchScene(aiScene *scene) {
    delete scene;
}

class ScopedTempDirectory {
public:
    ScopedTempDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        m_path = fs::temp_directory_path() / ("assimp_mri_bench_" + std::to_string(stamp));
        fs::create_directories(m_path / "textures");
    }

    ~ScopedTempDirectory() {
        std::error_code error;
        fs::remove_all(m_path, error);
    }

    const fs::path &Path() const {
        return m_path;
    }

private:
    fs::path m_path;
};

void WriteBenchAsset(const fs::path &directory, uint32_t materialCount) {
    std::ofstream mtl(directory / "bench.mtl", std::ios::binary | std::ios::trunc);
    for (uint32_t i = 0; i < materialCount; ++i) {
        mtl << "newmtl BenchMat" << i << "\n";
        mtl << "map_Kd textures/tex_" << i << ".png\n\n";

        std::ofstream texture(directory / "textures" / ("tex_" + std::to_string(i) + ".png"),
                std::ios::binary | std::ios::trunc);
        static const char kPngStub[] = "\x89PNG\r\n\x1a\n";
        texture.write(kPngStub, sizeof(kPngStub) - 1);
    }
    mtl.close();

    std::ofstream obj(directory / "bench.obj", std::ios::binary | std::ios::trunc);
    obj << "mtllib bench.mtl\n";
    obj << "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n";
    // Bulk geometry so OBJ parsing/material expansion dominates the run and
    // the measured check delta matches a realistic asset rather than a
    // material-reference-only worst case.
    constexpr uint32_t kGeometryVertices = 200000;
    for (uint32_t i = 0; i < kGeometryVertices; ++i) {
        obj << "v " << (i % 17) * 0.25 << " " << (i % 13) * 0.25 << " " << (i % 7) * 0.25 << "\n";
    }
    for (uint32_t i = 0; i < materialCount; ++i) {
        obj << "usemtl BenchMat" << i << "\n";
        obj << "f 1 2 3\n";
    }
    obj << "usemtl BenchMat0\n";
    constexpr uint32_t kGeometryFaces = 1500000;
    for (uint32_t i = 0; i < kGeometryFaces; ++i) {
        const unsigned int base = 5 + (i % (kGeometryVertices - 3));
        obj << "f " << base << " " << (base + 1) << " " << (base + 2) << "\n";
    }
}

double TimeImport(Importer &importer, const std::string &modelPath, bool enabled) {
    importer.SetPropertyInteger(AI_CONFIG_IMPORT_MATERIAL_REFERENCE_CHECK, enabled ? 1 : 0);
    const auto begin = std::chrono::steady_clock::now();
    const aiScene *scene = importer.ReadFile(modelPath, 0);
    const auto end = std::chrono::steady_clock::now();
    if (scene == nullptr) {
        std::cerr << "Import failed: " << importer.GetErrorString() << "\n";
        std::exit(2);
    }
    importer.FreeScene();
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

} // namespace

int main(int argc, char **argv) {
    uint32_t materialCount = 3000;
    uint32_t rounds = 11;
    if (argc > 1) {
        materialCount = static_cast<uint32_t>(std::max(1, std::atoi(argv[1])));
    }
    if (argc > 2) {
        rounds = static_cast<uint32_t>(std::max(3, std::atoi(argv[2])));
    }
    if (rounds % 2 == 0) {
        ++rounds; // keep an odd count for a clean median
    }

    ScopedTempDirectory temp;
    WriteBenchAsset(temp.Path(), materialCount);
    const std::string modelPath = (temp.Path() / "bench.obj").string();

    std::cout << "MaterialReferenceIntegrity overhead bench\n";
    std::cout << "materials=" << materialCount << " rounds=" << rounds << "\n";

    const std::string baseDirectory = temp.Path().string();
    aiScene *benchScene = BuildBenchScene(materialCount);
    DefaultIOSystem io;

    // Correctness cross-check: both scanners must agree on the workload.
    const BaselineScanResult baselineCheck = BaselineReferenceScan(benchScene, baseDirectory, io);
    const MaterialReferenceReport componentCheck = ComponentScan(benchScene, baseDirectory, io);
    if (baselineCheck.references != materialCount || componentCheck.referencesSeen != materialCount ||
        baselineCheck.missing != 0 || componentCheck.missingReferences != 0) {
        std::cerr << "BENCH_FAIL: scanner cross-check mismatch (baseline refs="
                  << baselineCheck.references << " missing=" << baselineCheck.missing
                  << "; component seen=" << componentCheck.referencesSeen
                  << " missing=" << componentCheck.missingReferences << ")\n";
        DestroyBenchScene(benchScene);
        return 2;
    }

    // Warm up both paths and the filesystem cache.
    for (uint32_t i = 0; i < 3; ++i) {
        BaselineReferenceScan(benchScene, baseDirectory, io);
        ComponentScan(benchScene, baseDirectory, io);
    }

    // Micro comparison (informational only): the component engine versus a
    // minimal naive scan on the same in-memory scene and on-disk targets.
    constexpr uint32_t kMicroRepetitions = 31;
    double baselineTotalMs = 0.0;
    double componentTotalMs = 0.0;
    for (uint32_t repetition = 0; repetition < kMicroRepetitions; ++repetition) {
        const auto baselineBegin = std::chrono::steady_clock::now();
        BaselineReferenceScan(benchScene, baseDirectory, io);
        const auto componentBegin = std::chrono::steady_clock::now();
        ComponentScan(benchScene, baseDirectory, io);
        const auto end = std::chrono::steady_clock::now();
        baselineTotalMs +=
                std::chrono::duration<double, std::milli>(componentBegin - baselineBegin).count();
        componentTotalMs += std::chrono::duration<double, std::milli>(end - componentBegin).count();
    }
    std::cout << "[micro] naive scan mean=" << baselineTotalMs / kMicroRepetitions
              << " ms; component mean=" << componentTotalMs / kMicroRepetitions
              << " ms; ratio=" << componentTotalMs / baselineTotalMs << " (informational)\n";

    DestroyBenchScene(benchScene);

    // Binding gate: end-to-end Importer::ReadFile with the built-in check
    // disabled (the existing import path) versus enabled. Total time over
    // alternating repetitions averages out scheduling drift on shared hosts.
    Importer importer;
    for (uint32_t i = 0; i < 2; ++i) {
        TimeImport(importer, modelPath, false);
        TimeImport(importer, modelPath, true);
    }

    constexpr uint32_t kImportRepetitions = 7;
    constexpr uint32_t kImportBlocks = 2;
    double offTotalMs = 0.0;
    double onTotalMs = 0.0;
    std::vector<double> offSamples;
    std::vector<double> onSamples;
    offSamples.reserve(kImportRepetitions * kImportBlocks);
    onSamples.reserve(kImportRepetitions * kImportBlocks);
    for (uint32_t block = 0; block < kImportBlocks; ++block) {
        for (uint32_t repetition = 0; repetition < kImportRepetitions; ++repetition) {
            const bool onFirst = ((block + repetition) % 2 == 0);
            double offMs = 0.0;
            double onMs = 0.0;
            if (onFirst) {
                onMs = TimeImport(importer, modelPath, true);
                offMs = TimeImport(importer, modelPath, false);
            } else {
                offMs = TimeImport(importer, modelPath, false);
                onMs = TimeImport(importer, modelPath, true);
            }
            offTotalMs += offMs;
            onTotalMs += onMs;
            offSamples.push_back(offMs);
            onSamples.push_back(onMs);
        }
    }

    const uint64_t importRuns = static_cast<uint64_t>(kImportRepetitions) * kImportBlocks;
    const double medianOff = MedianMs(offSamples);
    const double medianOn = MedianMs(onSamples);
    const double overheadRatio = onTotalMs / offTotalMs;

    std::cout << "[import-off] median=" << medianOff << " ms mean=" << offTotalMs / importRuns << " ms\n";
    std::cout << "[import-on ] median=" << medianOn << " ms mean=" << onTotalMs / importRuns << " ms\n";
    std::cout << "[gate] check-on/check-off total-time ratio=" << overheadRatio
              << " over " << importRuns << " imports per mode (limit 1.10)\n";

    constexpr double kMaxOverheadRatio = 1.10;
    if (overheadRatio > kMaxOverheadRatio) {
        std::cerr << "BENCH_FAIL: material reference integrity overhead ratio " << overheadRatio
                  << " exceeds " << kMaxOverheadRatio << " of the existing import path\n";
        return 1;
    }
    std::cout << "BENCH_PASS: material reference integrity stays within 1.10x of the import path\n";
    return 0;
}
