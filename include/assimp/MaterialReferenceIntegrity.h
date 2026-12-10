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
  contributors may be used to endorse or promote products derived
  from this software without specific prior written permission.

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

/** @file MaterialReferenceIntegrity.h
 *  @brief Material texture reference integrity checks for the import pipeline.
 *
 *  External assets frequently ship materials that point at texture files which
 *  were never delivered. The importer still succeeds and the rendered model
 *  then falls back to a black material, which is easily misread as an export
 *  tool failure. This component walks every material texture reference of an
 *  imported #aiScene and reports, with exact coordinates
 *  (material index/name, texture semantic, slot and property key plus the
 *  raw and resolved paths), the four reference classes the asset pipeline
 *  cares about:
 *
 *    - complete references: the target file exists or the embedded texture
 *      index is valid;
 *    - missing textures: external path or embedded index cannot be resolved;
 *    - cyclic references: bounded graph walks detect reference cycles;
 *    - duplicate references: the same normalized target is declared at
 *      multiple material/slot locations (or a graph node/id is repeated).
 *
 *  The same bounded engine validates a generic #MaterialReferenceGraph for
 *  reference chains and alias indirection that do not map onto aiMaterial
 *  properties.
 *
 *  The component is defensive by contract: malformed/forged paths, inflated
 *  string lengths, null arrays, corrupted counts, very long chains and an
 *  oversized reference index never crash the caller, never read outside the
 *  input buffers and never allocate without a hard cap. Every rejection is
 *  observable through the returned #MaterialReferenceReport (and, when used
 *  through #Assimp::Importer, through the logger and
 *  #Assimp::Importer::GetMaterialReferenceReport).
 *
 *  All entry points are pure functions of their arguments: no mutable global
 *  state is touched, so several threads may validate distinct scenes (or the
 *  same const scene) concurrently. The optional existence probe is the only
 *  collaborator and must itself be thread-safe; the IOSystem-backed probe
 *  used by the importer is stateless.
 */
#pragma once
#ifndef AI_MATERIAL_REFERENCE_INTEGRITY_H_INC
#define AI_MATERIAL_REFERENCE_INTEGRITY_H_INC

#include <assimp/defs.h>
#include <assimp/material.h>

#include <cstdint>
#include <string>
#include <vector>

struct aiScene;

