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

/** @file HotReloadManager.h
 *  @brief Versioned, atomically switchable asset snapshots for hot updates.
 *
 *  A running game keeps rendering with one immutable snapshot while a new
 *  update is downloaded and staged in a private directory. Committing the
 *  update builds a complete new snapshot outside the render path and swaps a
 *  single snapshot pointer under a short lock. Material and animation
 *  references are always resolved against the snapshot that produced the
 *  scene, so an old scene cannot suddenly point at files from a newer
 *  version and a new scene cannot fall back to stale files by accident.
 *
 *  The component covers the complete update lifecycle:
 *
 *    - staging of arbitrary logical resources (materials, textures, animation
 *      tracks, buffers) with path traversal and resource-budget validation;
 *    - atomic commit of a self-contained snapshot;
 *    - explicit rollback plus automatic fallback to the previous snapshot when
 *      staging, validation or commit fails;
 *    - concurrent staging, loading and resolution without sharing mutable
 *      state with the render path;
 *    - bounded version retention and deterministic removal of superseded
 *      version directories once the last snapshot using them is released.
 */
#pragma once
#ifndef AI_HOT_RELOAD_MANAGER_H_INC
#define AI_HOT_RELOAD_MANAGER_H_INC

#include <assimp/defs.h>
#include <assimp/material.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct aiScene;

namespace Assimp {

class IOSystem;
class HotReloadSnapshot;
struct HotReloadState;

// ---------------------------------------------------------------------------
/** @brief Lifecycle phase of an update transaction. */
enum class HotReloadPhase : unsigned char {
    Idle = 0,
    Staging = 1,
    Ready = 2,
    Committing = 3,
    Active = 4,
    Failed = 5,
    Aborted = 6,
    RolledBack = 7
};

/** @brief Stable textual name of a transaction phase. */
ASSIMP_API const char *HotReloadPhaseToString(HotReloadPhase phase) AI_NO_EXCEPT;

// ---------------------------------------------------------------------------
/** @brief Hard resource budgets for staging and snapshot construction.
 *
 *  Caller supplied values are clamped into the hard ranges below, so no
 *  configuration can make the manager allocate or scan without a bound.
 */
struct ASSIMP_API HotReloadLimits {
    static constexpr uint32_t kHardMaxResources = 1000000u;
    static constexpr uint64_t kHardMaxStagedBytes = 8ull * 1024ull * 1024ull * 1024ull;
    static constexpr uint32_t kHardMaxPathBytes = 65536u;
    static constexpr uint32_t kHardMaxRollbackDepth = 16u;

    /** @brief Maximum logical resources in one staged update / snapshot. */
    uint32_t maxResources = 262144u;
    /** @brief Maximum total bytes staged by one update. */
    uint64_t maxStagedBytes = 2ull * 1024ull * 1024ull * 1024ull;
    /** @brief Maximum accepted logical path length in bytes. */
    uint32_t maxPathBytes = 4096u;
    /** @brief Number of previous snapshots kept for explicit rollback. */
    uint32_t rollbackDepth = 1u;
};

// ---------------------------------------------------------------------------
/** @brief Kind of a scene reference checked against one snapshot. */
enum class HotReloadReferenceKind : unsigned char {
    MaterialTexture = 0,
    AnimationNode = 1,
    AnimationMesh = 2
};

// ---------------------------------------------------------------------------
/** @brief One unresolved reference found in an imported scene. */
struct ASSIMP_API HotReloadReferenceIssue {
    HotReloadReferenceKind kind = HotReloadReferenceKind::MaterialTexture;
    std::string message;
    std::string logicalPath;
    uint32_t materialIndex = UINT32_MAX;
    aiTextureType textureType = aiTextureType_NONE;
    uint32_t textureSlot = 0;
};

// ---------------------------------------------------------------------------
/** @brief Bounded report produced by HotReloadSnapshot::ValidateSceneReferences. */
struct ASSIMP_API HotReloadReferenceReport {
    uint32_t materialTextureReferences = 0;
    uint32_t missingMaterialTextures = 0;
    uint32_t animationNodeReferences = 0;
    uint32_t missingAnimationNodes = 0;
    uint32_t animationMeshReferences = 0;
    uint32_t missingAnimationMeshes = 0;
    std::vector<HotReloadReferenceIssue> issues;

