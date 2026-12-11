/*
---------------------------------------------------------------------------
Open Asset Import Library (assimp)
---------------------------------------------------------------------------

Copyright (c) 2006-2026, assimp team

All rights reserved.

Redistribution and use of this software in source and binary forms,
with or without modification, are permitted provided that the following
conditions are met:

* Redistributions of source code must retain the above
  copyright notice, this list of conditions and the
  following disclaimer.

* Redistributions in binary form must reproduce the above
  copyright notice, this list of conditions and the
  following disclaimer in the documentation and/or other
  materials provided with the distribution.

* Neither the name of the assimp team, nor the names of its
  contributors may be used to endorse or promote products
  derived from this software without specific prior
  written permission of the assimp team.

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
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
---------------------------------------------------------------------------
*/

#include "UnitTestPCH.h"

#include "Common/Importer.h"

#include <assimp/ConcurrentAssetImport.h>
#include <assimp/DefaultIOSystem.h>
#include <assimp/DefaultLogger.hpp>
#include <assimp/postprocess.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace Assimp;

namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

std::uint64_t Fnv(const std::string &data) {
    std::uint64_t hash = kFnvOffset;
    for (const unsigned char c : data) {
        hash ^= c;
        hash *= kFnvPrime;
    }
    return hash;
}

std::string TextureContents(int index, std::size_t size) {
    std::ostringstream header;
    header << "TEX-" << std::setw(6) << std::setfill('0') << index << "-";
    std::string contents = header.str();
    const char fill = static_cast<char>('A' + (index % 26));
    while (contents.size() < size) {
        contents.push_back(fill);
    }
    return contents;
}

void WriteFile(const fs::path &path, const std::string &contents) {
    std::ofstream output(path, std::ios::out | std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
}

class SharedIOSystemProxy final : public IOSystem {
public:
    explicit SharedIOSystemProxy(std::shared_ptr<IOSystem> base) :
            mBase(std::move(base)) {
    }

    bool Exists(const char *path) const override {
        return mBase->Exists(path);
    }

    char getOsSeparator() const override {
        return mBase->getOsSeparator();
    }

    IOStream *Open(const char *path, const char *mode) override {
        return mBase->Open(path, mode);
    }

    void Close(IOStream *stream) override {
        mBase->Close(stream);
    }

    bool ComparePaths(const char *one, const char *two) const override {
        return mBase->ComparePaths(one, two);
    }

    bool PushDirectory(const std::string &path) override {
        return mBase->PushDirectory(path);
    }

    const std::string &CurrentDirectory() const override {
        return mBase->CurrentDirectory();
    }

    size_t StackSize() const override {
        return mBase->StackSize();
    }

    bool PopDirectory() override {
        return mBase->PopDirectory();
    }

    bool CreateDirectory(const std::string &path) override {
        return mBase->CreateDirectory(path);
    }

    bool ChangeDirectory(const std::string &path) override {
        return mBase->ChangeDirectory(path);
    }

    bool DeleteFile(const std::string &file) override {
        return mBase->DeleteFile(file);
    }

private:
    std::shared_ptr<IOSystem> mBase;
};

struct TestAsset {
    std::string id;
    std::string path;
    std::uint64_t textureHash = 0;
};

bool HasTextureWithHash(const aiScene &scene, std::uint64_t textureHash, std::string &error) {
    bool found = false;
    for (unsigned int m = 0; m < scene.mNumMaterials; ++m) {
        const aiMaterial *material = scene.mMaterials[m];
        if (material == nullptr) {
            continue;
        }
        for (unsigned int typeValue = aiTextureType_DIFFUSE;
                typeValue <= AI_TEXTURE_TYPE_MAX; ++typeValue) {
            const aiTextureType type = static_cast<aiTextureType>(typeValue);
            const unsigned int count = material->GetTextureCount(type);
            for (unsigned int slot = 0; slot < count; ++slot) {
                aiString reference;
                if (material->GetTexture(type, slot, &reference) != AI_SUCCESS) {
                    continue;
                }
                if (reference.C_Str()[0] != '*') {
                    error = "texture was not embedded: " + std::string(reference.C_Str());
                    return false;
                }
                const aiTexture *texture = scene.GetEmbeddedTexture(reference.C_Str());
                if (texture == nullptr || texture->pcData == nullptr) {
                    error = "embedded texture is missing";
                    return false;
                }
                const std::size_t bytes = texture->mHeight == 0
                        ? texture->mWidth
                        : static_cast<std::size_t>(texture->mWidth) * texture->mHeight * sizeof(aiTexel);
                const std::string contents(reinterpret_cast<const char *>(texture->pcData), bytes);
                if (Fnv(contents) == textureHash) {
                    found = true;
                }
            }
        }
    }
    if (!found) {
        error = "expected texture content was not found";
    }
    return found;
}

bool HasTextureWithHash(const ConcurrentAssetResult &result, std::uint64_t textureHash,
        std::string &error) {
    if (!result.Succeeded()) {
        error = result.error.empty() ? "asset did not succeed" : result.error;
        return false;
    }
    for (const AssetTextureBinding &binding : result.textures) {
        if (binding.type == aiTextureType_DIFFUSE && binding.slot == 0 &&
                binding.valid && binding.contentDigest == textureHash) {
            return true;
        }
    }
    error = "material did not bind the expected texture";
    return false;
}

} // namespace