namespace Assimp {

class IOSystem;

// ---------------------------------------------------------------------------
/** @brief Kind of a reference declaration. */
enum class MaterialReferenceKind : unsigned char {
    /** @brief An external texture file path ("textures/diffuse.png"). */
    TextureFile = 0,
    /** @brief An embedded texture reference ("*0" indexing aiScene::mTextures). */
    EmbeddedTexture = 1,
    /** @brief A graph edge/link to another reference node (chain/alias). */
    GraphLink = 2
};

// ---------------------------------------------------------------------------
/** @brief Stable classification of an integrity finding.
 *
 *  The numeric values are part of the API surface used by callers and tests;
 *  append new kinds only at the end.
 */
enum class MaterialReferenceIssueKind : unsigned short {
    /** @brief No problem; used as a sentinel by lookup helpers. */
    NoIssue = 0,
    /** @brief A texture file or embedded texture target cannot be resolved. */
    MissingTexture = 1,
    /** @brief A reference chain contains a cycle. */
    CyclicReference = 2,
    /** @brief The same normalized target/reference id is declared more than once. */
    DuplicateReference = 3,
    /** @brief A reference value is empty or whitespace only. */
    EmptyReference = 4,
    /** @brief A path/string is malformed or forged (bad encoding, NUL, too long). */
    MalformedReference = 5,
    /** @brief A reference chain exceeds the configured depth cap. */
    ChainTooLong = 6,
    /** @brief The reference index reached its hard entry cap. */
    IndexCapacityExceeded = 7,
    /** @brief The scene/graph structure is inconsistent or corrupted. */
    CorruptedAsset = 8,
    /** @brief The detailed issue vector reached its cap; counters stay exact. */
    ReportCapacityExceeded = 9,
    /** @brief A graph link points at an unknown node id. */
    MissingReferenceTarget = 10
};

// ---------------------------------------------------------------------------
/** @brief Severity of a finding, used for logging and caller filtering. */
enum class MaterialReferenceSeverity : unsigned char {
    /** @brief Informational, e.g. a shared texture referenced from many materials. */
    Info = 0,
    /** @brief A real integrity problem that should be acted on (missing etc.). */
    Warning = 1,
    /** @brief The reference graph/index is untrustworthy or a hard cap was hit. */
    Error = 2
};

// ---------------------------------------------------------------------------
/** @brief Exact source location of one reference declaration.
 *
 *  Every field is a bounded copy owned by the report; the structure never
 *  references the imported scene after the call returns.
 */
struct ASSIMP_API MaterialReferenceLocation {
    /** @brief Material index inside aiScene::mMaterials; UINT32_MAX when n/a. */
    uint32_t materialIndex = UINT32_MAX;
    /** @brief Material name (aiMaterial::GetName), empty when unavailable. */
    std::string materialName;
    /** @brief Texture semantic (aiMaterialProperty::mSemantic). */
    aiTextureType textureType = aiTextureType_NONE;
    /** @brief Texture slot index (aiMaterialProperty::mIndex). */
    uint32_t textureSlot = 0;
    /** @brief Material property key, normally "$tex.file". */
    std::string propertyKey;
    /** @brief Human readable semantic name, e.g. "diffuse". */
    std::string propertySemantic;
    /** @brief 0-based ordinal of the declaration in scan order. */
    uint32_t ordinal = 0;
    /** @brief The reference text exactly as stored (safe-copied, length capped). */
    std::string rawReference;
    /** @brief Normalized index key / resolved filesystem path / embedded key. */
    std::string resolvedTarget;
    /** @brief Rendered chain path for cycle/chain findings ("a -> b -> a"). */
    std::string chainPath;
};

// ---------------------------------------------------------------------------
/** @brief One integrity finding with its primary location and peers. */
struct ASSIMP_API MaterialReferenceIssue {
    /** @brief Stable finding kind. */
    MaterialReferenceIssueKind kind = MaterialReferenceIssueKind::NoIssue;
    /** @brief Finding severity. */
    MaterialReferenceSeverity severity = MaterialReferenceSeverity::Warning;
    /** @brief Human readable, self-contained description (English, log safe). */
    std::string message;
    /** @brief Primary declaration site. */
    MaterialReferenceLocation location;
    /** @brief Other sites involved: duplicate peers or cycle nodes. */
    std::vector<MaterialReferenceLocation> related;
};

// ---------------------------------------------------------------------------
/** @brief Hard resource budgets for one validation run.
 *
 *  The four `kHard*` constants are compile-time ceilings. Caller supplied
 *  values are clamped into `[1, kHard*]`, so no configuration can make the
 *  component allocate or traverse without a bound.
 */
struct ASSIMP_API MaterialReferenceLimits {
    static constexpr uint32_t kHardMaxIndexEntries = 1000000u;
    static constexpr uint32_t kHardMaxChainDepth = 4096u;
    static constexpr uint32_t kHardMaxPathBytes = 65536u;
    static constexpr uint32_t kHardMaxIssues = 100000u;
    /** @brief Maximum number of entries in the reference index (memory cap). */
    uint32_t maxIndexEntries = 65536u;
    /** @brief Maximum reference-chain depth walked before ChainTooLong. */
    uint32_t maxChainDepth = 256u;
    /** @brief Maximum accepted reference string length in bytes. */
    uint32_t maxPathBytes = 4096u;
    /** @brief Maximum number of detailed issues retained in the report. */
    uint32_t maxIssues = 10000u;
};

// ---------------------------------------------------------------------------
/** @brief Options for a validation run. */
struct ASSIMP_API MaterialReferenceOptions {
    /** @brief Resource budgets (clamped to the hard ceilings). */
    MaterialReferenceLimits limits;
    /** @brief Directory of the source asset; relative paths resolve against it. */
    std::string baseDirectory;
    /** @brief Probe external paths on disk (requires a probe/IOSystem). */
    bool checkFileSystem = true;
    /** @brief Validate "*N" references against aiScene::mTextures. */
    bool checkEmbedded = true;
    /** @brief Build the index and run duplicate/cycle analysis. */
    bool detectDuplicates = true;
    /** @brief Run bounded cycle/chain analysis on link edges. */
    bool detectCycles = true;
    /** @brief Emit DuplicateReference findings (the index still tracks them). */
    bool reportDuplicates = true;
    /** @brief Severity assigned to duplicate findings. */
    MaterialReferenceSeverity duplicateSeverity = MaterialReferenceSeverity::Info;
};

// ---------------------------------------------------------------------------
/** @brief Existence probe for resolved texture targets.
 *
 *  Implementations must be safe to call concurrently. The importer supplies
 *  an adapter over #Assimp::IOSystem; tests supply an in-memory set.
 */
class ASSIMP_API MaterialReferenceExistenceProbe {
public:
    virtual ~MaterialReferenceExistenceProbe() = default;

    /** @brief Returns true when @p resolvedPath identifies an available target. */
    virtual bool Exists(const std::string &resolvedPath) const = 0;
};

// ---------------------------------------------------------------------------
/** @brief Result of a material reference integrity validation.
 *
 *  Counters are exact even when the detailed @ref issues vector is truncated
 *  by the issue cap.
 */
struct ASSIMP_API MaterialReferenceReport {
    /** @brief Detailed findings, at most options.limits.maxIssues entries. */
    std::vector<MaterialReferenceIssue> issues;
    /** @brief Every reference declaration seen, including rejected ones. */
    uint64_t referencesSeen = 0;
    /** @brief Entries actually inserted into the bounded index. */
    uint64_t referencesIndexed = 0;
    /** @brief Number of normalized keys with multiple declarations. */
    uint64_t duplicateGroups = 0;
    /** @brief Number of extra declarations participating in duplicates. */
    uint64_t duplicateOccurrences = 0;
    /** @brief Missing texture targets plus dangling graph links. */
    uint64_t missingReferences = 0;
    /** @brief Cycles detected. */
    uint64_t cycles = 0;
    /** @brief Chains stopped by the depth cap. */
    uint64_t chainTruncations = 0;
    /** @brief Declarations rejected for empty/malformed/over-cap input. */
    uint64_t rejectedReferences = 0;
    /** @brief True when the index entry cap was reached. */
    bool indexCapped = false;
    /** @brief True when the detailed issue cap was reached. */
    bool reportCapped = false;
    /** @brief True when the scene/graph failed structural validation. */
    bool corrupted = false;

