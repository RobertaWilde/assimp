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

#include <assimp/IncrementalUpdate.h>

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
    static std::atomic<uint64_t> counter{ 0u };
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::to_string(now) + "-" + std::to_string(counter.fetch_add(1u, std::memory_order_relaxed));
}

class TempDirectory {
public:
    TempDirectory() :
            m_path(fs::temp_directory_path() / ("assimp-incremental-update-" + MakeUniqueSuffix())) {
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

void WriteFile(const fs::path &path, const std::string &contents) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(output.good()) << path;
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    ASSERT_TRUE(output.good()) << path;
}

std::string ReadFile(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::string();
    }
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

std::string GenerateBytes(size_t size, uint32_t seed) {
    std::string data(size, '\0');
    uint32_t state = seed;
    for (size_t index = 0; index < size; ++index) {
        state = state * 1664525u + 1013904223u;
        data[index] = static_cast<char>((state >> 24u) & 0xffu);
    }
    return data;
}

struct FileContents {
    std::string path;
    std::string contents;
};

bool operator==(const FileContents &left, const FileContents &right) {
    return left.path == right.path && left.contents == right.contents;
}

std::vector<FileContents> ReadTree(const fs::path &root) {
    std::vector<FileContents> files;
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return files;
    }
    for (fs::recursive_directory_iterator iterator(root, ec), end; !ec && iterator != end; iterator.increment(ec)) {
        if (!iterator->is_regular_file()) {
            continue;
        }
        FileContents file;
        file.path = iterator->path().lexically_relative(root).generic_string();
        file.contents = ReadFile(iterator->path());
        files.push_back(std::move(file));
    }
    std::sort(files.begin(), files.end(), [](const FileContents &left, const FileContents &right) {
        return left.path < right.path;
    });
    return files;
}

struct UpdateFixture {
    explicit UpdateFixture(const fs::path &root) :
            base(root / "base"),
            full(root / "full"),
            patch(root / "content.aipk"),
            target(root / "device-current") {
        WriteFile(base / "model.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
        WriteFile(base / "materials" / "model.mtl", "newmtl skin\nKd 0.8 0.8 0.8\nmap_Kd skin.png\n");
        WriteFile(base / "textures" / "skin.png", GenerateBytes(192u * 1024u, 7u));
        WriteFile(base / "animations" / "walk.bin", GenerateBytes(64u * 1024u, 11u));
        WriteFile(base / "obsolete" / "old.bin", GenerateBytes(8u * 1024u, 19u));
        WriteFile(base / "shared" / "common.bin", GenerateBytes(32u * 1024u, 23u));

        WriteFile(full / "model.obj", "v 0 0 0\nv 2 0 0\nv 0 2 0\nf 1 2 3\n");
        WriteFile(full / "materials" / "model.mtl", "newmtl skin\nKd 0.7 0.7 0.7\nmap_Kd skin-v2.png\n");
        std::string texture = GenerateBytes(192u * 1024u, 7u);
        texture.replace(96u * 1024u, 8192u, GenerateBytes(8192u, 31u));
        WriteFile(full / "textures" / "skin-v2.png", texture);
        WriteFile(full / "textures" / "extra-normal.png", GenerateBytes(40u * 1024u, 37u));
        WriteFile(full / "animations" / "walk.bin", GenerateBytes(64u * 1024u, 41u));
        WriteFile(full / "shared" / "common.bin", ReadFile(base / "shared" / "common.bin"));
    }

    fs::path base;
    fs::path full;
    fs::path patch;
    fs::path target;
};

IncrementalPatchBuildOptions DefaultBuildOptions() {
    IncrementalPatchBuildOptions options;
    options.blockSize = 4096u;
    options.packageBudgetRatio = 0.60;
    options.enforceBudget = true;
    return options;
}

} // namespace