    bool IsValid() const AI_NO_EXCEPT {
        return missingMaterialTextures == 0 &&
               missingAnimationNodes == 0 &&
               missingAnimationMeshes == 0;
    }
};

// ---------------------------------------------------------------------------
/** @brief Configuration of one HotReloadManager instance. */
struct ASSIMP_API HotReloadOptions {
    /** @brief Writable directory used for staging and version directories. */
    std::string storageDirectory;
    /** @brief Read-only baseline content directory loaded as generation 0. */
    std::string baselineDirectory;
    /** @brief Resource budgets; values are clamped to the hard limits. */
    HotReloadLimits limits;
    /** @brief Remove stale staging/version directories during Initialize(). */
    bool cleanupOrphanedVersionsOnStart = true;
    /** @brief Optional pre-commit validation callback.
     *
     *  The callback receives the fully materialized candidate snapshot. If it
     *  returns false, the update is rejected, the previous active snapshot is
     *  left untouched and the candidate directory is removed. The callback is
     *  called outside the active-snapshot lock, so running frames continue to
     *  use the old snapshot.
     */
    std::function<bool(const HotReloadSnapshot &, std::string &)> validator;
};

// ---------------------------------------------------------------------------
/** @brief Point-in-time status of a manager, safe to query concurrently. */
struct ASSIMP_API HotReloadStatus {
    HotReloadPhase phase = HotReloadPhase::Idle;
    uint64_t activeGeneration = 0;
    std::string activeVersionTag;
    uint64_t committedUpdates = 0;
    uint64_t failedUpdates = 0;
    uint64_t rolledBackUpdates = 0;
    uint64_t retainedSnapshots = 0;
    uint64_t versionDirectories = 0;
    bool rollbackAvailable = false;
    std::string lastError;
};

// ---------------------------------------------------------------------------
/** @brief Immutable, reference-stable view of one asset version.
 *
 *  A snapshot owns a self-contained resource directory. All path lookups are
 *  read-only and safe from any number of threads. Holding a snapshot keeps
 *  every resource it exposes alive even after newer versions have been
 *  committed or rolled back.
 */
class ASSIMP_API HotReloadSnapshot : public std::enable_shared_from_this<HotReloadSnapshot> {
public:
    ~HotReloadSnapshot();

    HotReloadSnapshot(const HotReloadSnapshot &) = delete;
    HotReloadSnapshot &operator=(const HotReloadSnapshot &) = delete;

    /** @brief Monotonically increasing generation, baseline is 0. */
    uint64_t GetGeneration() const AI_NO_EXCEPT;

    /** @brief Caller supplied version tag. */
    const std::string &GetVersionTag() const AI_NO_EXCEPT;

    /** @brief Number of logical resources visible in this snapshot. */
    size_t GetResourceCount() const AI_NO_EXCEPT;

    /** @brief Tests whether a logical resource exists in this snapshot. */
    bool Exists(const std::string &logicalPath) const;

    /** @brief Resolves a logical resource path to an absolute physical path.
     *
     *  Accepts forward or backward separators and normalizes "." components.
     *  Absolute paths, drive-qualified paths and paths escaping the snapshot
     *  root through ".." are rejected and yield an empty string.
     */
    std::string Resolve(const std::string &logicalPath) const;

    /** @brief Reads a logical resource into memory. */
    bool Read(const std::string &logicalPath, std::vector<uint8_t> &out) const;

    /** @brief Reads a logical text resource into a string. */
    bool ReadText(const std::string &logicalPath, std::string &out) const;

    /** @brief Creates a read-only IOSystem that resolves through this snapshot.
     *
     *  The returned object owns a reference to the snapshot, so it is safe to
     *  hand to an Importer that outlives the local snapshot variable.
     */
    std::unique_ptr<IOSystem> CreateIOSystem() const;

    /** @brief Resolves one material texture slot through this snapshot.
     *
     *  Embedded references ("*0") are returned unchanged because they refer
     *  to aiScene::mTextures rather than an external file. Missing external
     *  references yield an empty string.
     */
    std::string ResolveMaterialTexture(const aiMaterial &material, aiTextureType type, unsigned int index) const;

    /** @brief Validates material texture and animation target references.
     *
     *  Material texture paths are resolved through this snapshot. Animation
     *  channels are checked against the node tree and mesh animation names
     *  against aiScene::mMeshes. The report is bounded by the snapshot's
     *  resource limit and never dereferences null/inconsistent scene data.
     */
    HotReloadReferenceReport ValidateSceneReferences(const aiScene &scene) const;

private:
    friend class HotReloadManager;
    friend struct HotReloadState;

    struct Impl;
    explicit HotReloadSnapshot(std::shared_ptr<const Impl> impl);

    std::shared_ptr<const Impl> mImpl;
};

using HotReloadSnapshotPtr = std::shared_ptr<const HotReloadSnapshot>;

// ---------------------------------------------------------------------------
/** @brief One isolated, concurrently writable update transaction.
 *
 *  A transaction stages into a private directory. It does not affect the
 *  active snapshot until Commit() succeeds. Stage()/StageFile() may be called
 *  concurrently from multiple download threads; destruction without Commit()
 *  aborts the transaction and removes the staging directory.
 */
class ASSIMP_API HotReloadTransaction {
public:
    ~HotReloadTransaction();

