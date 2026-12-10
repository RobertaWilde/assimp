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

/** @file SafeBatchImport.h
 *  @brief Batch import for untrusted assets with crash, memory and tenant isolation.
 */
#pragma once
#ifndef AI_SAFE_BATCH_IMPORT_H_INC
#define AI_SAFE_BATCH_IMPORT_H_INC

#include <assimp/scene.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace Assimp {

class IOSystem;

/// <summary>
/// Final state of one asset in a safe batch import.
/// </summary>
enum class BatchImportStatus {
    Imported,
    Rejected,
    InvalidRequest,
    MemoryLimitExceeded,
    TimedOut,
    Crashed,
    IsolationUnavailable
};

/// <summary>
/// A tenant boundary. Every asset is resolved and imported inside its player's root.
/// </summary>
struct BatchImportPlayer {
    std::string id;
    std::string rootPath;

    /// <summary>
    /// Maximum estimated scene bytes retained for this player in one report.
    /// Zero selects BatchImportOptions::defaultPlayerRetainedBytes.
    /// </summary>
    std::size_t retainedMemoryBytes = 0;
};

/// <summary>
/// One asset request. Relative paths are resolved against the player's root.
/// </summary>
struct BatchImportAsset {
    std::string playerId;
    std::string path;
    unsigned int postProcessFlags = 0;
};

/// <summary>
/// Resource and isolation policy for a safe batch.
/// </summary>
struct BatchImportOptions {
    /// <summary>
    /// Hard cap for additional address space a single worker may allocate while
    /// importing and returning an asset. Enforced by the isolated worker process;
    /// the in-process fallback cannot enforce this cap. Zero disables the cap.
    /// </summary>
    std::size_t maxImportGrowthBytesPerAsset = 256u * 1024u * 1024u;

    /// <summary>Maximum size of a single file opened by an asset.</summary>
    std::size_t maxInputFileBytes = 64u * 1024u * 1024u;

    /// <summary>Maximum accumulated input opened by one asset and its dependencies.</summary>
    std::size_t maxTotalInputBytesPerAsset = 128u * 1024u * 1024u;

    /// <summary>Maximum serialized scene size accepted from a worker.</summary>
    std::size_t maxSerializedSceneBytes = 256u * 1024u * 1024u;

    /// <summary>Default per-player retained-scene budget.</summary>
    std::size_t defaultPlayerRetainedBytes = 256u * 1024u * 1024u;

    /// <summary>Hard cap for all scenes retained by one report.</summary>
    std::size_t maxRetainedSceneBytesTotal = 512u * 1024u * 1024u;

    /// <summary>Maximum wall-clock time for one asset worker.</summary>
    unsigned int timeoutMilliseconds = 15000;

    /// <summary>
    /// Run each asset in a separate worker process on supported POSIX builds.
    /// A crashing or hanging worker is killed without affecting other assets.
    /// </summary>
    bool useProcessIsolation = true;

    /// <summary>
    /// If process isolation is unavailable, allow a fresh in-process Importer.
    /// This preserves exception and state isolation but cannot contain native crashes.
    /// </summary>
    bool allowInProcessFallback = false;

    /// <summary>
    /// Enforce player roots for the initial asset and every external file opened
    /// by an importer. Disable only for custom IOSystem implementations that do
    /// not use filesystem paths.
    /// </summary>
    bool enforcePlayerRoots = true;

    /// <summary>Run data-structure validation on the imported scene.</summary>
    bool validateScenes = true;
};

/// <summary>
/// Result for one asset. A successful result owns its scene until the result is destroyed.
/// </summary>
struct BatchImportResult {
    std::size_t assetIndex = 0;
    std::string playerId;
    std::string path;
    BatchImportStatus status = BatchImportStatus::InvalidRequest;
    std::string error;

    std::size_t inputBytes = 0;
    std::size_t serializedBytes = 0;
    std::size_t sceneMemoryBytes = 0;
    std::size_t peakWorkerMemoryBytes = 0;

    int exitCode = 0;
    int signal = 0;
    bool processIsolated = false;

    std::unique_ptr<aiScene> scene;

    bool Succeeded() const {
        return status == BatchImportStatus::Imported && scene != nullptr;
    }
};

/// <summary>
/// Aggregated batch result. Failures are recorded per asset and never abort the batch.
/// </summary>
struct BatchImportReport {
    std::vector<BatchImportResult> results;

    std::size_t imported = 0;
    std::size_t rejected = 0;
    std::size_t invalidRequests = 0;
    std::size_t memoryLimited = 0;
    std::size_t timedOut = 0;
    std::size_t crashed = 0;
    std::size_t isolationUnavailable = 0;

    std::size_t retainedSceneBytes = 0;
    std::size_t peakWorkerMemoryBytes = 0;
    bool usedProcessIsolation = false;
    bool completed = false;
};

/// <summary>
/// Imports a batch of potentially hostile assets.
///
/// Every asset is rejected independently. Process-isolated assets cannot take
/// down the caller, cannot exceed their configured worker memory or time budget,
/// and cannot read resources outside their player's root. A fresh Importer is
/// used for every asset, so importer state never crosses player boundaries.
/// </summary>
class ASSIMP_API SafeBatchImporter {
public:
    SafeBatchImporter();
    explicit SafeBatchImporter(const BatchImportOptions &options);

    /// <summary>
    /// Use a custom, non-owning IOSystem. With process isolation on POSIX the
    /// IOSystem is inherited by each worker, so it must be fork-safe.
    /// </summary>
    SafeBatchImporter(IOSystem *io, const BatchImportOptions &options = BatchImportOptions());

    SafeBatchImporter(const SafeBatchImporter &) = delete;
    SafeBatchImporter &operator=(const SafeBatchImporter &) = delete;

    ~SafeBatchImporter();

    BatchImportReport Import(const std::vector<BatchImportPlayer> &players,
            const std::vector<BatchImportAsset> &assets) const;

    BatchImportResult ImportOne(const BatchImportPlayer &player,
            const BatchImportAsset &asset) const;

    /// <summary>True when this build can contain native worker crashes.</summary>
    static bool ProcessIsolationSupported();

    const BatchImportOptions &GetOptions() const;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace Assimp

#endif // AI_SAFE_BATCH_IMPORT_H_INC