TEST(utIncrementalUpdate, Sha256MatchesKnownVector) {
    TempDirectory temporary;
    const fs::path file = temporary.Path() / "abc.txt";
    WriteFile(file, "abc");

    uint64_t size = 0u;
    Sha256Digest digest{};
    std::string error;
    ASSERT_TRUE(IncrementalUpdate::HashFile(file.string(), size, digest, error)) << error;
    EXPECT_EQ(size, 3u);
    EXPECT_EQ(Sha256ToHex(digest), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    Sha256Digest parsed{};
    ASSERT_TRUE(Sha256FromHex(Sha256ToHex(digest), parsed));
    EXPECT_EQ(parsed, digest);
    EXPECT_FALSE(Sha256FromHex("not-a-digest", parsed));
}

TEST(utIncrementalUpdate, BuildAndApplyMatchesFullPackageExactly) {
    TempDirectory temporary;
    UpdateFixture fixture(temporary.Path());

    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            DefaultBuildOptions(),
            buildReport))
            << buildReport.error << " patch=" << buildReport.patchBytes
            << " full=" << buildReport.fullPackageBytes
            << " budget=" << buildReport.budgetBytes
            << " payload=" << buildReport.payloadBytes
            << " reused=" << buildReport.reusedBytes
            << " changed=" << buildReport.changedBytes
            << " added=" << buildReport.addedFiles
            << " modified=" << buildReport.modifiedFiles;
    EXPECT_TRUE(buildReport.success);
    EXPECT_TRUE(buildReport.withinBudget);
    EXPECT_GT(buildReport.patchBytes, 0u);
    EXPECT_LT(buildReport.patchBytes, buildReport.fullPackageBytes);
    EXPECT_GT(buildReport.reusedBytes, 0u);
    EXPECT_EQ(buildReport.addedFiles, 2u);
    EXPECT_EQ(buildReport.deletedFiles, 2u);
    EXPECT_GE(buildReport.modifiedFiles, 1u);

    std::vector<IncrementalResource> baseBefore;
    Sha256Digest baseHashBefore{};
    uint64_t baseBytesBefore = 0u;
    std::string manifestError;
    ASSERT_TRUE(IncrementalUpdate::BuildManifest(
            fixture.base.string(),
            1000u,
            baseBefore,
            baseHashBefore,
            baseBytesBefore,
            manifestError))
            << manifestError;

    IncrementalPatchApplyOptions applyOptions;
    applyOptions.stateDirectory = (temporary.Path() / "device-state").string();
    IncrementalPatchApplyReport applyReport;
    ASSERT_TRUE(IncrementalUpdate::ApplyPatch(
            fixture.patch.string(),
            fixture.base.string(),
            fixture.target.string(),
            applyOptions,
            applyReport))
            << applyReport.error;
    EXPECT_TRUE(applyReport.success);
    EXPECT_TRUE(applyReport.baseVerified);
    EXPECT_FALSE(applyReport.resumed);
    EXPECT_EQ(applyReport.targetManifestHash, buildReport.targetManifestHash);
    EXPECT_EQ(ReadTree(fixture.full), ReadTree(fixture.target));

    std::vector<std::string> issues;
    std::string verifyError;
    ASSERT_TRUE(IncrementalUpdate::VerifyTargetDirectory(
            fixture.patch.string(),
            fixture.target.string(),
            IncrementalUpdateLimits(),
            issues,
            verifyError))
            << verifyError;
    EXPECT_TRUE(issues.empty()) << (issues.empty() ? std::string() : issues.front());

    std::vector<IncrementalResource> baseAfter;
    Sha256Digest baseHashAfter{};
    uint64_t baseBytesAfter = 0u;
    ASSERT_TRUE(IncrementalUpdate::BuildManifest(
            fixture.base.string(),
            1000u,
            baseAfter,
            baseHashAfter,
            baseBytesAfter,
            manifestError))
            << manifestError;
    EXPECT_EQ(baseHashAfter, baseHashBefore);
    EXPECT_EQ(baseBytesAfter, baseBytesBefore);

    IncrementalPatchApplyReport secondReport;
    ASSERT_TRUE(IncrementalUpdate::ApplyPatch(
            fixture.patch.string(),
            fixture.base.string(),
            fixture.target.string(),
            applyOptions,
            secondReport))
            << secondReport.error;
    EXPECT_TRUE(secondReport.alreadyApplied);
    EXPECT_EQ(ReadTree(fixture.full), ReadTree(fixture.target));
}

