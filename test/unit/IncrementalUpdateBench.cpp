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

#include <assimp/IncrementalUpdate.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

using namespace Assimp;

namespace {

struct BenchmarkOptions {
    uint32_t devices = 10000u;
    uint32_t timingDevices = 200u;
    uint32_t files = 16u;
    uint32_t fileSizeBytes = 8u * 1024u;
    uint32_t changedFiles = 2u;
    double budgetRatio = 0.30;
    std::string workDirectory;
    bool keepWorkDirectory = false;
};

uint64_t NowMicroseconds() {
    return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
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

void WriteFile(const fs::path &path, const std::string &contents) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        throw std::runtime_error("failed to create directory: " + path.parent_path().string());
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("failed to create file: " + path.string());
    }
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!output) {
        throw std::runtime_error("failed to write file: " + path.string());
    }
}

void RemoveTree(const fs::path &path) {
    std::error_code ec;
    fs::remove_all(path, ec);
}

fs::path MakeUniquePath(const fs::path &root, const std::string &prefix) {
    static std::atomic<uint64_t> counter{ 0u };
    return root / (prefix + "-" + std::to_string(counter.fetch_add(1u, std::memory_order_relaxed)));
}

void CreateFixture(
        const fs::path &base,
        const fs::path &full,
        const BenchmarkOptions &options) {
    for (uint32_t index = 0u; index < options.files; ++index) {
        const std::string relative = "assets/group-" + std::to_string(index % 4u) +
                                     "/resource-" + std::to_string(index) + ".bin";
        const std::string contents = GenerateBytes(options.fileSizeBytes, 1000u + index);
        WriteFile(base / relative, contents);
        std::string updated = contents;
        if (index < options.changedFiles) {
            const size_t offset = updated.size() / 2u;
            const size_t length = std::min<size_t>(4096u, updated.size() - offset);
            updated.replace(offset, length, GenerateBytes(length, 9000u + index));
        }
        WriteFile(full / relative, updated);
    }
    WriteFile(full / "assets" / "new-resource.bin", GenerateBytes(options.fileSizeBytes, 7777u));
}

bool InstallFullPackage(const fs::path &full, const fs::path &target) {
    std::error_code ec;
    std::vector<IncrementalResource> sourceManifest;
    Sha256Digest sourceHash{};
    uint64_t sourceBytes = 0u;
    std::string error;
    if (!IncrementalUpdate::BuildManifest(
                full.string(),
                IncrementalUpdateLimits::kHardMaxResources,
                sourceManifest,
                sourceHash,
                sourceBytes,
                error)) {
        return false;
    }
    fs::create_directories(target, ec);
    if (ec) {
        return false;
    }
    fs::copy(
            full,
            target,
            fs::copy_options::recursive | fs::copy_options::overwrite_existing,
            ec);
    if (ec) {
        return false;
    }
    std::vector<IncrementalResource> manifest;
    Sha256Digest manifestHash{};
    uint64_t totalBytes = 0u;
    return IncrementalUpdate::BuildManifest(
            target.string(),
            IncrementalUpdateLimits::kHardMaxResources,
            manifest,
            manifestHash,
            totalBytes,
            error);
}

BenchmarkOptions ParseOptions(int argc, char **argv) {
    BenchmarkOptions options;
    options.workDirectory = (fs::temp_directory_path() / "assimp-incremental-update-bench").string();
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        auto value = [&]() -> std::string {
            if (index + 1 >= argc) {
                throw std::runtime_error("missing value for " + argument);
            }
            return argv[++index];
        };
        if (argument == "--devices") {
            options.devices = static_cast<uint32_t>(std::stoul(value()));
        } else if (argument == "--timing-devices") {
            options.timingDevices = static_cast<uint32_t>(std::stoul(value()));
        } else if (argument == "--files") {
            options.files = static_cast<uint32_t>(std::stoul(value()));
        } else if (argument == "--file-size") {
            options.fileSizeBytes = static_cast<uint32_t>(std::stoul(value()));
        } else if (argument == "--changed-files") {
            options.changedFiles = static_cast<uint32_t>(std::stoul(value()));
        } else if (argument == "--budget-ratio") {
            options.budgetRatio = std::stod(value());
        } else if (argument == "--work-directory") {
            options.workDirectory = value();
        } else if (argument == "--keep") {
            options.keepWorkDirectory = true;
        } else if (argument == "--help") {
            std::cout
                    << "usage: incremental_update_bench [options]\n"
                    << "  --devices N          independent update roots (default 10000)\n"
                    << "  --timing-devices N   roots included in timing averages (default 200)\n"
                    << "  --files N            resources per full package (default 16)\n"
                    << "  --file-size N        bytes per resource (default 8192)\n"
                    << "  --changed-files N    modified resources (default 2)\n"
                    << "  --budget-ratio R     patch/full size budget (default 0.30)\n"
                    << "  --work-directory P   scratch directory\n"
                    << "  --keep               keep scratch directory\n";
            std::exit(0);
        } else {
            throw std::runtime_error("unknown argument: " + argument);
        }
    }
    if (options.devices == 0u || options.timingDevices == 0u || options.files == 0u ||
            options.fileSizeBytes == 0u || options.changedFiles > options.files) {
        throw std::runtime_error("benchmark arguments are outside the supported range");
    }
    options.timingDevices = std::min(options.timingDevices, options.devices);
    return options;
}

} // namespace