class ConcurrentAssetImportTest : public ::testing::Test {
protected:
    void SetUp() override {
        mSavedLogger = DefaultLogger::get();
        DefaultLogger::set(nullptr);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        mRoot = fs::temp_directory_path() /
                ("assimp-concurrent-asset-" + std::to_string(stamp));
        fs::create_directories(mRoot);
    }

    void TearDown() override {
        std::error_code error;
        fs::remove_all(mRoot, error);
        DefaultLogger::set(mSavedLogger);
    }

    TestAsset MakeAsset(int index, std::size_t textureSize = 128, int gridSize = 1) {
        const fs::path directory = mRoot / ("asset_" + std::to_string(index));
        fs::create_directories(directory);

        const std::string texture = TextureContents(index, textureSize);
        const std::string textureName = "tex_" + std::to_string(index) + ".png";
        WriteFile(directory / textureName, texture);

        std::ostringstream mtl;
        mtl << "newmtl mat_" << index << "\n"
            << "Ka 1 1 1\n"
            << "Kd 1 1 1\n"
            << "Ks 0 0 0\n"
            << "d 1\n"
            << "illum 2\n"
            << "map_Kd " << textureName << "\n";
        WriteFile(directory / "mesh.mtl", mtl.str());

        std::ostringstream obj;
        obj << "mtllib mesh.mtl\n"
            << "o mesh\n";
        if (gridSize <= 1) {
            obj << "v 0 0 0\n"
                << "v 1 0 0\n"
                << "v 0 1 0\n"
                << "vt 0 0\n"
                << "vt 1 0\n"
                << "vt 0 1\n"
                << "vn 0 0 1\n"
                << "usemtl mat_" << index << "\n"
                << "f 1/1/1 2/2/1 3/3/1\n";
        } else {
            const int width = gridSize;
            for (int y = 0; y <= width; ++y) {
                for (int x = 0; x <= width; ++x) {
                    obj << "v " << x << " " << y << " 0\n";
                }
            }
            for (int i = 0; i <= width * width; ++i) {
                obj << "vt 0 0\n";
            }
            obj << "vn 0 0 1\n"
                << "usemtl mat_" << index << "\n";
            for (int y = 0; y < width; ++y) {
                for (int x = 0; x < width; ++x) {
                    const int a = y * (width + 1) + x + 1;
                    const int b = a + 1;
                    const int c = a + width + 1;
                    const int d = c + 1;
                    obj << "f " << a << "/" << a << "/1 "
                        << b << "/" << b << "/1 "
                        << d << "/" << d << "/1 "
                        << c << "/" << c << "/1\n";
                }
            }
        }
        const fs::path model = directory / "model.obj";
        WriteFile(model, obj.str());

        TestAsset asset;
        asset.id = "asset_" + std::to_string(index);
        asset.path = model.string();
        asset.textureHash = Fnv(texture);
        return asset;
    }

    std::vector<TestAsset> MakeAssets(int count, std::size_t textureSize = 128,
            int gridSize = 1) {
        std::vector<TestAsset> assets;
        assets.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) {
            assets.push_back(MakeAsset(i, textureSize, gridSize));
        }
        return assets;
    }

    fs::path mRoot;
    Logger *mSavedLogger = nullptr;
};