TEST(utIncrementalUpdate, ChangedBlockStaysInsidePackageBudget) {
    TempDirectory temporary;
    const fs::path base = temporary.Path() / "base";
    const fs::path full = temporary.Path() / "full";
    const fs::path patch = temporary.Path() / "content.aipk";
    const fs::path target = temporary.Path() / "target";

    const std::string original = GenerateBytes(1024u * 1024u, 101u);
    std::string changed = original;
    changed.replace(512u * 1024u, 4096u, GenerateBytes(4096u, 202u));
    WriteFile(base / "large.bin", original);
    WriteFile(full / "large.bin", changed);
    for (uint32_t index = 0u; index < 64u; ++index) {
        const std::string contents = GenerateBytes(16u * 1024u, 1000u + index);
        const std::string relative = "assets/item-" + std::to_string(index) + ".bin";
        WriteFile(base / relative, contents);
        WriteFile(full / relative, contents);
    }

    IncrementalPatchBuildOptions options;
    options.blockSize = 4096u;
    options.packageBudgetRatio = 0.05;
    options.enforceBudget = true;
    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            base.string(),
            full.string(),
            patch.string(),
            options,
            buildReport))
            << buildReport.error;
    EXPECT_TRUE(buildReport.withinBudget);
    EXPECT_LT(buildReport.patchBytes, buildReport.fullPackageBytes / 10u);
    EXPECT_LT(buildReport.payloadBytes, 32u * 1024u);
    EXPECT_GT(buildReport.reusedBytes, 1024u * 1024u);

    IncrementalPatchApplyOptions applyOptions;
    applyOptions.stateDirectory = (temporary.Path() / "state").string();
    IncrementalPatchApplyReport applyReport;
    ASSERT_TRUE(IncrementalUpdate::ApplyPatch(
            patch.string(),
            base.string(),
            target.string(),
            applyOptions,
            applyReport))
            << applyReport.error;
    EXPECT_TRUE(applyReport.success);
    EXPECT_EQ(ReadTree(full), ReadTree(target));
}

TEST(utIncrementalUpdate, InterruptedApplyResumesAndSkipsCompletedOperations) {
    TempDirectory temporary;
    UpdateFixture fixture(temporary.Path());

    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            DefaultBuildOptions(),
            buildReport))
            << buildReport.error;

    IncrementalPatchApplyOptions applyOptions;
    applyOptions.stateDirectory = (temporary.Path() / "resume-state").string();
    applyOptions.interruptAfterCompletedOperations = 2u;
    IncrementalPatchApplyReport firstReport;
    EXPECT_FALSE(IncrementalUpdate::ApplyPatch(
            fixture.patch.string(),
            fixture.base.string(),
            fixture.target.string(),
            applyOptions,
            firstReport));
    EXPECT_TRUE(firstReport.interrupted);
    EXPECT_FALSE(firstReport.success);
    EXPECT_GE(firstReport.completedOperations, 2u);
    EXPECT_NE(ReadTree(fixture.full), ReadTree(fixture.target));

    applyOptions.interruptAfterCompletedOperations = UINT32_MAX;
    IncrementalPatchApplyReport secondReport;
    ASSERT_TRUE(IncrementalUpdate::ApplyPatch(
            fixture.patch.string(),
            fixture.base.string(),
            fixture.target.string(),
            applyOptions,
            secondReport))
            << secondReport.error;
    EXPECT_TRUE(secondReport.success);
    EXPECT_TRUE(secondReport.resumed);
    EXPECT_GE(secondReport.skippedOperations, 2u);
    EXPECT_EQ(ReadTree(fixture.full), ReadTree(fixture.target));
    EXPECT_EQ(ReadTree(fixture.base).size(), 6u);
}

