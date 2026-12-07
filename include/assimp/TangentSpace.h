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

/** @file TangentSpace.h
 *  @brief Fast UV-derivative tangent/bitangent reconstruction, chirality
 *         checks and the per-vertex tangent-space report table.
 */
#pragma once
#ifndef AI_TANGENTSPACE_H_INC
#define AI_TANGENTSPACE_H_INC

#include <assimp/mesh.h>

#include <cstdint>
#include <string>
#include <vector>

struct aiScene;

namespace Assimp {

/// Chirality of a TBN frame relative to its vertex normal.
enum class TangentHandedness : int {
    /// The frame could not be classified.
    Unknown = 0,
    /// @f$ \mathbf B = +(\mathbf N \times \mathbf T) @f$.
    Positive = 1,
    /// @f$ \mathbf B = -(\mathbf N \times \mathbf T) @f$, typically caused by mirrored UVs.
    Negative = -1
};

/// Where a table row's tangent space came from.
enum class TangentSource : unsigned int {
    Unknown = 0,
    /// Tangent and bitangent were already stored in the mesh.
    Imported = 1,
    /// The complete basis was reconstructed from UV derivatives.
    Reconstructed = 2,
    /// Missing or incompatible imported vectors were replaced/corrected.
    Corrected = 3,
    /// No valid UV/geometry triangle contributed to this vertex.
    Degenerate = 4
};

/// Machine-readable tangent-space validation codes.
enum class TangentIssueCode : unsigned int {
    None = 0,
    InvalidScene,
    InvalidMesh,
    MissingPositions,
    MissingUVChannel,
    MissingNormals,
    InvalidIndex,
    TooFewIndices,
    UVDegenerate,
    MirroredUV,
    ZeroAreaTriangle,
    InvalidTangent,
    InvalidBitangent,
    NonOrthogonalFrame,
    ChiralityMismatch,
    MixedChirality,
    UnsupportedPrimitive
};

enum class TangentIssueSeverity : unsigned int {
    Info = 0,
    Warning = 1,
    Error = 2
};

/// Processing policy used by TangentSpaceService::Rebuild*.
enum class TangentPolicy : unsigned int {
    /// Analyze and report only; the aiMesh is not modified.
    ValidateOnly = 0,
    /// Fill missing/invalid vectors and correct incompatible chirality.
    RepairCompatible = 1,
    /// Recompute every tangent and bitangent from the selected UV channel.
    ReconstructAll = 2
};

/// Configuration for tangent-space reconstruction and validation.
struct TangentSpaceOptions {
    /// UV channel used for UV derivatives.
    unsigned int uvChannel = 0;

    /// Numerical epsilon used for vector normalization and alignment checks.
    ai_real directionEpsilon = static_cast<ai_real>(1e-5);

    /// Relative determinant threshold for collinear/degenerate UV triangles.
    ai_real uvDegenerateEpsilon = static_cast<ai_real>(1e-12);

    /// Relative cross-product threshold for zero-area geometry triangles.
    ai_real zeroAreaEpsilon = static_cast<ai_real>(1e-12);

    /// Minimum dot product for an imported tangent to be considered aligned.
    ai_real tangentAlignment = static_cast<ai_real>(0.9);

    /// Rebuild policy. ValidateScene always behaves as ValidateOnly.
    TangentPolicy policy = TangentPolicy::RepairCompatible;

    /// Build the per-vertex mesh/tangent/bitangent/chirality/source table.
    bool buildTable = true;

    /// Flip/correct bitangents when UV-derived chirality disagrees.
    bool correctChirality = true;
};

/// One row of the required mesh-tangent-bitangent-chirality-source table.
struct TangentSpaceRow {
    /// Index of the owning aiMesh in aiScene::mMeshes.
    unsigned int meshIndex = 0;

    /// Index of the owning vertex in aiMesh::mVertices.
    unsigned int vertexIndex = 0;

    /// Unit tangent pointing along the positive U derivative when known.
    aiVector3D tangent;

    /// Unit bitangent consistent with the reported chirality and normal.
    aiVector3D bitangent;

