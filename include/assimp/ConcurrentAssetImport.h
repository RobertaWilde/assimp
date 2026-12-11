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

/** @file ConcurrentAssetImport.h
 *  @brief Concurrency-safe, bounded and resumable asset importing.
 */
#pragma once
#ifndef AI_CONCURRENT_ASSET_IMPORT_H_INC
#define AI_CONCURRENT_ASSET_IMPORT_H_INC

#include <assimp/IOSystem.hpp>
#include <assimp/material.h>
#include <assimp/scene.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Assimp {

/// <summary>Final state of one asset in a concurrent import run.</summary>
enum class ConcurrentAssetStatus {
    Imported,
    Skipped,
    Rejected,
    Canceled,
    MemoryLimited,
    InvalidRequest
};

/// <summary>
/// A material texture reference together with the exact content that was
/// resolved for it. Two assets never share this record.
/// </summary>
struct AssetTextureBinding {
    unsigned int materialIndex = 0;
    std::string materialName;
    aiTextureType type = aiTextureType_NONE;
    unsigned int slot = 0;
    std::string reference;
    std::string resolvedPath;
    int embeddedIndex = -1;
    std::uint64_t contentDigest = 0;
    std::size_t byteSize = 0;
    std::string exportedPath;
    bool valid = false;
    std::string error;
};

/// <summary>One asset request. The id is the stable checkpoint key.</summary>
struct ConcurrentAssetRequest {
    std::string assetId;
    std::string path;
    unsigned int postProcessFlags = 0;

    /// <summary>
    /// Optional expected texture-mapping digest. A resumed request whose
    /// checkpoint digest differs from this value is imported again.
    /// </summary>
    std::string expectedTextureDigest;

    /// <summary>
    /// Optional upper bound used to reserve in-flight memory before importing.
    /// Zero reserves ConcurrentAssetOptions::maxAssetBytes.
    /// </summary>
    std::size_t estimatedBytes = 0;
};

/// <summary>Resource and isolation policy for a concurrent import run.</summary>
struct ConcurrentAssetOptions {
    /// <summary>Zero selects the hardware concurrency count.</summary>
    unsigned int workerThreads = 0;

    /// <summary>
    /// Hard cap for one imported scene. Scenes above the cap are released and
    /// reported as ConcurrentAssetStatus::MemoryLimited.
    /// </summary>
    std::size_t maxAssetBytes = 128u * 1024u * 1024u;

    /// <summary>
    /// Hard cap for the sum of per-worker reservations. A worker reserves
    /// min(max(request.estimatedBytes, 1), maxAssetBytes) before importing, so
    /// the number of active imports is bounded by memory as well as by
    /// workerThreads.
    /// </summary>
    std::size_t maxInFlightBytes = 512u * 1024u * 1024u;

    /// <summary>
    /// Hard cap for scenes retained in the returned report. Scenes that would
    /// exceed the cap are released; result.sceneRetained is then false.
    /// </summary>
    std::size_t maxRetainedBytes = 512u * 1024u * 1024u;

    /// <summary>Keep successfully imported scenes in the report.</summary>
    bool retainScenes = true;

    /// <summary>
    /// Add aiProcess_EmbedTextures so every external texture is copied into the
    /// owning scene before the scene leaves the worker. Recommended for
    /// correctness checks and tenant isolation.
    /// </summary>
    bool embedTextures = true;

    /// <summary>
    /// Resolve every material texture and reject assets whose mapping cannot be
    /// verified. Rejected assets are never reported as successful.
    /// </summary>
    bool verifyTextureBindings = true;

    /// <summary>
    /// Write each verified texture below textureOutputDirectory/assetId using a
    /// content-addressed file name. Different contents can never overwrite each
    /// other and writes are atomic.
    /// </summary>
    bool extractTextures = false;

    /// <summary>Root directory for extracted textures.</summary>
    std::string textureOutputDirectory;

    /// <summary>
    /// Append-only checkpoint journal directory. Empty disables checkpointing.
    /// </summary>
    std::string checkpointDirectory;