TEST_F(ConcurrentAssetImportTest, sharedBackendKeepsConcurrentTextureBindingsCorrect) {
    const std::vector<TestAsset> assets = MakeAssets(160);
    const auto sharedIO = std::make_shared<DefaultIOSystem>();

    for (int round = 0; round < 6; ++round) {
        ConcurrentAssetOptions options;
        options.workerThreads = 16;
        options.maxAssetBytes = 2u * 1024u * 1024u;
        options.maxInFlightBytes = 64u * 1024u * 1024u;
        options.sharedIOSystem = sharedIO;

        ConcurrentAssetImporter importer(options);
        std::vector<ConcurrentAssetRequest> requests;
        requests.reserve(assets.size());
        for (const TestAsset &asset : assets) {
            ConcurrentAssetRequest request;
            request.assetId = asset.id;
            request.path = asset.path;
            requests.push_back(request);
        }

        const ConcurrentAssetReport report = importer.Run(requests);
        ASSERT_TRUE(report.completed);
        ASSERT_EQ(report.imported, assets.size());
        ASSERT_EQ(report.textureMismatches, 0u);
        for (std::size_t i = 0; i < assets.size(); ++i) {
            std::string error;
            ASSERT_TRUE(HasTextureWithHash(report.results[i], assets[i].textureHash, error))
                    << "round " << round << " asset " << i << ": " << error;
            ASSERT_TRUE(report.results[i].sceneRetained);
            ASSERT_NE(report.results[i].scene, nullptr);
            ASSERT_TRUE(HasTextureWithHash(*report.results[i].scene,
                    assets[i].textureHash, error))
                    << "round " << round << " asset " << i << ": " << error;
        }
    }
}

TEST_F(ConcurrentAssetImportTest, extractedTexturesAreContentAddressedAndNeverOverwritten) {
    const std::vector<TestAsset> assets = MakeAssets(32);
    const fs::path output = mRoot / "extracted";

    ConcurrentAssetOptions options;
    options.workerThreads = 8;
    options.maxAssetBytes = 2u * 1024u * 1024u;
    options.maxInFlightBytes = 32u * 1024u * 1024u;
    options.retainScenes = false;
    options.extractTextures = true;
    options.textureOutputDirectory = output.string();
    options.sharedIOSystem = std::make_shared<DefaultIOSystem>();

    ConcurrentAssetImporter importer(options);
    std::vector<ConcurrentAssetRequest> requests;
    for (const TestAsset &asset : assets) {
        ConcurrentAssetRequest request;
        request.assetId = asset.id;
        request.path = asset.path;
        requests.push_back(request);
    }

    const ConcurrentAssetReport report = importer.Run(requests);
    ASSERT_EQ(report.imported, assets.size());
    for (std::size_t i = 0; i < assets.size(); ++i) {
        ASSERT_EQ(report.results[i].textures.size(), 1u);
        const AssetTextureBinding &binding = report.results[i].textures.front();
        ASSERT_TRUE(binding.valid);
        ASSERT_FALSE(binding.exportedPath.empty());
        ASSERT_EQ(fs::path(binding.exportedPath).parent_path().filename().string(),
                assets[i].id);

        std::ifstream input(binding.exportedPath, std::ios::in | std::ios::binary);
        ASSERT_TRUE(input.is_open());
        const std::string contents((std::istreambuf_iterator<char>(input)),
                std::istreambuf_iterator<char>());
        EXPECT_EQ(Fnv(contents), assets[i].textureHash);
    }
}

