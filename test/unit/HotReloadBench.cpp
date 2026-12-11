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

/** @file HotReloadBench.cpp
 *  @brief Frame-path P99 gate for concurrent hot updates.
 *
 *  The render path is modeled as "acquire the active snapshot, resolve every
 *  material/texture/animation resource used by the frame". A background thread
 *  continuously stages and commits new versions while the gate records the
 *  per-frame latency distribution. The update/build work happens outside the
 *  active snapshot lock; only the final shared-pointer swap takes the write
 *  lock. The process exits non-zero when the P99 ratio exceeds 1.20.
 *
 *  Build target: hot_reload_bench
 *  Run: ./build/bin/hot_reload_bench [frameCount] [resourceCount]
 */

#include <assimp/HotReloadManager.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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

std::string UniqueSuffix() {
    static std::atomic<uint64_t> counter{0};
    return std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
           "-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

class TempDirectory {
public:
    TempDirectory() :
            m_path(fs::temp_directory_path() / ("assimp-hot-reload-bench-" + UniqueSuffix())) {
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

bool WriteText(const fs::path &path, const std::string &text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        return false;
    }
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    output.close();
    return output.good();
}

uint64_t Percentile(std::vector<uint64_t> samples, double percentile) {
    if (samples.empty()) {
        return 0;
    }
    std::sort(samples.begin(), samples.end());
    const double position = (percentile / 100.0) * static_cast<double>(samples.size() - 1);
    const size_t index = static_cast<size_t>(std::ceil(position));
    return samples[std::min(index, samples.size() - 1)];
}

uint64_t MeasureFrames(const HotReloadManager &manager,
        const std::vector<std::string> &paths,
        size_t frameCount,
        std::atomic<uint64_t> *framesObserved = nullptr) {
    std::vector<uint64_t> samples;
    samples.reserve(frameCount);
    for (size_t frame = 0; frame < frameCount; ++frame) {
        const auto begin = std::chrono::steady_clock::now();
        const HotReloadSnapshotPtr snapshot = manager.AcquireSnapshot();
        size_t resolved = 0;
        if (snapshot != nullptr) {
            for (const std::string &path : paths) {
                if (!snapshot->Resolve(path).empty()) {
                    ++resolved;
                }
            }
        }
        const auto end = std::chrono::steady_clock::now();
        if (resolved != paths.size()) {
            std::cerr << "frame resolved only " << resolved << " of " << paths.size() << " paths\n";
            std::exit(2);
        }
        samples.push_back(static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()));
        if (framesObserved != nullptr) {
            framesObserved->fetch_add(1, std::memory_order_release);
        }
    }
    return Percentile(std::move(samples), 99.0);
}

} // namespace

int main(int argc, char **argv) {
    size_t frameCount = 1000000;
    size_t resourceCount = 64;
    if (argc > 1) {
        frameCount = static_cast<size_t>(std::strtoull(argv[1], nullptr, 10));
    }
    if (argc > 2) {
        resourceCount = static_cast<size_t>(std::strtoull(argv[2], nullptr, 10));
    }
    if (frameCount < 1000) {
        frameCount = 1000;
    }
    if (resourceCount < 1) {
        resourceCount = 1;
    }

    TempDirectory temporary;
    const fs::path baseline = temporary.Path() / "baseline";
    std::vector<std::string> resourcePaths;
    resourcePaths.reserve(resourceCount);
    for (size_t index = 0; index < resourceCount; ++index) {
        const std::string relative = "textures/material-" + std::to_string(index) + ".png";
        if (!WriteText(baseline / relative, "texture-" + std::to_string(index))) {
            std::cerr << "failed to create benchmark baseline\n";
            return 2;
        }
        resourcePaths.push_back(relative);
    }

    HotReloadOptions options;
    options.storageDirectory = (temporary.Path() / "storage").string();
    options.baselineDirectory = baseline.string();
    options.limits.rollbackDepth = 1;
    HotReloadManager manager(options);
    std::string error;
    if (!manager.Initialize(&error)) {
        std::cerr << "failed to initialize hot reload manager: " << error << "\n";
        return 2;
    }

    // Warm up the snapshot/map code paths before taking the baseline.
    (void)MeasureFrames(manager, resourcePaths, 2000);
    const uint64_t baselineP99 = MeasureFrames(manager, resourcePaths, frameCount);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> committed{0};
    std::atomic<uint64_t> framesObserved{0};
    std::thread updater([&manager, &temporary, &stop, &committed, &framesObserved, frameCount]() {
        for (uint64_t update = 1; update <= 10; ++update) {
            const uint64_t targetFrame = (frameCount * update) / 10;
            while (!stop.load(std::memory_order_acquire) &&
                    framesObserved.load(std::memory_order_acquire) < targetFrame) {
                std::this_thread::yield();
            }
            if (stop.load(std::memory_order_acquire)) {
                return;
            }
            const fs::path source = temporary.Path() / ("update-" + std::to_string(update));
            if (!WriteText(source / "version.txt", "version-" + std::to_string(update))) {
                return;
            }
            std::string updateError;
            if (!manager.ApplyUpdateFromDirectory(source.string(),
                        "bench-" + std::to_string(update), &updateError)) {
                return;
            }
            committed.fetch_add(1, std::memory_order_release);
        }
    });

    const uint64_t concurrentP99 = MeasureFrames(manager, resourcePaths, frameCount, &framesObserved);
    const auto updateDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (committed.load(std::memory_order_acquire) < 10 &&
            std::chrono::steady_clock::now() < updateDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop.store(true, std::memory_order_release);
    updater.join();

    const uint64_t updates = committed.load(std::memory_order_acquire);
    manager.DropRollbackHistory();
    const double ratio = baselineP99 == 0
            ? 0.0
            : static_cast<double>(concurrentP99) / static_cast<double>(baselineP99);

    std::cout << "frames=" << frameCount
              << " resources=" << resourceCount
              << " updates=" << updates
              << " baseline_p99_ns=" << baselineP99
              << " concurrent_p99_ns=" << concurrentP99
              << " ratio=" << ratio
              << "\n";

    if (updates < 10) {
        std::cerr << "BENCH_FAIL: fewer than ten updates were committed during the measurement\n";
        return 1;
    }
    if (ratio > 1.20) {
        std::cerr << "BENCH_FAIL: concurrent hot update exceeded the 1.20x P99 budget\n";
        return 1;
    }
    std::cout << "BENCH_PASS: concurrent hot updates stay within the 1.20x frame P99 budget\n";
    return 0;
}