TEST(utIncrementalUpdate, InterruptedPayloadWriteResumesFromJournal) {
    TempDirectory temporary;
    const fs::path base = temporary.Path() / "base";
    const fs::path full = temporary.Path() / "full";
    const fs::path patch = temporary.Path() / "content.aipk";
    const fs::path target = temporary.Path() / "target";
    WriteFile(base / "keep.bin", GenerateBytes(32u * 1024u, 1u));
    WriteFile(full / "keep.bin", ReadFile(base / "keep.bin"));
    WriteFile(base / "changed.bin", GenerateBytes(128u * 1024u, 2u));
    WriteFile(full / "changed.bin", GenerateBytes(128u * 1024u, 3u));

    IncrementalPatchBuildOptions buildOptions = DefaultBuildOptions();
    buildOptions.packageBudgetRatio = 0.95;
    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            base.string(),
            full.string(),
            patch.string(),
            buildOptions,
            buildReport))
            << buildReport.error;

    IncrementalPatchApplyOptions options;
    options.stateDirectory = (temporary.Path() / "state").string();
    options.interruptAfterPayloadBytes = 1024u;
    IncrementalPatchApplyReport firstReport;
    EXPECT_FALSE(IncrementalUpdate::ApplyPatch(
            patch.string(),
            base.string(),
            target.string(),
            options,
            firstReport));
    EXPECT_TRUE(firstReport.interrupted);

    options.interruptAfterPayloadBytes = UINT64_MAX;
    IncrementalPatchApplyReport secondReport;
    ASSERT_TRUE(IncrementalUpdate::ApplyPatch(
            patch.string(),
            base.string(),
            target.string(),
            options,
            secondReport))
            << secondReport.error;
    EXPECT_TRUE(secondReport.success);
    EXPECT_TRUE(secondReport.resumed);
    EXPECT_EQ(ReadTree(full), ReadTree(target));
}

TEST(utIncrementalUpdate, CorruptPatchIsRejectedBeforeBaseIsTouched) {
    TempDirectory temporary;
    UpdateFixture fixture(temporary.Path());

    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            DefaultBuildOptions(),
            buildReport))
            << buildReport.error;
    const std::vector<FileContents> baseBefore = ReadTree(fixture.base);

    std::string bytes = ReadFile(fixture.patch);
    ASSERT_GT(bytes.size(), 160u);
    bytes[bytes.size() / 2u] ^= static_cast<char>(0x40);
    const fs::path corruptPatch = temporary.Path() / "corrupt.aipk";
    WriteFile(corruptPatch, bytes);

    IncrementalPatchApplyOptions options;
    options.stateDirectory = (temporary.Path() / "corrupt-state").string();
    IncrementalPatchApplyReport applyReport;
    EXPECT_FALSE(IncrementalUpdate::ApplyPatch(
            corruptPatch.string(),
            fixture.base.string(),
            (temporary.Path() / "corrupt-target").string(),
            options,
            applyReport));
    EXPECT_FALSE(applyReport.success);
    EXPECT_FALSE(applyReport.error.empty());
    EXPECT_EQ(ReadTree(fixture.base), baseBefore);
}

TEST(utIncrementalUpdate, WrongBaseVersionIsRejectedWithoutWrites) {
    TempDirectory temporary;
    UpdateFixture fixture(temporary.Path());

    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            DefaultBuildOptions(),
            buildReport))
            << buildReport.error;

    WriteFile(fixture.base / "materials" / "model.mtl", "newmtl tampered\n");
    const std::vector<FileContents> baseBefore = ReadTree(fixture.base);

    IncrementalPatchApplyOptions options;
    options.stateDirectory = (temporary.Path() / "wrong-base-state").string();
    IncrementalPatchApplyReport applyReport;
    EXPECT_FALSE(IncrementalUpdate::ApplyPatch(
            fixture.patch.string(),
            fixture.base.string(),
            fixture.target.string(),
            options,
            applyReport));
    EXPECT_FALSE(applyReport.success);
    EXPECT_NE(applyReport.error.find("base"), std::string::npos) << applyReport.error;
    EXPECT_EQ(ReadTree(fixture.base), baseBefore);
    EXPECT_TRUE(ReadTree(fixture.target).empty());
}