int main(int argc, char **argv) {
    try {
        const BenchmarkOptions options = ParseOptions(argc, argv);
        const fs::path work(options.workDirectory);
        RemoveTree(work);
        std::error_code ec;
        fs::create_directories(work, ec);
        if (ec) {
            std::cerr << "failed to create work directory: " << work << '\n';
            return 2;
        }

        const fs::path base = work / "base";
        const fs::path full = work / "full";
        const fs::path patch = work / "content.aipk";
        CreateFixture(base, full, options);

        IncrementalPatchBuildOptions buildOptions;
        buildOptions.blockSize = 4096u;
        buildOptions.packageBudgetRatio = options.budgetRatio;
        buildOptions.enforceBudget = true;
        IncrementalPatchBuildReport buildReport;
        const uint64_t buildStart = NowMicroseconds();
        const bool built = IncrementalUpdate::BuildPatch(
                base.string(),
                full.string(),
                patch.string(),
                buildOptions,
                buildReport);
        const uint64_t buildMicroseconds = NowMicroseconds() - buildStart;
        if (!built) {
            std::cout << "BUILD FAILED: " << buildReport.error << '\n';
            if (!options.keepWorkDirectory) {
                RemoveTree(work);
            }
            return 2;
        }

        std::cout << "patch_build_ms=" << (buildMicroseconds / 1000.0) << '\n'
                  << "full_bytes=" << buildReport.fullPackageBytes << '\n'
                  << "patch_bytes=" << buildReport.patchBytes << '\n'
                  << "budget_bytes=" << buildReport.budgetBytes << '\n'
                  << "within_budget=" << (buildReport.withinBudget ? 1 : 0) << '\n'
                  << "reused_bytes=" << buildReport.reusedBytes << '\n'
                  << "changed_bytes=" << buildReport.changedBytes << '\n';

        uint64_t baselineMicroseconds = 0u;
        uint64_t patchMicroseconds = 0u;
        uint32_t failures = 0u;
        std::string firstFailure;
        const uint32_t timingDevices = std::min(options.timingDevices, options.devices);

        for (uint32_t device = 0u; device < options.devices; ++device) {
            const fs::path baselineTarget = MakeUniquePath(work, "baseline-device");
            const fs::path patchTarget = MakeUniquePath(work, "patch-device");
            const fs::path state = MakeUniquePath(work, "state");

            if (device < timingDevices) {
                const uint64_t start = NowMicroseconds();
                const bool installed = InstallFullPackage(full, baselineTarget);
                baselineMicroseconds += NowMicroseconds() - start;
                if (!installed) {
                    failures++;
                    if (firstFailure.empty()) {
                        firstFailure = "full package baseline install failed";
                    }
                }
            }

            IncrementalPatchApplyOptions applyOptions;
            applyOptions.stateDirectory = state.string();
            applyOptions.verifyBaseManifest = true;
            applyOptions.verifyTargetAfterApply = true;
            applyOptions.linkUnchangedFiles = true;
            applyOptions.pruneExtraFiles = true;
            IncrementalPatchApplyReport applyReport;
            const uint64_t start = NowMicroseconds();
            const bool applied = IncrementalUpdate::ApplyPatch(
                    patch.string(),
                    base.string(),
                    patchTarget.string(),
                    applyOptions,
                    applyReport);
            const uint64_t elapsed = NowMicroseconds() - start;
            if (device < timingDevices) {
                patchMicroseconds += elapsed;
            }

            bool verified = false;
            if (applied) {
                std::vector<std::string> issues;
                std::string verifyError;
                verified = IncrementalUpdate::VerifyTargetDirectory(
                                   patch.string(),
                                   patchTarget.string(),
                                   IncrementalUpdateLimits(),
                                   issues,
                                   verifyError) &&
                           issues.empty();
                if (!verified && firstFailure.empty()) {
                    firstFailure = verifyError.empty()
                                           ? (issues.empty() ? "verification failed" : issues.front())
                                           : verifyError;
                }
            } else if (firstFailure.empty()) {
                firstFailure = applyReport.error;
            }
            if (!applied || !verified) {
                failures++;
            }

            RemoveTree(baselineTarget);
            RemoveTree(patchTarget);
            RemoveTree(state);
            if (device == 0u || (device + 1u) % 1000u == 0u || device + 1u == options.devices) {
                std::cout << "progress_devices=" << (device + 1u)
                          << " failures=" << failures << '\n';
            }
        }

        const double baselineAverage = static_cast<double>(baselineMicroseconds) /
                                       static_cast<double>(timingDevices);
        const double patchAverage = static_cast<double>(patchMicroseconds) /
                                    static_cast<double>(timingDevices);
        const double timeRatio = baselineAverage > 0.0 ? patchAverage / baselineAverage : 0.0;
        const double sizeRatio = buildReport.fullPackageBytes > 0u
                                         ? static_cast<double>(buildReport.patchBytes) /
                                                   static_cast<double>(buildReport.fullPackageBytes)
                                         : 0.0;

        std::cout << std::fixed << std::setprecision(3)
                  << "baseline_avg_ms=" << (baselineAverage / 1000.0) << '\n'
                  << "patch_avg_ms=" << (patchAverage / 1000.0) << '\n'
                  << "time_ratio=" << timeRatio << '\n'
                  << "size_ratio=" << sizeRatio << '\n'
                  << "devices=" << options.devices << '\n'
                  << "device_failures=" << failures << '\n';
        if (!firstFailure.empty()) {
            std::cout << "first_failure=" << firstFailure << '\n';
        }

        const bool success = buildReport.withinBudget &&
                             failures == 0u &&
                             timeRatio <= 1.30;
        std::cout << "gate=" << (success ? "PASS" : "FAIL") << '\n';
        if (!options.keepWorkDirectory) {
            RemoveTree(work);
        }
        return success ? 0 : 1;
    } catch (const std::exception &exception) {
        std::cerr << "benchmark failed: " << exception.what() << '\n';
        return 2;
    }
}