TEST_F(ConcurrentAssetImportTest, batchLoaderAndConcurrentImporterCanShareABackend) {
    const std::vector<TestAsset> assets = MakeAssets(64);
    const auto sharedIO = std::make_shared<DefaultIOSystem>();
    std::atomic<bool> batchOk{ true };

    std::thread batchThread([&]() {
        SharedIOSystemProxy proxy(sharedIO);
        BatchLoader loader(&proxy);
        std::vector<unsigned int> ids;
        for (std::size_t i = 0; i < 32; ++i) {
            ids.push_back(loader.AddLoadRequest(assets[i].path, aiProcess_EmbedTextures));
        }
        loader.LoadAll();
        for (std::size_t i = 0; i < ids.size(); ++i) {
            std::unique_ptr<aiScene> scene(loader.GetImport(ids[i]));
            std::string error;
            if (!scene || !HasTextureWithHash(*scene, assets[i].textureHash, error)) {
                batchOk.store(false, std::memory_order_relaxed);
            }
        }
    });

    ConcurrentAssetOptions options;
    options.workerThreads = 8;
    options.maxAssetBytes = 2u * 1024u * 1024u;
    options.maxInFlightBytes = 32u * 1024u * 1024u;
    options.retainScenes = false;
    options.sharedIOSystem = sharedIO;
    ConcurrentAssetImporter importer(options);

    std::vector<ConcurrentAssetRequest> requests;
    for (std::size_t i = 32; i < assets.size(); ++i) {
        ConcurrentAssetRequest request;
        request.assetId = assets[i].id;
        request.path = assets[i].path;
        requests.push_back(request);
    }
    const ConcurrentAssetReport report = importer.Run(requests);
    batchThread.join();

    ASSERT_TRUE(batchOk.load(std::memory_order_relaxed));
    ASSERT_EQ(report.imported, requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i) {
        std::string error;
        ASSERT_TRUE(HasTextureWithHash(report.results[i], assets[i + 32].textureHash, error))
                << error;
    }
}

TEST_F(ConcurrentAssetImportTest, memoryBudgetIsAHardBound) {
    const std::vector<TestAsset> assets = MakeAssets(64, 256u * 1024u);
    const std::size_t maxInFlight = 2u * 1024u * 1024u;
    const std::size_t maxRetained = 1u * 1024u * 1024u;

    ConcurrentAssetOptions options;
    options.workerThreads = 8;
    options.maxAssetBytes = 1u * 1024u * 1024u;
    options.maxInFlightBytes = maxInFlight;
    options.maxRetainedBytes = maxRetained;
    options.retainScenes = true;
    options.sharedIOSystem = std::make_shared<DefaultIOSystem>();

    ConcurrentAssetImporter importer(options);
    std::vector<ConcurrentAssetRequest> requests;
    for (const TestAsset &asset : assets) {
        ConcurrentAssetRequest request;
        request.assetId = asset.id;
        request.path = asset.path;
        requests.push_back(request);
    }
    const ConcurrentAssetReport report = importer.Run(requests);

    ASSERT_EQ(report.imported, assets.size());
    EXPECT_LE(report.peakInFlightBytes, maxInFlight);
    EXPECT_LE(report.peakRetainedBytes, maxRetained);
    EXPECT_LE(report.peakResidentBytes, maxInFlight + maxRetained);

    std::size_t retained = 0;
    std::size_t released = 0;
    for (const ConcurrentAssetResult &result : report.results) {
        if (result.sceneRetained) {
            ++retained;
            EXPECT_NE(result.scene, nullptr);
        } else {
            ++released;
            EXPECT_EQ(result.scene, nullptr);
        }
    }
    EXPECT_GT(retained, 0u);
    EXPECT_GT(released, 0u);
}

TEST_F(ConcurrentAssetImportTest, canceledRunResumesWithoutReimportingCompletedAssets) {
    const std::vector<TestAsset> assets = MakeAssets(64);
    const fs::path checkpoint = mRoot / "checkpoint";

    std::atomic<bool> cancelEnabled{ true };
    std::atomic<bool> cancelNow{ false };
    std::atomic<int> completed{ 0 };

    ConcurrentAssetOptions options;
    options.workerThreads = 4;
    options.maxAssetBytes = 1u * 1024u * 1024u;
    options.maxInFlightBytes = 8u * 1024u * 1024u;
    options.retainScenes = false;
    options.checkpointDirectory = checkpoint.string();
    options.sharedIOSystem = std::make_shared<DefaultIOSystem>();
    options.shouldCancel = [&]() { return cancelNow.load(); };
    options.onResult = [&](const ConcurrentAssetResult &) {
        if (cancelEnabled.load() && completed.fetch_add(1) + 1 >= 13) {
            cancelNow.store(true);
        }
    };

    ConcurrentAssetImporter importer(options);
    std::vector<ConcurrentAssetRequest> requests;
    for (const TestAsset &asset : assets) {
        ConcurrentAssetRequest request;
        request.assetId = asset.id;
        request.path = asset.path;
        requests.push_back(request);
    }

    const ConcurrentAssetReport first = importer.Run(requests);
    ASSERT_TRUE(first.canceled);
    ASSERT_GT(first.imported, 0u);
    ASSERT_GT(first.canceledCount, 0u);

    std::map<std::string, std::uint64_t> completedDigests;
    for (const ConcurrentAssetResult &result : first.results) {
        if (result.status == ConcurrentAssetStatus::Imported) {
            completedDigests[result.assetId] = result.textureDigest;
        }
    }

    cancelEnabled.store(false);
    cancelNow.store(false);
    const ConcurrentAssetReport second = importer.Run(requests);
    ASSERT_TRUE(second.completed);
    ASSERT_GE(second.skipped, first.imported);
    ASSERT_EQ(second.imported + second.skipped, assets.size());

    for (std::size_t i = 0; i < assets.size(); ++i) {
        const ConcurrentAssetResult &result = second.results[i];
        ASSERT_TRUE(result.Succeeded()) << result.error;
        if (result.status == ConcurrentAssetStatus::Skipped) {
            const auto it = completedDigests.find(result.assetId);
            ASSERT_NE(it, completedDigests.end());
            EXPECT_EQ(result.textureDigest, it->second);
        } else {
            std::string error;
            EXPECT_TRUE(HasTextureWithHash(result, assets[i].textureHash, error)) << error;
        }
    }
}

