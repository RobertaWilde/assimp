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

#include <assimp/IOSystem.hpp>
#include <assimp/MemoryIOWrapper.h>
#include <assimp/SafeBatchImport.h>
#include <assimp/material.h>
#include <assimp/scene.h>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Assimp;

namespace {

namespace fs = std::filesystem;

constexpr char kValidObj[] =
        "o triangle\n"
        "v 0 0 0\n"
        "v 1 0 0\n"
        "v 0 1 0\n"
        "f 1 2 3\n";

constexpr char kInvalidObj[] =
        "o broken\n"
        "v 0 0 0\n"
        "f 1 99 100\n";

void writeFile(const fs::path &path, const std::string &contents) {
    std::ofstream output(path, std::ios::binary);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
}

class TestIOSystemBase : public IOSystem {
public:
    bool Exists(const char *) const override {
        return true;
    }

    char getOsSeparator() const override {
        return '/';
    }

    void Close(IOStream *stream) override {
        delete stream;
    }
};

class CrashIOSystem final : public TestIOSystemBase {
public:
    IOStream *Open(const char *path, const char *) override {
        const std::string name(path);
        if (name.find("crash") != std::string::npos) {
            std::abort();
        }
        if (name.find("sleep") != std::string::npos) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
        }
        if (name.find("memory") != std::string::npos) {
            std::vector<std::unique_ptr<char[]>> blocks;
            for (;;) {
                blocks.emplace_back(new char[1024u * 1024u]);
            }
        }
        return new MemoryIOStream(reinterpret_cast<const uint8_t *>(kValidObj), sizeof(kValidObj) - 1);
    }
};

class SafeBatchImportTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        mBase = fs::temp_directory_path() / ("assimp-safe-batch-" + std::to_string(stamp));
        fs::create_directories(mBase / "playerA");
        fs::create_directories(mBase / "playerB");
        writeFile(mBase / "playerA" / "good.obj", kValidObj);
        writeFile(mBase / "playerA" / "bad.obj", kInvalidObj);
        writeFile(mBase / "playerB" / "good.obj", kValidObj);
    }

    void TearDown() override {
        std::error_code error;
        fs::remove_all(mBase, error);
    }

    fs::path mBase;
};

} // namespace

TEST_F(SafeBatchImportTest, rejectsMalformedAssetWithoutStoppingBatch) {
    if (!SafeBatchImporter::ProcessIsolationSupported()) {
        GTEST_SKIP() << "process isolation is unavailable in this build";
    }

    BatchImportOptions options;
    options.validateScenes = true;
    SafeBatchImporter importer(options);

    BatchImportPlayer player;
    player.id = "playerA";
    player.rootPath = (mBase / "playerA").string();

    BatchImportAsset bad;
    bad.playerId = player.id;
    bad.path = "bad.obj";

    BatchImportAsset good;
    good.playerId = player.id;
    good.path = "good.obj";

    BatchImportReport report = importer.Import({ player }, { bad, good });
    ASSERT_EQ(2u, report.results.size());
    EXPECT_TRUE(report.completed);
    EXPECT_TRUE(report.usedProcessIsolation);
    EXPECT_EQ(BatchImportStatus::Rejected, report.results[0].status);
    EXPECT_FALSE(report.results[0].error.empty());
    EXPECT_EQ(BatchImportStatus::Imported, report.results[1].status);
    ASSERT_NE(nullptr, report.results[1].scene);
    ASSERT_EQ(1u, report.results[1].scene->mNumMeshes);
    EXPECT_EQ(3u, report.results[1].scene->mMeshes[0]->mNumVertices);
    EXPECT_EQ(1u, report.imported);
    EXPECT_EQ(1u, report.rejected);
}

TEST_F(SafeBatchImportTest, containsNativeWorkerCrashAndContinues) {
    if (!SafeBatchImporter::ProcessIsolationSupported()) {
        GTEST_SKIP() << "process isolation is unavailable in this build";
    }

    CrashIOSystem io;
    BatchImportOptions options;
    options.enforcePlayerRoots = false;
    SafeBatchImporter importer(&io, options);

    BatchImportPlayer player;
    player.id = "sandbox";
    player.rootPath = mBase.string();

    BatchImportAsset crash;
    crash.playerId = player.id;
    crash.path = "crash.obj";

    BatchImportAsset good;
    good.playerId = player.id;
    good.path = "good.obj";

    BatchImportReport report = importer.Import({ player }, { crash, good });
    ASSERT_EQ(2u, report.results.size());
    EXPECT_EQ(BatchImportStatus::Crashed, report.results[0].status);
    EXPECT_EQ(SIGABRT, report.results[0].signal);
    EXPECT_EQ(BatchImportStatus::Imported, report.results[1].status);
    ASSERT_NE(nullptr, report.results[1].scene);
    EXPECT_EQ(1u, report.crashed);
    EXPECT_EQ(1u, report.imported);
}