    /** @brief True when no finding with severity Warning or Error was recorded. */
    bool AllResolved() const;
    /** @brief True when at least one Error-severity finding was recorded. */
    bool HasErrors() const;
    /** @brief Number of findings of the given kind. */
    size_t Count(MaterialReferenceIssueKind kind) const;
    /** @brief First finding of the given kind, or nullptr. */
    const MaterialReferenceIssue *Find(MaterialReferenceIssueKind kind) const;
};

// ---------------------------------------------------------------------------
/** @brief One node of a generic reference graph (chain/alias input).
 *
 *  A node with @ref kind == GraphLink and a non-empty @ref target is a directed
 *  edge to the node whose @ref id equals target. TextureFile nodes are leaves
 *  carrying a path; EmbeddedTexture nodes carry an "*N" reference.
 */
struct ASSIMP_API MaterialReferenceNodeInput {
    /** @brief Unique index key of this node within one graph run. */
    std::string id;
    /** @brief Node kind. */
    MaterialReferenceKind kind = MaterialReferenceKind::GraphLink;
    /** @brief Edge target node id, or a filesystem/embedded reference value. */
    std::string target;
    /** @brief Declaration location used for precise findings. */
    MaterialReferenceLocation location;
};

// ---------------------------------------------------------------------------
/** @brief Generic bounded reference graph input. */
struct ASSIMP_API MaterialReferenceGraphInput {
    /** @brief Graph nodes in declaration order. */
    std::vector<MaterialReferenceNodeInput> nodes;
    /** @brief Validation options (budgets and switches). */
    MaterialReferenceOptions options;
};

// ---------------------------------------------------------------------------
/** @brief Validate every material texture reference of an imported scene.
 *
 *  This is the entry point the import pipeline calls after preprocessing.
 *  It never throws on malformed/corrupt input: structural problems are
 *  returned as @ref MaterialReferenceIssueKind::CorruptedAsset findings.
 *
 *  @param scene   Imported scene; may be nullptr (a CorruptedAsset report).
 *  @param options Budgets, base directory and analysis switches.
 *  @param probe   Optional existence probe; when nullptr external paths are
 *                 normalized/indexed but not checked on disk.
 *  @return A complete report with precise per-reference locations.
 */
ASSIMP_API MaterialReferenceReport ValidateMaterialReferences(
        const aiScene *scene,
        const MaterialReferenceOptions &options = MaterialReferenceOptions{},
        const MaterialReferenceExistenceProbe *probe = nullptr);

// ---------------------------------------------------------------------------
/** @brief Scene validation with an Assimp IOSystem-backed existence probe.
 *
 *  Relative references are lexicaly resolved against @p baseDirectory and
 *  then probed through @p io. When @p io is nullptr no filesystem probing is
 *  performed.
 */
ASSIMP_API MaterialReferenceReport ValidateMaterialReferencesWithIOSystem(
        const aiScene *scene,
        const std::string &baseDirectory,
        IOSystem *io,
        const MaterialReferenceOptions &options = MaterialReferenceOptions{});

// ---------------------------------------------------------------------------
/** @brief Validate a generic reference graph for cycles, long chains,
 *  duplicate ids and dangling links using the same bounded engine.
 */
ASSIMP_API MaterialReferenceReport ValidateMaterialReferenceGraph(
        const MaterialReferenceGraphInput &graph);

// ---------------------------------------------------------------------------
/** @brief Lexically normalize a reference path without touching the filesystem.
 *
 *  Both '/' and '\\' are treated as separators, '.' and '..' segments are
 *  resolved and the result uses '/' separators. Relative @p raw values are
 *  joined with @p baseDirectory. The result is always bounded by the
 *  component's hard path ceiling.
 */
ASSIMP_API std::string NormalizeMaterialReferencePath(
        const std::string &raw,
        const std::string &baseDirectory);

// ---------------------------------------------------------------------------
/** @brief Parse an embedded texture reference ("*0", "*12").
 *  @return true and the index when @p raw is a decimal embedded reference.
 */
ASSIMP_API bool ParseEmbeddedMaterialReference(const std::string &raw, uint32_t &embeddedIndex);

// ---------------------------------------------------------------------------
/** @brief Stable string names for findings and log output. */
ASSIMP_API const char *MaterialReferenceIssueKindToString(MaterialReferenceIssueKind kind);
ASSIMP_API const char *MaterialReferenceSeverityToString(MaterialReferenceSeverity severity);

} // namespace Assimp

#endif // AI_MATERIAL_REFERENCE_INTEGRITY_H_INC