TEST(utIncrementalUpdate, PrunesStaleFilesFromDedicatedTarget) {
    TempDirectory temporary;
    UpdateFixture fixture(temporary.Path());

    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            DefaultBuildOptions(),
            buildReport))
            << buildReport.error;

    std::error_code ec;
    fs::copy(fixture.base, fixture.target, fs::copy_options::recursive, ec);
    ASSERT_FALSE(ec) << ec.message();
    WriteFile(fixture.target / "stale" / "orphan.bin", "remove-me");
    WriteFile(fixture.target / "obsolete" / "old.bin", "still-stale");

    IncrementalPatchApplyOptions options;
    options.stateDirectory = (temporary.Path() / "prune-state").string();
    IncrementalPatchApplyReport applyReport;
    ASSERT_TRUE(IncrementalUpdate::ApplyPatch(
            fixture.patch.string(),
            fixture.base.string(),
            fixture.target.string(),
            options,
            applyReport))
            << applyReport.error;
    EXPECT_TRUE(applyReport.success);
    EXPECT_GT(applyReport.filesRemoved, 0u);
    EXPECT_EQ(ReadTree(fixture.full), ReadTree(fixture.target));
    EXPECT_FALSE(fs::exists(fixture.target / "stale" / "orphan.bin"));
}

TEST(utIncrementalUpdate, BudgetRejectionRemovesPartialPatch) {
    TempDirectory temporary;
    UpdateFixture fixture(temporary.Path());
    IncrementalPatchBuildOptions options = DefaultBuildOptions();
    options.packageBudgetRatio = 0.0001;
    options.enforceBudget = true;
    IncrementalPatchBuildReport buildReport;
    EXPECT_FALSE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            options,
            buildReport));
    EXPECT_FALSE(buildReport.success);
    EXPECT_FALSE(buildReport.withinBudget);
    EXPECT_FALSE(fs::exists(fixture.patch));

    options.enforceBudget = false;
    EXPECT_TRUE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            options,
            buildReport))
            << buildReport.error;
    EXPECT_TRUE(buildReport.success);
    EXPECT_FALSE(buildReport.withinBudget);
    EXPECT_TRUE(fs::exists(fixture.patch));
}

TEST(utIncrementalUpdate, ConcurrentDevicesApplySamePatchIndependently) {
    TempDirectory temporary;
    UpdateFixture fixture(temporary.Path());

    IncrementalPatchBuildReport buildReport;
    ASSERT_TRUE(IncrementalUpdate::BuildPatch(
            fixture.base.string(),
            fixture.full.string(),
            fixture.patch.string(),
            DefaultBuildOptions(),
            buildReport))
            << buildReport.error;

    constexpr uint32_t kDevices = 16u;
    std::atomic<uint32_t> failures{ 0u };
    std::mutex failureMutex;
    std::string firstFailure;
    std::vector<std::thread> workers;
    for (uint32_t device = 0u; device < kDevices; ++device) {
        workers.emplace_back([&, device]() {
            const fs::path target = temporary.Path() / ("device-" + std::to_string(device));
            IncrementalPatchApplyOptions options;
            options.stateDirectory = (temporary.Path() / ("device-state-" + std::to_string(device))).string();
            IncrementalPatchApplyReport report;
            if (!IncrementalUpdate::ApplyPatch(
                        fixture.patch.string(),
                        fixture.base.string(),
                        target.string(),
                        options,
                        report) ||
                    ReadTree(fixture.full) != ReadTree(target)) {
                failures.fetch_add(1u, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(failureMutex);
                if (firstFailure.empty()) {
                    firstFailure = report.error;
                }
            }
        });
    }
    for (std::thread &worker : workers) {
        worker.join();
    }
    EXPECT_EQ(failures.load(), 0u) << firstFailure;
}