TEST_F(ConcurrentAssetImportTest, interruptedRunningRecordIsRecovered) {
    const TestAsset asset = MakeAsset(0);
    const fs::path checkpoint = mRoot / "interrupted";
    fs::create_directories(checkpoint);
    {
        std::ofstream journal(checkpoint / "concurrent-import.journal",
                std::ios::out | std::ios::app | std::ios::binary);
        journal << asset.id << "\tdeadbeefdeadbeef\t1\t1\t0000000000000000\t0\tinterrupted\n";
    }

    ConcurrentAssetOptions options;
    options.workerThreads = 2;
    options.retainScenes = false;
    options.checkpointDirectory = checkpoint.string();
    options.sharedIOSystem = std::make_shared<DefaultIOSystem>();

    ConcurrentAssetImporter importer(options);
    ConcurrentAssetRequest request;
    request.assetId = asset.id;
    request.path = asset.path;
    const ConcurrentAssetReport report = importer.Run({ request });

    EXPECT_EQ(report.recovered, 1u);
    ASSERT_EQ(report.imported, 1u);
    ASSERT_TRUE(report.results[0].Succeeded());
    std::string error;
    EXPECT_TRUE(HasTextureWithHash(report.results[0], asset.textureHash, error)) << error;
}

TEST_F(ConcurrentAssetImportTest, missingTextureIsRejectedInsteadOfMappedToAnotherAsset) {
    const TestAsset asset = MakeAsset(0);
    const fs::path material = fs::path(asset.path).parent_path() / "mesh.mtl";
    WriteFile(material, "newmtl mat_0\nKd 1 1 1\nmap_Kd missing.png\n");

    ConcurrentAssetOptions options;
    options.workerThreads = 2;
    options.retainScenes = false;
    options.sharedIOSystem = std::make_shared<DefaultIOSystem>();

    ConcurrentAssetImporter importer(options);
    ConcurrentAssetRequest request;
    request.assetId = asset.id;
    request.path = asset.path;
    const ConcurrentAssetReport report = importer.Run({ request });

    ASSERT_EQ(report.rejected, 1u);
    ASSERT_EQ(report.imported, 0u);
    EXPECT_TRUE(report.results[0].textureMismatch);
    EXPECT_FALSE(report.results[0].error.empty());
}

TEST_F(ConcurrentAssetImportTest, assetDirectoryWinsOverAWorkingDirectoryDecoy) {
    const TestAsset asset = MakeAsset(0);
    const std::string decoyName = "assimp-decoy-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".png";
    const fs::path decoy = fs::current_path() / decoyName;
    WriteFile(decoy, "WRONG-TEXTURE");

    const fs::path assetDirectory = fs::path(asset.path).parent_path();
    WriteFile(assetDirectory / decoyName, TextureContents(0, 128));
    WriteFile(assetDirectory / "mesh.mtl",
            "newmtl mat_0\nKd 1 1 1\nmap_Kd " + decoyName + "\n");

    ConcurrentAssetOptions options;
    options.workerThreads = 2;
    options.retainScenes = false;
    options.sharedIOSystem = std::make_shared<DefaultIOSystem>();
    ConcurrentAssetImporter importer(options);
    ConcurrentAssetRequest request;
    request.assetId = asset.id;
    request.path = asset.path;
    const ConcurrentAssetReport report = importer.Run({ request });

    std::error_code error;
    fs::remove(decoy, error);

    ASSERT_EQ(report.imported, 1u) << report.results[0].error;
    std::string checkError;
    EXPECT_TRUE(HasTextureWithHash(report.results[0], asset.textureHash, checkError))
            << checkError;
}