    /// <summary>Reuse successful checkpoint records from earlier runs.</summary>
    bool resume = true;

    /// <summary>
    /// Optional shared filesystem backend. Each asset gets its own IOSystem
    /// adapter, while the adapter's directory stack is isolated per thread by
    /// IOSystem itself. The shared backend must be safe for concurrent Open and
    /// Exists calls.
    /// </summary>
    std::shared_ptr<IOSystem> sharedIOSystem;

    /// <summary>
    /// Optional per-asset callback. It may run concurrently and must be thread
    /// safe. Calling ConcurrentAssetImporter::Cancel from it is supported.
    /// </summary>
    std::function<void(const struct ConcurrentAssetResult &)> onResult;

    /// <summary>Optional cooperative cancellation predicate.</summary>
    std::function<bool()> shouldCancel;
};

/// <summary>Result for one asset.</summary>
struct ConcurrentAssetResult {
    std::string assetId;
    std::string path;
    ConcurrentAssetStatus status = ConcurrentAssetStatus::InvalidRequest;
    std::string error;

    unsigned int attempts = 0;
    bool resumed = false;
    bool sceneRetained = false;
    bool textureMismatch = false;
    std::size_t sceneBytes = 0;
    std::size_t textureBytes = 0;
    std::uint64_t textureDigest = 0;
    std::uint64_t elapsedNanoseconds = 0;
    std::vector<AssetTextureBinding> textures;
    std::unique_ptr<aiScene> scene;

    bool Succeeded() const {
        return status == ConcurrentAssetStatus::Imported ||
               status == ConcurrentAssetStatus::Skipped;
    }
};

/// <summary>Aggregated result for one concurrent import run.</summary>
struct ConcurrentAssetReport {
    std::vector<ConcurrentAssetResult> results;

    std::size_t imported = 0;
    std::size_t skipped = 0;
    std::size_t rejected = 0;
    std::size_t canceledCount = 0;
    std::size_t memoryLimited = 0;
    std::size_t invalidRequests = 0;
    std::size_t resumed = 0;
    std::size_t recovered = 0;
    std::size_t textureMismatches = 0;

    std::size_t peakInFlightBytes = 0;
    std::size_t peakRetainedBytes = 0;
    std::size_t peakResidentBytes = 0;

    std::uint64_t elapsedNanoseconds = 0;
    double assetsPerSecond = 0.0;
    bool completed = false;
    bool canceled = false;
};

/// <summary>
/// Imports assets with fresh per-asset Importer state, bounded worker and
/// memory reservations, verified material/texture bindings, content-addressed
/// texture extraction and an append-only resume journal.
/// </summary>
class ASSIMP_API ConcurrentAssetImporter {
public:
    explicit ConcurrentAssetImporter(ConcurrentAssetOptions options = ConcurrentAssetOptions());
    ~ConcurrentAssetImporter();

    ConcurrentAssetImporter(const ConcurrentAssetImporter &) = delete;
    ConcurrentAssetImporter &operator=(const ConcurrentAssetImporter &) = delete;

    /// <summary>Import all requests. Results retain request order.</summary>
    ConcurrentAssetReport Run(const std::vector<ConcurrentAssetRequest> &requests);

    /// <summary>Import one request with the configured policy.</summary>
    ConcurrentAssetResult ImportOne(const ConcurrentAssetRequest &request);

    /// <summary>Ask running workers to stop taking new assets.</summary>
    void Cancel();

    bool IsCanceled() const;

    const ConcurrentAssetOptions &GetOptions() const;

    /// <summary>
    /// Compute a stable digest over texture bindings. The digest covers the
    /// material/slot identity, resolved reference and content hash.
    /// </summary>
    static std::uint64_t ComputeTextureDigest(const std::vector<AssetTextureBinding> &bindings);

    /// <summary>Format a digest as 16 lower-case hex characters.</summary>
    static std::string FormatDigest(std::uint64_t digest);

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace Assimp

#endif // AI_CONCURRENT_ASSET_IMPORT_H_INC
