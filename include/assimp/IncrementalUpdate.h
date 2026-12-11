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

/** @file IncrementalUpdate.h
 *  @brief Build and apply verified incremental resource packages.
 *
 *  The update unit is a complete resource tree (models, materials, textures,
 *  animation data, metadata). A patch records the exact target manifest and
 *  only carries data that cannot be reused from the installed base version.
 *  Applying a patch materializes every target resource into a separate
 *  directory, verifies size and SHA-256 for every path, removes resources that
 *  are not part of the target manifest, and never writes into the base tree.
 *
 *  Interrupted applies leave a journal next to the target directory. Calling
 *  ApplyPatch again resumes at the first operation whose file has not been
 *  verified, so already completed operations are not downloaded or written
 *  again. The final target tree is byte-for-byte equivalent to a full package.
 */
#pragma once
#ifndef AI_INCREMENTAL_UPDATE_H_INC
#define AI_INCREMENTAL_UPDATE_H_INC

#include <assimp/defs.h>

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Assimp {

/** @brief SHA-256 digest used by resource manifests and patch integrity checks. */
using Sha256Digest = std::array<uint8_t, 32>;

/** @brief Converts a digest to lowercase hexadecimal. */
ASSIMP_API std::string Sha256ToHex(const Sha256Digest &digest);

/** @brief Parses a 64 character hexadecimal SHA-256 digest. */
ASSIMP_API bool Sha256FromHex(const std::string &hex, Sha256Digest &digest) AI_NO_EXCEPT;

/** @brief One regular file in a resource tree. */
struct ASSIMP_API IncrementalResource {
    /** @brief Canonical logical path. Separators are always '/'. */
    std::string path;
    /** @brief File size in bytes. */
    uint64_t size = 0;
    /** @brief SHA-256 of the file contents. */
    Sha256Digest sha256{};

    bool operator==(const IncrementalResource &other) const {
        return path == other.path && size == other.size && sha256 == other.sha256;
    }

    bool operator!=(const IncrementalResource &other) const {
        return !(*this == other);
    }
};

/** @brief Hard ceilings for manifests, files and packages.
 *
 *  Caller supplied values are clamped to the hard ranges, so a malformed
 *  patch or hostile directory cannot make the updater allocate or scan
 *  without a bound.
 */
struct ASSIMP_API IncrementalUpdateLimits {
    static constexpr uint32_t kHardMaxResources = 1000000u;
    static constexpr uint64_t kHardMaxFileBytes = 16ull * 1024ull * 1024ull * 1024ull;
    static constexpr uint64_t kHardMaxPackageBytes = 32ull * 1024ull * 1024ull * 1024ull;
    static constexpr uint32_t kHardMaxPathBytes = 65535u;
    static constexpr uint32_t kHardMinBlockSize = 4096u;
    static constexpr uint32_t kHardMaxBlockSize = 4u * 1024u * 1024u;

    /** @brief Maximum resources in one base or target tree. */
    uint32_t maxResources = 262144u;
    /** @brief Maximum size of a single resource file. */
    uint64_t maxFileBytes = 8ull * 1024ull * 1024ull * 1024ull;
    /** @brief Maximum accepted patch file size. */
    uint64_t maxPackageBytes = 8ull * 1024ull * 1024ull * 1024ull;
    /** @brief Maximum accepted logical path length in bytes. */
    uint32_t maxPathBytes = 4096u;
};

/** @brief Patch construction policy. */
struct ASSIMP_API IncrementalPatchBuildOptions {
    IncrementalUpdateLimits limits;

    /** @brief Block size used for changed-file delta matching.
     *
     *  Clamped to [kHardMinBlockSize, kHardMaxBlockSize].
     */
    uint32_t blockSize = 64u * 1024u;

    /** @brief Absolute patch size budget. Zero disables this budget. */
    uint64_t packageBudgetBytes = 0;

    /** @brief Patch size budget relative to the full target tree.
     *
     *  Values <= 0 disable the relative budget. A value of 0.25 means the
     *  patch may consume at most 25 percent of the full package size.
     */
    double packageBudgetRatio = 0.30;

    /** @brief Reject the build if the accepted size budget is exceeded.
     *
     *  When false the patch is still written and the report records
     *  withinBudget == false. Hard limits are always enforced.
     */
    bool enforceBudget = false;
};

/** @brief Result of IncrementalUpdate::BuildPatch. */
struct ASSIMP_API IncrementalPatchBuildReport {
    bool success = false;
    bool withinBudget = true;

    uint64_t fullPackageBytes = 0;
    uint64_t patchBytes = 0;
    uint64_t budgetBytes = UINT64_MAX;
    uint64_t payloadBytes = 0;
    uint64_t reusedBytes = 0;
    uint64_t changedBytes = 0;

    uint32_t targetResources = 0;
    uint32_t addedFiles = 0;
    uint32_t modifiedFiles = 0;
    uint32_t deletedFiles = 0;
    uint32_t unchangedFiles = 0;
    uint32_t operationCount = 0;

    std::string baseManifestHash;
    std::string targetManifestHash;
    std::string error;
};

/** @brief Resume and verification policy for applying a patch. */
struct ASSIMP_API IncrementalPatchApplyOptions {
    IncrementalUpdateLimits limits;

    /** @brief Directory for the resume journal.
     *
     *  Empty means targetDirectory + ".aipk-state". The journal is outside the
     *  target tree so the target tree contains only resources from the patch.
     */
    std::string stateDirectory;

    /** @brief Stable transaction identifier. Empty derives it from the patch. */
    std::string transactionId;

    /** @brief Verify every base file against the patch base manifest hash. */
    bool verifyBaseManifest = true;

    /** @brief Verify the complete target tree before reporting success. */
    bool verifyTargetAfterApply = true;

    /** @brief Hard-link unchanged base files, falling back to copying. */
    bool linkUnchangedFiles = true;

    /** @brief Remove files in the target tree that are not in the manifest. */
    bool pruneExtraFiles = true;

    /** @brief Test hook: stop after this many newly completed operations. */
    uint32_t interruptAfterCompletedOperations = UINT32_MAX;

    /** @brief Test hook: stop after this many payload bytes in one file. */
    uint64_t interruptAfterPayloadBytes = UINT64_MAX;

    /** @brief Optional progress callback. Return false to request a clean stop. */
    std::function<bool(uint32_t completed, uint32_t total)> progress;
};

/** @brief Result of IncrementalUpdate::ApplyPatch. */
struct ASSIMP_API IncrementalPatchApplyReport {
    bool success = false;
    bool interrupted = false;
    bool resumed = false;
    bool alreadyApplied = false;
    bool baseVerified = false;

    uint32_t totalOperations = 0;
    uint32_t completedOperations = 0;
    uint32_t skippedOperations = 0;

    uint64_t filesLinked = 0;
    uint64_t filesCopied = 0;
    uint64_t filesReconstructed = 0;
    uint64_t filesRemoved = 0;
    uint64_t bytesWritten = 0;
    uint64_t bytesReadFromBase = 0;

    std::string baseManifestHash;
    std::string targetManifestHash;
    std::string error;
};

/** @brief Incremental package builder, applier and verifier. */
class ASSIMP_API IncrementalUpdate {
public:
    /** @brief Builds a patch that transforms baseDirectory into targetDirectory.
     *
     *  Unchanged files become zero-payload copy operations. Changed files use
     *  block-level base references plus literal blocks, and are switched to a
     *  whole-file literal when that is smaller. Deleted paths are recorded so
     *  an in-place target can be pruned to the exact target manifest.
     *
     *  @return true when a valid patch was written. When enforceBudget is true
     *          and the patch misses the accepted size budget, the partial
     *          output is removed and false is returned.
     */
    static bool BuildPatch(
            const std::string &baseDirectory,
            const std::string &targetDirectory,
            const std::string &patchPath,
            const IncrementalPatchBuildOptions &options,
            IncrementalPatchBuildReport &report);

    /** @brief Applies or resumes a patch into targetDirectory.
     *
     *  The base tree is read-only. A successful call leaves targetDirectory
     *  containing exactly the target manifest, with every file verified by
     *  size and SHA-256. On failure or interruption the base tree is unchanged
     *  and the journal allows a later call to resume.
     */
    static bool ApplyPatch(
            const std::string &patchPath,
            const std::string &baseDirectory,
            const std::string &targetDirectory,
            const IncrementalPatchApplyOptions &options,
            IncrementalPatchApplyReport &report);

    /** @brief Verifies targetDirectory against the manifest embedded in a patch. */
    static bool VerifyTargetDirectory(
            const std::string &patchPath,
            const std::string &targetDirectory,
            const IncrementalUpdateLimits &limits,
            std::vector<std::string> &issues,
            std::string &error);

    /** @brief Hashes one regular file. */
    static bool HashFile(
            const std::string &path,
            uint64_t &size,
            Sha256Digest &digest,
            std::string &error);

    /** @brief Builds a sorted manifest and its canonical manifest hash. */
    static bool BuildManifest(
            const std::string &directory,
            uint32_t maxResources,
            std::vector<IncrementalResource> &manifest,
            Sha256Digest &manifestHash,
            uint64_t &totalBytes,
            std::string &error);
};

} // namespace Assimp

#endif // AI_INCREMENTAL_UPDATE_H_INC
