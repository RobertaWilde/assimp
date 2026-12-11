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
  contributors may be used to endorse or promote products derived from
  this software without specific prior written permission.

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

#include <assimp/HotReloadManager.h>
#include <assimp/anim.h>
#include <assimp/material.h>
#include <assimp/scene.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

using namespace Assimp;

namespace {

std::string MakeUniqueSuffix() {
    static std::atomic<uint64_t> counter{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::to_string(now) + "-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

class TempDirectory {
public:
    TempDirectory() :
            m_path(fs::temp_directory_path() / ("assimp-hot-reload-" + MakeUniqueSuffix())) {
        std::error_code ec;
        fs::create_directories(m_path, ec);
    }

    ~TempDirectory() {
        std::error_code ec;
        fs::remove_all(m_path, ec);
    }

    const fs::path &Path() const {
        return m_path;
    }

private:
    fs::path m_path;
};

void WriteText(const fs::path &path, const std::string &text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(output.good()) << path;
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    output.close();
    ASSERT_TRUE(output.good()) << path;
}

std::string ReadText(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::string();
    }
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

size_t CountDirectoryEntries(const fs::path &directory) {
    std::error_code ec;
    size_t count = 0;
    if (!fs::is_directory(directory, ec)) {
        return 0;
    }
    for (fs::directory_iterator iterator(directory, ec), end; !ec && iterator != end; iterator.increment(ec)) {
        ++count;
    }
    return count;
}

const aiMaterial *FindMaterialWithTexture(const aiScene *scene, aiTextureType type) {
    if (scene == nullptr || scene->mMaterials == nullptr) {
        return nullptr;
    }
    for (uint32_t materialIndex = 0; materialIndex < scene->mNumMaterials; ++materialIndex) {
        const aiMaterial *material = scene->mMaterials[materialIndex];
        if (material != nullptr && material->GetTextureCount(type) > 0) {
            return material;
        }
    }
    return nullptr;
}

struct ReloadFixture {
    explicit ReloadFixture(const fs::path &root) :
            tempRoot(root),
            baseline(root / "baseline"),
            storage(root / "storage") {
        WriteText(baseline / "model.obj",
                "mtllib model.mtl\n"
                "v 0 0 0\n"
                "v 1 0 0\n"
                "v 0 1 0\n"
                "f 1 2 3\n");
        WriteText(baseline / "model.mtl",
                "newmtl material\n"
                "Kd 1 1 1\n"
                "map_Kd texture.png\n");
        WriteText(baseline / "texture.png", "texture-v0");
        WriteText(baseline / "clips" / "walk.anim", "anim-v0");
        WriteText(baseline / "shared.txt", "shared-v0");
    }

    HotReloadOptions Options() const {
        HotReloadOptions options;
        options.storageDirectory = storage.string();
        options.baselineDirectory = baseline.string();
        return options;
    }

    fs::path tempRoot;
    fs::path baseline;
    fs::path storage;
};

} // namespace

TEST(utHotReloadManager, OldAndNewScenesResolveTheirOwnResources) {
    TempDirectory temporary;
    ReloadFixture fixture(temporary.Path());

    HotReloadManager manager(fixture.Options());
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    const HotReloadSnapshotPtr oldSnapshot = manager.AcquireSnapshot();
    ASSERT_NE(oldSnapshot, nullptr);
    EXPECT_EQ(oldSnapshot->GetGeneration(), 0u);
    EXPECT_EQ(oldSnapshot->GetVersionTag(), "baseline");
    EXPECT_EQ(ReadText(fs::path(oldSnapshot->Resolve("texture.png"))), "texture-v0");
    EXPECT_EQ(ReadText(fs::path(oldSnapshot->Resolve("clips/walk.anim"))), "anim-v0");

    std::unique_ptr<HotReloadScene> oldScene = manager.LoadScene("model.obj", 0, &error);
    ASSERT_NE(oldScene, nullptr) << error;
    ASSERT_NE(oldScene->GetScene(), nullptr);
    const aiMaterial *oldMaterial = FindMaterialWithTexture(oldScene->GetScene(), aiTextureType_DIFFUSE);
    ASSERT_NE(oldMaterial, nullptr);
    const std::string oldTexture = oldScene->ResolveMaterialTexture(*oldMaterial, aiTextureType_DIFFUSE, 0);
    ASSERT_FALSE(oldTexture.empty());
    EXPECT_EQ(ReadText(fs::path(oldTexture)), "texture-v0");

    const fs::path update = temporary.Path() / "update-v2";
    WriteText(update / "model.mtl",
            "newmtl material\n"
            "Kd 1 1 1\n"
            "map_Kd texture-v2.png\n");
    WriteText(update / "texture-v2.png", "texture-v2");
    WriteText(update / "clips" / "walk.anim", "anim-v2");
    ASSERT_TRUE(manager.ApplyUpdateFromDirectory(update.string(), "v2", &error)) << error;

    const HotReloadSnapshotPtr newSnapshot = manager.AcquireSnapshot();
    ASSERT_NE(newSnapshot, nullptr);
    EXPECT_EQ(newSnapshot->GetGeneration(), 1u);
    EXPECT_EQ(newSnapshot->GetVersionTag(), "v2");
    EXPECT_EQ(ReadText(fs::path(newSnapshot->Resolve("texture.png"))), "texture-v0");
    EXPECT_EQ(ReadText(fs::path(newSnapshot->Resolve("texture-v2.png"))), "texture-v2");
    EXPECT_EQ(ReadText(fs::path(newSnapshot->Resolve("clips/walk.anim"))), "anim-v2");
    EXPECT_EQ(ReadText(fs::path(newSnapshot->Resolve("shared.txt"))), "shared-v0");
    EXPECT_EQ(ReadText(fs::path(newSnapshot->Resolve("model.obj"))),
            ReadText(fixture.baseline / "model.obj"));

    std::unique_ptr<HotReloadScene> newScene = manager.LoadScene("model.obj", 0, &error);
    ASSERT_NE(newScene, nullptr) << error;
    const aiMaterial *newMaterial = FindMaterialWithTexture(newScene->GetScene(), aiTextureType_DIFFUSE);
    ASSERT_NE(newMaterial, nullptr);
    const std::string newTexture = newScene->ResolveMaterialTexture(
            *newMaterial, aiTextureType_DIFFUSE, 0);
    ASSERT_FALSE(newTexture.empty());
    EXPECT_EQ(ReadText(fs::path(newTexture)), "texture-v2");

    EXPECT_EQ(oldScene->GetSnapshot()->GetGeneration(), 0u);
    EXPECT_EQ(oldScene->ResolveMaterialTexture(*oldMaterial, aiTextureType_DIFFUSE, 0), oldTexture);
    EXPECT_EQ(ReadText(fs::path(oldTexture)), "texture-v0");
    EXPECT_EQ(ReadText(fs::path(newSnapshot->Resolve("texture-v2.png"))), "texture-v2");
}

TEST(utHotReloadManager, RollbackRestoresPreviousSnapshotWhilePinnedSceneSurvives) {
    TempDirectory temporary;
    ReloadFixture fixture(temporary.Path());

    HotReloadManager manager(fixture.Options());
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    const fs::path update = temporary.Path() / "update-v1";
    WriteText(update / "model.mtl",
            "newmtl material\n"
            "Kd 1 1 1\n"
            "map_Kd texture-v1.png\n");
    WriteText(update / "texture-v1.png", "texture-v1");
    ASSERT_TRUE(manager.ApplyUpdateFromDirectory(update.string(), "v1", &error)) << error;

    std::unique_ptr<HotReloadScene> pinned = manager.LoadScene("model.obj", 0, &error);
    ASSERT_NE(pinned, nullptr) << error;
    const aiMaterial *pinnedMaterial = FindMaterialWithTexture(pinned->GetScene(), aiTextureType_DIFFUSE);
    ASSERT_NE(pinnedMaterial, nullptr);
    const std::string pinnedTexture = pinned->ResolveMaterialTexture(
            *pinnedMaterial, aiTextureType_DIFFUSE, 0);
    ASSERT_FALSE(pinnedTexture.empty());
    EXPECT_EQ(ReadText(fs::path(pinnedTexture)), "texture-v1");

    ASSERT_TRUE(manager.Rollback(&error)) << error;
    EXPECT_EQ(manager.GetActiveGeneration(), 0u);
    EXPECT_EQ(manager.GetActiveVersionTag(), "baseline");
    EXPECT_FALSE(manager.CanRollback());

    const HotReloadSnapshotPtr baseline = manager.AcquireSnapshot();
    ASSERT_NE(baseline, nullptr);
    EXPECT_EQ(ReadText(fs::path(baseline->Resolve("texture.png"))), "texture-v0");

    EXPECT_EQ(pinned->GetSnapshot()->GetGeneration(), 1u);
    EXPECT_EQ(pinned->ResolveMaterialTexture(*pinnedMaterial, aiTextureType_DIFFUSE, 0), pinnedTexture);
    EXPECT_EQ(ReadText(fs::path(pinnedTexture)), "texture-v1");
}

TEST(utHotReloadManager, RejectedCommitKeepsOldVersionAndRemovesCandidate) {
    TempDirectory temporary;
    ReloadFixture fixture(temporary.Path());

    HotReloadOptions options = fixture.Options();
    options.validator = [](const HotReloadSnapshot &snapshot, std::string &reason) {
        if (snapshot.GetVersionTag() == "reject") {
            reason = "forced rejection";
            return false;
        }
        if (snapshot.GetVersionTag() == "throw") {
            throw std::runtime_error("validator exploded");
        }
        return true;
    };
    HotReloadManager manager(options);
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    const fs::path goodUpdate = temporary.Path() / "update-good";
    WriteText(goodUpdate / "texture.png", "texture-good");
    ASSERT_TRUE(manager.ApplyUpdateFromDirectory(goodUpdate.string(), "good", &error)) << error;
    ASSERT_EQ(manager.GetActiveGeneration(), 1u);

    const fs::path badUpdate = temporary.Path() / "update-bad";
    WriteText(badUpdate / "texture.png", "texture-bad");
    EXPECT_FALSE(manager.ApplyUpdateFromDirectory(badUpdate.string(), "reject", &error));
    EXPECT_EQ(error, "forced rejection");
    EXPECT_EQ(manager.GetActiveGeneration(), 1u);
    EXPECT_EQ(manager.GetActiveVersionTag(), "good");

    const HotReloadSnapshotPtr active = manager.AcquireSnapshot();
    ASSERT_NE(active, nullptr);
    EXPECT_EQ(ReadText(fs::path(active->Resolve("texture.png"))), "texture-good");
    EXPECT_EQ(CountDirectoryEntries(fixture.storage / "staging"), 0u);

    const HotReloadStatus status = manager.GetStatus();
    EXPECT_EQ(status.failedUpdates, 1u);
    EXPECT_LE(status.versionDirectories, 2u);

    const fs::path throwingUpdate = temporary.Path() / "update-throw";
    WriteText(throwingUpdate / "texture.png", "texture-throw");
    EXPECT_FALSE(manager.ApplyUpdateFromDirectory(throwingUpdate.string(), "throw", &error));
    EXPECT_EQ(error, "validator exploded");
    EXPECT_EQ(manager.GetActiveGeneration(), 1u);
    EXPECT_EQ(manager.GetActiveVersionTag(), "good");
    EXPECT_EQ(manager.GetStatus().failedUpdates, 2u);
    EXPECT_EQ(CountDirectoryEntries(fixture.storage / "staging"), 0u);
}

TEST(utHotReloadManager, RejectsPathTraversalAndDuplicateStaging) {
    TempDirectory temporary;
    HotReloadOptions options;
    options.storageDirectory = (temporary.Path() / "storage").string();
    HotReloadManager manager(options);
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    std::unique_ptr<HotReloadTransaction> transaction = manager.BeginUpdate("paths", &error);
    ASSERT_NE(transaction, nullptr) << error;

    EXPECT_FALSE(transaction->StageText("../escape.txt", "bad", &error));
    EXPECT_FALSE(transaction->StageText("/absolute.txt", "bad", &error));
    EXPECT_FALSE(transaction->StageText("dir/../../escape.txt", "bad", &error));
    EXPECT_TRUE(transaction->StageText("dir/./ok.txt", "ok", &error)) << error;
    EXPECT_FALSE(transaction->StageText("dir/ok.txt", "duplicate", &error));
    ASSERT_TRUE(transaction->Commit(&error)) << error;

    const HotReloadSnapshotPtr snapshot = manager.AcquireSnapshot();
    ASSERT_NE(snapshot, nullptr);
    EXPECT_TRUE(snapshot->Exists("dir/ok.txt"));
    EXPECT_TRUE(snapshot->Resolve("../dir/ok.txt").empty());
    EXPECT_TRUE(snapshot->Resolve("/absolute.txt").empty());
    EXPECT_EQ(ReadText(fs::path(snapshot->Resolve("dir/ok.txt"))), "ok");
}

TEST(utHotReloadManager, EnforcesStagingBudgets) {
    TempDirectory temporary;
    HotReloadOptions options;
    options.storageDirectory = (temporary.Path() / "storage").string();
    options.limits.maxResources = 2;
    options.limits.maxStagedBytes = 8;
    HotReloadManager manager(options);
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    std::unique_ptr<HotReloadTransaction> transaction = manager.BeginUpdate("budget", &error);
    ASSERT_NE(transaction, nullptr) << error;
    EXPECT_TRUE(transaction->Stage("one.txt", "1234", 4, &error)) << error;
    EXPECT_TRUE(transaction->Stage("two.txt", "5678", 4, &error)) << error;
    EXPECT_FALSE(transaction->Stage("three.txt", "9", 1, &error));
    EXPECT_NO_THROW(transaction->Abort());
}

TEST(utHotReloadManager, ConcurrentLoadsSeeConsistentSnapshotGenerations) {
    TempDirectory temporary;
    fs::path baseline = temporary.Path() / "baseline";
    WriteText(baseline / "version.txt", "gen-0");
    WriteText(baseline / "texture.txt", "tex-0");

    HotReloadOptions options;
    options.storageDirectory = (temporary.Path() / "storage").string();
    options.baselineDirectory = baseline.string();
    HotReloadManager manager(options);
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    std::atomic<bool> failed{false};
    std::mutex failureMutex;
    std::string firstFailure;
    auto fail = [&failed, &failureMutex, &firstFailure](const std::string &message) {
        bool expected = false;
        if (failed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            std::lock_guard<std::mutex> lock(failureMutex);
            firstFailure = message;
        }
    };

    std::vector<std::thread> readers;
    for (int readerIndex = 0; readerIndex < 4; ++readerIndex) {
        readers.emplace_back([&manager, &fail]() {
            for (int iteration = 0; iteration < 300; ++iteration) {
                const HotReloadSnapshotPtr snapshot = manager.AcquireSnapshot();
                if (snapshot == nullptr) {
                    fail("null snapshot");
                    return;
                }
                const std::string generation = std::to_string(snapshot->GetGeneration());
                std::string version;
                std::string texture;
                if (!snapshot->ReadText("version.txt", version) ||
                        !snapshot->ReadText("texture.txt", texture)) {
                    fail("unable to read snapshot resources");
                    return;
                }
                if (version != "gen-" + generation || texture != "tex-" + generation) {
                    fail("snapshot generation mixed resources: " + version + "/" + texture + " gen " + generation);
                    return;
                }
            }
        });
    }

    std::thread writer([&manager, &temporary, &fail, &error]() {
        for (int generation = 1; generation <= 10; ++generation) {
            const fs::path update = temporary.Path() / ("update-" + std::to_string(generation));
            WriteText(update / "version.txt", "gen-" + std::to_string(generation));
            WriteText(update / "texture.txt", "tex-" + std::to_string(generation));
            std::string updateError;
            if (!manager.ApplyUpdateFromDirectory(update.string(), "v" + std::to_string(generation), &updateError)) {
                fail("update failed: " + updateError);
                return;
            }
        }
    });

    for (std::thread &reader : readers) {
        reader.join();
    }
    writer.join();

    std::lock_guard<std::mutex> lock(failureMutex);
    EXPECT_FALSE(failed.load(std::memory_order_acquire)) << firstFailure;
    (void)error;
}

TEST(utHotReloadManager, ConcurrentDownloadsStageIntoOneTransaction) {
    TempDirectory temporary;
    HotReloadOptions options;
    options.storageDirectory = (temporary.Path() / "storage").string();
    HotReloadManager manager(options);
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    std::unique_ptr<HotReloadTransaction> transaction = manager.BeginUpdate("parallel-download", &error);
    ASSERT_NE(transaction, nullptr) << error;

    std::atomic<bool> failed{false};
    std::mutex failureMutex;
    std::string firstFailure;
    std::vector<std::thread> downloaders;
    for (int downloadIndex = 0; downloadIndex < 8; ++downloadIndex) {
        downloaders.emplace_back([transactionPtr = transaction.get(), downloadIndex, &failed, &failureMutex, &firstFailure]() {
            const std::string logicalPath = "downloads/part-" + std::to_string(downloadIndex) + ".bin";
            const std::string payload = "payload-" + std::to_string(downloadIndex);
            std::string stageError;
            if (!transactionPtr->StageText(logicalPath, payload, &stageError)) {
                bool expected = false;
                if (failed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                    std::lock_guard<std::mutex> lock(failureMutex);
                    firstFailure = stageError;
                }
            }
        });
    }
    for (std::thread &downloader : downloaders) {
        downloader.join();
    }

    std::lock_guard<std::mutex> lock(failureMutex);
    ASSERT_FALSE(failed.load(std::memory_order_acquire)) << firstFailure;
    EXPECT_EQ(transaction->GetStagedResourceCount(), 8u);
    ASSERT_TRUE(transaction->Commit(&error)) << error;

    const HotReloadSnapshotPtr snapshot = manager.AcquireSnapshot();
    ASSERT_NE(snapshot, nullptr);
    for (int downloadIndex = 0; downloadIndex < 8; ++downloadIndex) {
        const std::string logicalPath = "downloads/part-" + std::to_string(downloadIndex) + ".bin";
        std::string payload;
        ASSERT_TRUE(snapshot->ReadText(logicalPath, payload)) << logicalPath;
        EXPECT_EQ(payload, "payload-" + std::to_string(downloadIndex));
    }
}

TEST(utHotReloadManager, TenUpdatesKeepVersionRetentionBoundedAndClean) {
    TempDirectory temporary;
    fs::path baseline = temporary.Path() / "baseline";
    WriteText(baseline / "base.txt", "base");

    HotReloadOptions options;
    options.storageDirectory = (temporary.Path() / "storage").string();
    options.baselineDirectory = baseline.string();
    options.limits.rollbackDepth = 1;
    HotReloadManager manager(options);
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    for (int generation = 1; generation <= 10; ++generation) {
        const fs::path update = temporary.Path() / ("update-" + std::to_string(generation));
        WriteText(update / "version.txt", "gen-" + std::to_string(generation));
        ASSERT_TRUE(manager.ApplyUpdateFromDirectory(
                update.string(), "v" + std::to_string(generation), &error)) << error;

        const HotReloadSnapshotPtr snapshot = manager.AcquireSnapshot();
        ASSERT_NE(snapshot, nullptr);
        EXPECT_EQ(snapshot->GetGeneration(), static_cast<uint64_t>(generation));
        std::string version;
        ASSERT_TRUE(snapshot->ReadText("version.txt", version));
        EXPECT_EQ(version, "gen-" + std::to_string(generation));

        const HotReloadStatus status = manager.GetStatus();
        EXPECT_LE(status.versionDirectories, 2u);
        EXPECT_EQ(CountDirectoryEntries(fs::path(manager.GetStorageDirectory()) / "staging"), 0u);
    }

    EXPECT_TRUE(manager.CanRollback());
    const size_t dropped = manager.DropRollbackHistory();
    EXPECT_EQ(dropped, 1u);
    EXPECT_FALSE(manager.CanRollback());
    EXPECT_EQ(manager.GetStatus().versionDirectories, 1u);
    EXPECT_EQ(CountDirectoryEntries(fs::path(manager.GetStorageDirectory()) / "versions"), 1u);
}

TEST(utHotReloadManager, SceneReferenceReportFindsMaterialAndAnimationBreakage) {
    TempDirectory temporary;
    fs::path baseline = temporary.Path() / "baseline";
    WriteText(baseline / "texture.png", "texture");
    WriteText(baseline / "model.obj",
            "mtllib model.mtl\n"
            "v 0 0 0\n"
            "v 1 0 0\n"
            "v 0 1 0\n"
            "f 1 2 3\n");
    WriteText(baseline / "model.mtl",
            "newmtl material\n"
            "Kd 1 1 1\n"
            "map_Kd texture.png\n");

    HotReloadOptions options;
    options.storageDirectory = (temporary.Path() / "storage").string();
    options.baselineDirectory = baseline.string();
    HotReloadManager manager(options);
    std::string error;
    ASSERT_TRUE(manager.Initialize(&error)) << error;

    std::unique_ptr<HotReloadScene> loaded = manager.LoadScene("model.obj", 0, &error);
    ASSERT_NE(loaded, nullptr) << error;
    const HotReloadReferenceReport materialReport = loaded->GetSnapshot()->ValidateSceneReferences(*loaded->GetScene());
    EXPECT_TRUE(materialReport.IsValid());
    EXPECT_GT(materialReport.materialTextureReferences, 0u);

    aiScene animated;
    animated.mRootNode = new aiNode("Root");
    animated.mNumAnimations = 1;
    animated.mAnimations = new aiAnimation *[1];
    animated.mAnimations[0] = new aiAnimation;
    animated.mAnimations[0]->mNumChannels = 1;
    animated.mAnimations[0]->mChannels = new aiNodeAnim *[1];
    animated.mAnimations[0]->mChannels[0] = new aiNodeAnim;
    animated.mAnimations[0]->mChannels[0]->mNodeName.Set("Root");

    const HotReloadReferenceReport validReport = loaded->GetSnapshot()->ValidateSceneReferences(animated);
    EXPECT_EQ(validReport.animationNodeReferences, 1u);
    EXPECT_EQ(validReport.missingAnimationNodes, 0u);

    animated.mAnimations[0]->mChannels[0]->mNodeName.Set("MissingNode");
    const HotReloadReferenceReport brokenReport = loaded->GetSnapshot()->ValidateSceneReferences(animated);
    EXPECT_EQ(brokenReport.missingAnimationNodes, 1u);
    ASSERT_EQ(brokenReport.issues.size(), 1u);
    EXPECT_EQ(brokenReport.issues[0].kind, HotReloadReferenceKind::AnimationNode);
    EXPECT_FALSE(brokenReport.IsValid());
}