TEST_F(ConcurrentAssetImportTest, extractionRequiresAnOutputDirectory) {
    const TestAsset asset = MakeAsset(0);
    ConcurrentAssetOptions options;
    options.workerThreads = 1;
    options.extractTextures = true;
    options.textureOutputDirectory.clear();

    ConcurrentAssetImporter importer(options);
    ConcurrentAssetRequest request;
    request.assetId = asset.id;
    request.path = asset.path;
    const ConcurrentAssetReport report = importer.Run({ request });

    EXPECT_TRUE(report.completed);
    EXPECT_EQ(report.invalidRequests, 1u);
    EXPECT_EQ(report.imported, 0u);
    EXPECT_FALSE(report.results[0].error.empty());
}

TEST_F(ConcurrentAssetImportTest, tenThousandAssetsHaveNoMismatchedTextures) {
    constexpr int assetCount = 10000;
    const std::vector<TestAsset> assets = MakeAssets(assetCount, 64);

    ConcurrentAssetOptions options;
    options.workerThreads = 16;
    options.maxAssetBytes = 1u * 1024u * 1024u;
    options.maxInFlightBytes = 64u * 1024u * 1024u;
    options.retainScenes = false;
    options.sharedIOSystem = std::make_shared<DefaultIOSystem>();

    ConcurrentAssetImporter importer(options);
    std::vector<ConcurrentAssetRequest> requests;
    requests.reserve(assets.size());
    for (const TestAsset &asset : assets) {
        ConcurrentAssetRequest request;
        request.assetId = asset.id;
        request.path = asset.path;
        requests.push_back(request);
    }

    const ConcurrentAssetReport report = importer.Run(requests);
    ASSERT_EQ(report.imported, static_cast<std::size_t>(assetCount));
    ASSERT_EQ(report.textureMismatches, 0u);
    ASSERT_EQ(report.rejected, 0u);
    for (std::size_t i = 0; i < assets.size(); ++i) {
        std::string error;
        ASSERT_TRUE(HasTextureWithHash(report.results[i], assets[i].textureHash, error))
                << "asset " << i << ": " << error;
    }
}

TEST_F(ConcurrentAssetImportTest, concurrentThroughputMeetsNinetyPercentOfBaseline) {
    const unsigned int hardware = std::thread::hardware_concurrency();
    if (hardware < 2) {
        GTEST_SKIP() << "throughput comparison needs at least two hardware threads";
    }
    const unsigned int workers = std::max(2u, std::min(8u, hardware));
    const std::vector<TestAsset> assets = MakeAssets(64, 128, 120);
    const auto sharedIO = std::make_shared<DefaultIOSystem>();

    auto run = [&](unsigned int workers) {
        ConcurrentAssetOptions options;
        options.workerThreads = workers;
        options.maxAssetBytes = 32u * 1024u * 1024u;
        options.maxInFlightBytes = 512u * 1024u * 1024u;
        options.retainScenes = false;
        options.sharedIOSystem = sharedIO;
        ConcurrentAssetImporter importer(options);
        std::vector<ConcurrentAssetRequest> requests;
        requests.reserve(assets.size());
        for (const TestAsset &asset : assets) {
            ConcurrentAssetRequest request;
            request.assetId = asset.id;
            request.path = asset.path;
            requests.push_back(request);
        }
        return importer.Run(requests).assetsPerSecond;
    };

    const double baselineA = run(1);
    const double baselineB = run(1);
    const double concurrentA = run(workers);
    const double concurrentB = run(workers);
    const double baseline = std::max(baselineA, baselineB);
    const double concurrent = std::max(concurrentA, concurrentB);

    std::cout << "baseline assets/s: " << baseline
              << ", concurrent assets/s: " << concurrent << std::endl;
    EXPECT_GE(concurrent, baseline * 0.9);
}