TEST_F(SafeBatchImportTest, containsMemoryExhaustionWorker) {
    if (!SafeBatchImporter::ProcessIsolationSupported()) {
        GTEST_SKIP() << "process isolation is unavailable in this build";
    }

    CrashIOSystem io;
    BatchImportOptions options;
    options.enforcePlayerRoots = false;
    options.maxImportGrowthBytesPerAsset = 16u * 1024u * 1024u;
    SafeBatchImporter importer(&io, options);

    BatchImportPlayer player;
    player.id = "sandbox";
    player.rootPath = mBase.string();

    BatchImportAsset memory;
    memory.playerId = player.id;
    memory.path = "memory.obj";

    BatchImportAsset good;
    good.playerId = player.id;
    good.path = "good.obj";

    BatchImportReport report = importer.Import({ player }, { memory, good });
    ASSERT_EQ(2u, report.results.size());
    EXPECT_EQ(BatchImportStatus::MemoryLimitExceeded, report.results[0].status);
    EXPECT_EQ(BatchImportStatus::Imported, report.results[1].status);
    ASSERT_NE(nullptr, report.results[1].scene);
    EXPECT_EQ(1u, report.memoryLimited);
    EXPECT_EQ(1u, report.imported);
}

TEST_F(SafeBatchImportTest, timesOutHungWorkerAndContinues) {
    if (!SafeBatchImporter::ProcessIsolationSupported()) {
        GTEST_SKIP() << "process isolation is unavailable in this build";
    }

    CrashIOSystem io;
    BatchImportOptions options;
    options.enforcePlayerRoots = false;
    options.timeoutMilliseconds = 100;
    SafeBatchImporter importer(&io, options);

    BatchImportPlayer player;
    player.id = "sandbox";
    player.rootPath = mBase.string();

    BatchImportAsset hung;
    hung.playerId = player.id;
    hung.path = "sleep.obj";

    BatchImportAsset good;
    good.playerId = player.id;
    good.path = "good.obj";

    BatchImportReport report = importer.Import({ player }, { hung, good });
    ASSERT_EQ(2u, report.results.size());
    EXPECT_EQ(BatchImportStatus::TimedOut, report.results[0].status);
    EXPECT_EQ(BatchImportStatus::Imported, report.results[1].status);
    EXPECT_EQ(1u, report.timedOut);
    EXPECT_EQ(1u, report.imported);
}

TEST_F(SafeBatchImportTest, playerRootsPreventPathAndDependencyEscape) {
    if (!SafeBatchImporter::ProcessIsolationSupported()) {
        GTEST_SKIP() << "process isolation is unavailable in this build";
    }

    writeFile(mBase / "playerB" / "secret.mtl",
            "newmtl PlayerBSecret\n"
            "Kd 1 0 0\n");
    writeFile(mBase / "playerA" / "leak.obj",
            "mtllib ../playerB/secret.mtl\n"
            "o triangle\n"
            "v 0 0 0\n"
            "v 1 0 0\n"
            "v 0 1 0\n"
            "f 1 2 3\n");

    BatchImportPlayer playerA;
    playerA.id = "playerA";
    playerA.rootPath = (mBase / "playerA").string();

    BatchImportPlayer playerB;
    playerB.id = "playerB";
    playerB.rootPath = (mBase / "playerB").string();

    BatchImportAsset escape;
    escape.playerId = playerA.id;
    escape.path = "../playerB/good.obj";

    BatchImportAsset leak;
    leak.playerId = playerA.id;
    leak.path = "leak.obj";

    BatchImportAsset playerBAsset;
    playerBAsset.playerId = playerB.id;
    playerBAsset.path = "good.obj";

    SafeBatchImporter importer;
    BatchImportReport report = importer.Import({ playerA, playerB }, { escape, leak, playerBAsset });
    ASSERT_EQ(3u, report.results.size());

    EXPECT_EQ(BatchImportStatus::InvalidRequest, report.results[0].status);
    EXPECT_NE(std::string::npos, report.results[0].error.find("escapes"));

    EXPECT_EQ(BatchImportStatus::Imported, report.results[1].status);
    ASSERT_NE(nullptr, report.results[1].scene);
    for (unsigned int index = 0; index < report.results[1].scene->mNumMaterials; ++index) {
        aiString name;
        if (report.results[1].scene->mMaterials[index]->Get(AI_MATKEY_NAME, name) == AI_SUCCESS) {
            EXPECT_STRNE("PlayerBSecret", name.C_Str());
        }
    }

    EXPECT_EQ(BatchImportStatus::Imported, report.results[2].status);
    ASSERT_NE(nullptr, report.results[2].scene);
}

TEST_F(SafeBatchImportTest, perPlayerRetainedBudgetDoesNotPoisonOtherPlayers) {
    writeFile(mBase / "playerB" / "big.obj",
            "o triangle\n"
            "v 0 0 0\n"
            "v 1 0 0\n"
            "v 0 1 0\n"
            "f 1 2 3\n");

    BatchImportPlayer tight;
    tight.id = "tight";
    tight.rootPath = (mBase / "playerA").string();
    tight.retainedMemoryBytes = 1;

    BatchImportPlayer normal;
    normal.id = "normal";
    normal.rootPath = (mBase / "playerB").string();

    BatchImportAsset tightAsset;
    tightAsset.playerId = tight.id;
    tightAsset.path = "good.obj";

    BatchImportAsset normalAsset;
    normalAsset.playerId = normal.id;
    normalAsset.path = "good.obj";

    SafeBatchImporter importer;
    BatchImportReport report = importer.Import({ tight, normal }, { tightAsset, normalAsset });
    ASSERT_EQ(2u, report.results.size());
    EXPECT_EQ(BatchImportStatus::MemoryLimitExceeded, report.results[0].status);
    EXPECT_EQ(BatchImportStatus::Imported, report.results[1].status);
    ASSERT_NE(nullptr, report.results[1].scene);
}