    /// Numeric chirality: +1, -1, or 0 for unknown/degenerate rows.
    ai_real chirality = 0;

    /// Classified chirality.
    TangentHandedness handedness = TangentHandedness::Unknown;

    /// Provenance of the vectors in this row.
    TangentSource source = TangentSource::Unknown;

    /// True when the row contains a finite, normalized, usable frame.
    bool valid = false;
};

/// Required mesh/tangent/bitangent/chirality/source table, ordered by mesh
/// index and then vertex index.
using TangentSpaceTable = std::vector<TangentSpaceRow>;

/// A single inconsistent or degenerate tangent-space condition.
struct TangentSpaceIssue {
    TangentIssueCode code = TangentIssueCode::None;
    TangentIssueSeverity severity = TangentIssueSeverity::Warning;
    unsigned int meshIndex = 0;
    unsigned int faceIndex = static_cast<unsigned int>(-1);
    unsigned int vertexIndex = static_cast<unsigned int>(-1);
    ai_real expectedChirality = 0;
    ai_real actualChirality = 0;
    std::string message;
};

/// Aggregate counters for a scene or mesh report.
struct TangentSpaceStatistics {
    unsigned int meshes = 0;
    unsigned int vertices = 0;
    unsigned int faces = 0;
    unsigned int triangles = 0;
    unsigned int uvDegenerateTriangles = 0;
    unsigned int mirroredUVTriangles = 0;
    unsigned int zeroAreaTriangles = 0;
    unsigned int missingNormalVertices = 0;
    unsigned int importedTangentVertices = 0;
    unsigned int reconstructedVertices = 0;
    unsigned int correctedVertices = 0;
    unsigned int degenerateVertices = 0;
    unsigned int chiralityMismatches = 0;
    unsigned int mixedChiralityVertices = 0;
    unsigned int invalidTangentVertices = 0;
};

/// Report containing the flat tangent-space table and all diagnostics.
struct ASSIMP_API TangentSpaceReport {
    /// Flat table ordered by mesh index and vertex index.
    TangentSpaceTable table;

    /// Structured inconsistency report.
    std::vector<TangentSpaceIssue> issues;

    /// Aggregate counts.
    TangentSpaceStatistics statistics;

    /// Wall-clock time spent in the UV/geometry reconstruction pass.
    double elapsedMilliseconds = 0.0;

    /// False when the input scene/mesh pointer or essential arrays are invalid.
    bool inputValid = true;

    /// @return True if at least one Error-severity issue was recorded.
    bool HasErrors() const;

    /// @return True if at least one Warning-severity issue was recorded.
    bool HasWarnings() const;

    /// Find one table row by mesh and vertex index, or nullptr.
    const TangentSpaceRow *FindRow(unsigned int meshIndex, unsigned int vertexIndex) const;

    /// Render a compact human-readable report, including the table header.
    std::string ToString() const;

    /// Clear all report contents.
    void Clear();
};

/// Fast tangent-space reconstruction and chirality validation service.
///
/// The implementation is O(V + F), uses no spatial sort or per-triangle
/// heap allocation in the hot loop, and is intended for million-vertex meshes.
class ASSIMP_API TangentSpaceService {
public:
    /// Validate every mesh without modifying the scene.
    static TangentSpaceReport ValidateScene(const aiScene &scene, const TangentSpaceOptions &options = {});

    /// Reconstruct and/or repair every mesh according to @p options.
    static TangentSpaceReport RebuildScene(aiScene &scene, const TangentSpaceOptions &options = {});

    /// Validate one mesh without modifying it.
    static TangentSpaceReport ValidateMesh(const aiMesh &mesh, unsigned int meshIndex = 0,
            const TangentSpaceOptions &options = {});

    /// Reconstruct and/or repair one mesh according to @p options.
    static TangentSpaceReport RebuildMesh(aiMesh &mesh, unsigned int meshIndex = 0,
            const TangentSpaceOptions &options = {});
};

} // namespace Assimp

#endif // AI_TANGENTSPACE_H_INC