    HotReloadTransaction(const HotReloadTransaction &) = delete;
    HotReloadTransaction &operator=(const HotReloadTransaction &) = delete;

    /** @brief Stages a memory buffer under a logical path. */
    bool Stage(const std::string &logicalPath, const void *data, size_t size, std::string *error = nullptr);

    /** @brief Stages a text buffer under a logical path. */
    bool StageText(const std::string &logicalPath, const std::string &text, std::string *error = nullptr);

    /** @brief Copies a single file from disk into the transaction. */
    bool StageFile(const std::string &logicalPath, const std::string &sourceFile, std::string *error = nullptr);

    /** @brief Recursively stages a directory.
     *
     *  `logicalPrefix` is prepended to every relative file path. Symlinks and
     *  non-regular files are skipped. The operation is bounded by the same
     *  resource and byte budgets as Stage().
     */
    bool StageDirectory(const std::string &sourceDirectory, const std::string &logicalPrefix = std::string(), std::string *error = nullptr);

    /** @brief Materializes and atomically activates the staged resources.
     *
     *  On failure the active snapshot is unchanged, the transaction enters
     *  Failed and the candidate directory is removed. On success the
     *  transaction enters Active.
     */
    bool Commit(std::string *error = nullptr);

    /** @brief Aborts the transaction and removes all staged data. */
    void Abort() AI_NO_EXCEPT;

    HotReloadPhase GetPhase() const AI_NO_EXCEPT;
    uint64_t GetStagedBytes() const;
    uint32_t GetStagedResourceCount() const;
    std::string GetVersionTag() const;

private:
    friend class HotReloadManager;

    struct Impl;
    explicit HotReloadTransaction(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> mImpl;
};

// ---------------------------------------------------------------------------
/** @brief Imported scene pinned to the snapshot it was loaded from. */
class ASSIMP_API HotReloadScene {
public:
    ~HotReloadScene();

    HotReloadScene(const HotReloadScene &) = delete;
    HotReloadScene &operator=(const HotReloadScene &) = delete;

    /** @brief Scene owned by this handle; valid for the handle's lifetime. */
    const aiScene *GetScene() const AI_NO_EXCEPT;

    /** @brief Snapshot that produced the scene. */
    HotReloadSnapshotPtr GetSnapshot() const AI_NO_EXCEPT;

    /** @brief Resolves a material texture against the pinned snapshot. */
    std::string ResolveMaterialTexture(const aiMaterial &material, aiTextureType type, unsigned int index) const;

private:
    friend class HotReloadManager;

    struct Impl;
    explicit HotReloadScene(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> mImpl;
};

// ---------------------------------------------------------------------------
/** @brief Owns the active version, staging area and bounded rollback history.
 *
 *  Read paths (AcquireSnapshot, Snapshot::Resolve, Snapshot::Read,
 *  HotReloadScene accessors) never wait for downloads or commit preparation.
 *  A commit builds its candidate outside the active-snapshot lock and only
 *  swaps one shared pointer under an exclusive lock.
 */
class ASSIMP_API HotReloadManager {
public:
    explicit HotReloadManager(HotReloadOptions options = HotReloadOptions());
    ~HotReloadManager();

    HotReloadManager(const HotReloadManager &) = delete;
    HotReloadManager &operator=(const HotReloadManager &) = delete;

    /** @brief Creates the storage layout and loads the baseline snapshot. */
    bool Initialize(std::string *error = nullptr);

    bool IsInitialized() const AI_NO_EXCEPT;

    /** @brief Returns the current immutable active snapshot. */
    HotReloadSnapshotPtr AcquireSnapshot() const;

    /** @brief Starts an isolated update transaction. */
    std::unique_ptr<HotReloadTransaction> BeginUpdate(const std::string &versionTag, std::string *error = nullptr);

    /** @brief Convenience: stage a complete directory and commit it. */
    bool ApplyUpdateFromDirectory(const std::string &sourceDirectory, const std::string &versionTag, std::string *error = nullptr);

    /** @brief Restores the most recently retained previous snapshot. */
    bool Rollback(std::string *error = nullptr);

    /** @brief Drops retained rollback snapshots and returns the removed count.
     *
     *  Version directories are deleted as soon as the last snapshot using
     *  them is released. The active snapshot is never dropped.
     */
    size_t DropRollbackHistory();

    bool CanRollback() const;

    /** @brief Imports a logical asset and pins it to the active snapshot. */
    std::unique_ptr<HotReloadScene> LoadScene(const std::string &logicalPath, unsigned int flags = 0, std::string *error = nullptr);

    HotReloadStatus GetStatus() const;

    uint64_t GetActiveGeneration() const;
    std::string GetActiveVersionTag() const;
    std::string GetStorageDirectory() const;

private:
    struct Impl;
    std::shared_ptr<Impl> mImpl;
};

} // namespace Assimp

#endif // AI_HOT_RELOAD_MANAGER_H_INC
