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

#include <assimp/TangentSpace.h>

#include <assimp/scene.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <utility>
#include <vector>

namespace Assimp {

namespace {

constexpr unsigned int kInvalidIndex = static_cast<unsigned int>(-1);

bool IsFiniteVector(const aiVector3D &value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

int SignReal(ai_real value) {
    if (value > static_cast<ai_real>(0)) return 1;
    if (value < static_cast<ai_real>(0)) return -1;
    return 0;
}

aiVector3D SafeNormalized(aiVector3D value, ai_real epsilon) {
    if (!IsFiniteVector(value) || value.SquareLength() <= epsilon * epsilon) {
        return aiVector3D(0, 0, 0);
    }
    return value.NormalizeSafe();
}

aiVector3D MakePerpendicular(const aiVector3D &normal, ai_real epsilon) {
    const aiVector3D reference = std::abs(normal.z) < static_cast<ai_real>(0.9)
            ? aiVector3D(0, 0, 1)
            : aiVector3D(1, 0, 0);
    aiVector3D tangent = normal ^ reference;
    tangent = SafeNormalized(tangent, epsilon);
    if (!IsFiniteVector(tangent) || tangent.SquareLength() == 0) {
        tangent = SafeNormalized(normal ^ aiVector3D(0, 1, 0), epsilon);
    }
    return tangent;
}

TangentHandedness ToHandedness(ai_real chirality) {
    const int sign = SignReal(chirality);
    if (sign > 0) return TangentHandedness::Positive;
    if (sign < 0) return TangentHandedness::Negative;
    return TangentHandedness::Unknown;
}

const char *HandednessName(TangentHandedness handedness) {
    switch (handedness) {
    case TangentHandedness::Positive: return "positive";
    case TangentHandedness::Negative: return "negative";
    default: return "unknown";
    }
}

const char *SourceName(TangentSource source) {
    switch (source) {
    case TangentSource::Imported: return "imported";
    case TangentSource::Reconstructed: return "reconstructed";
    case TangentSource::Corrected: return "corrected";
    case TangentSource::Degenerate: return "degenerate";
    default: return "unknown";
    }
}

const char *IssueCodeName(TangentIssueCode code) {
    switch (code) {
    case TangentIssueCode::InvalidScene: return "invalid_scene";
    case TangentIssueCode::InvalidMesh: return "invalid_mesh";
    case TangentIssueCode::MissingPositions: return "missing_positions";
    case TangentIssueCode::MissingUVChannel: return "missing_uv_channel";
    case TangentIssueCode::MissingNormals: return "missing_normals";
    case TangentIssueCode::InvalidIndex: return "invalid_index";
    case TangentIssueCode::TooFewIndices: return "too_few_indices";
    case TangentIssueCode::UVDegenerate: return "uv_degenerate";
    case TangentIssueCode::MirroredUV: return "mirrored_uv";
    case TangentIssueCode::ZeroAreaTriangle: return "zero_area_triangle";
    case TangentIssueCode::InvalidTangent: return "invalid_tangent";
    case TangentIssueCode::InvalidBitangent: return "invalid_bitangent";
    case TangentIssueCode::NonOrthogonalFrame: return "non_orthogonal_frame";
    case TangentIssueCode::ChiralityMismatch: return "chirality_mismatch";
    case TangentIssueCode::MixedChirality: return "mixed_chirality";
    case TangentIssueCode::UnsupportedPrimitive: return "unsupported_primitive";
    default: return "none";
    }
}

void AddIssue(TangentSpaceReport &report, TangentIssueCode code, TangentIssueSeverity severity,
        unsigned int meshIndex, unsigned int faceIndex, unsigned int vertexIndex,
        ai_real expectedChirality, ai_real actualChirality, std::string message) {
    TangentSpaceIssue issue;
    issue.code = code;
    issue.severity = severity;
    issue.meshIndex = meshIndex;
    issue.faceIndex = faceIndex;
    issue.vertexIndex = vertexIndex;
    issue.expectedChirality = expectedChirality;
    issue.actualChirality = actualChirality;
    issue.message = std::move(message);
    report.issues.push_back(std::move(issue));
}

void MergeReport(TangentSpaceReport &destination, const TangentSpaceReport &source) {
    destination.table.insert(destination.table.end(), source.table.begin(), source.table.end());
    destination.issues.insert(destination.issues.end(), source.issues.begin(), source.issues.end());

    TangentSpaceStatistics &dst = destination.statistics;
    const TangentSpaceStatistics &src = source.statistics;
    dst.meshes += src.meshes;
    dst.vertices += src.vertices;
    dst.faces += src.faces;
    dst.triangles += src.triangles;
    dst.uvDegenerateTriangles += src.uvDegenerateTriangles;
    dst.mirroredUVTriangles += src.mirroredUVTriangles;
    dst.zeroAreaTriangles += src.zeroAreaTriangles;
    dst.missingNormalVertices += src.missingNormalVertices;
    dst.importedTangentVertices += src.importedTangentVertices;
    dst.reconstructedVertices += src.reconstructedVertices;
    dst.correctedVertices += src.correctedVertices;
    dst.degenerateVertices += src.degenerateVertices;
    dst.chiralityMismatches += src.chiralityMismatches;
    dst.mixedChiralityVertices += src.mixedChiralityVertices;
    dst.invalidTangentVertices += src.invalidTangentVertices;

    destination.elapsedMilliseconds += source.elapsedMilliseconds;
    destination.inputValid = destination.inputValid && source.inputValid;
}

TangentSpaceReport ProcessMesh(aiMesh &mesh, unsigned int meshIndex,
        const TangentSpaceOptions &options, bool allowWrite) {
    TangentSpaceReport report;
    report.statistics.meshes = 1;
    report.statistics.vertices = mesh.mNumVertices;
    report.statistics.faces = mesh.mNumFaces;

    const unsigned int vertexCount = mesh.mNumVertices;
    if (vertexCount == 0) {
        return report;
    }

    if (mesh.mVertices == nullptr) {
        report.inputValid = false;
        AddIssue(report, TangentIssueCode::MissingPositions, TangentIssueSeverity::Error, meshIndex,
                kInvalidIndex, kInvalidIndex, 0, 0, "Mesh has no position array");
        return report;
    }

    if (options.uvChannel >= AI_MAX_NUMBER_OF_TEXTURECOORDS ||
            mesh.mTextureCoords[options.uvChannel] == nullptr) {
        report.inputValid = false;
        AddIssue(report, TangentIssueCode::MissingUVChannel, TangentIssueSeverity::Error, meshIndex,
                kInvalidIndex, kInvalidIndex, 0, 0,
                "UV channel " + std::to_string(options.uvChannel) + " is missing");
        return report;
    }

    if ((mesh.mTangents == nullptr) != (mesh.mBitangents == nullptr)) {
        AddIssue(report, TangentIssueCode::InvalidTangent, TangentIssueSeverity::Error, meshIndex,
                kInvalidIndex, kInvalidIndex, 0, 0,
                "Tangent and bitangent arrays must be present together");
    }

    if ((mesh.mPrimitiveTypes & (aiPrimitiveType_TRIANGLE | aiPrimitiveType_POLYGON)) == 0) {
        AddIssue(report, TangentIssueCode::UnsupportedPrimitive, TangentIssueSeverity::Info, meshIndex,
                kInvalidIndex, kInvalidIndex, 0, 0,
                "Mesh contains no triangle or polygon primitives; tangent reconstruction is skipped");
    }

    if (mesh.mNormals == nullptr) {
        AddIssue(report, TangentIssueCode::MissingNormals, TangentIssueSeverity::Warning, meshIndex,
                kInvalidIndex, kInvalidIndex, 0, 0,
                "Mesh has no normals; geometric face normals are used for the tangent plane");
    }

    const aiVector3D *positions = mesh.mVertices;
    const aiVector3D *normals = mesh.mNormals;
    const aiVector3D *uvs = mesh.mTextureCoords[options.uvChannel];
    const ai_real eps = options.directionEpsilon;

    std::vector<aiVector3D> tangentSum(vertexCount, aiVector3D(0, 0, 0));
    std::vector<aiVector3D> fallbackNormalSum(vertexCount, aiVector3D(0, 0, 0));
    std::vector<ai_real> chiralitySum(vertexCount, static_cast<ai_real>(0));
    std::vector<std::int8_t> firstChirality(vertexCount, 0);
    std::vector<std::uint8_t> mixedChirality(vertexCount, 0);
    std::vector<std::uint8_t> hasContribution(vertexCount, 0);

    for (unsigned int faceIndex = 0; faceIndex < mesh.mNumFaces; ++faceIndex) {
        const aiFace &face = mesh.mFaces[faceIndex];
        if (face.mNumIndices < 3 || face.mIndices == nullptr) {
            AddIssue(report, TangentIssueCode::TooFewIndices, TangentIssueSeverity::Warning, meshIndex,
                    faceIndex, kInvalidIndex, 0, 0, "Face has fewer than three indices");
            continue;
        }

        const unsigned int index0 = face.mIndices[0];
        const unsigned int index1 = face.mIndices[1];
        const unsigned int index2 = face.mIndices[2];
        if (index0 >= vertexCount || index1 >= vertexCount || index2 >= vertexCount) {
            AddIssue(report, TangentIssueCode::InvalidIndex, TangentIssueSeverity::Error, meshIndex,
                    faceIndex, kInvalidIndex, 0, 0, "Face references a vertex outside the mesh");
            continue;
        }

        ++report.statistics.triangles;
        const aiVector3D &position0 = positions[index0];
        const aiVector3D &position1 = positions[index1];
        const aiVector3D &position2 = positions[index2];
        const aiVector3D edge1 = position1 - position0;
        const aiVector3D edge2 = position2 - position0;
        const aiVector3D geometryNormal = edge1 ^ edge2;
        const ai_real geometryLengthSquared = geometryNormal.SquareLength();
        const ai_real geometryScale = std::max({static_cast<ai_real>(1), edge1.SquareLength(),
                edge2.SquareLength()});
        const bool zeroArea = !IsFiniteVector(geometryNormal) ||
                geometryLengthSquared <= options.zeroAreaEpsilon * options.zeroAreaEpsilon * geometryScale;

        if (zeroArea) {
            ++report.statistics.zeroAreaTriangles;
            AddIssue(report, TangentIssueCode::ZeroAreaTriangle, TangentIssueSeverity::Warning, meshIndex,
                    faceIndex, kInvalidIndex, 0, 0, "Triangle has zero or invalid geometric area");
        } else {
            const unsigned int corners[3] = {index0, index1, index2};
            for (unsigned int corner : corners) {
                fallbackNormalSum[corner] += geometryNormal;
            }
        }

        const aiVector3D &uv0 = uvs[index0];
        const aiVector3D &uv1 = uvs[index1];
        const aiVector3D &uv2 = uvs[index2];
        const ai_real deltaU1 = uv1.x - uv0.x;
        const ai_real deltaV1 = uv1.y - uv0.y;
        const ai_real deltaU2 = uv2.x - uv0.x;
        const ai_real deltaV2 = uv2.y - uv0.y;
        const ai_real uvDeterminant = deltaU1 * deltaV2 - deltaU2 * deltaV1;
        const ai_real uvScale = std::max({static_cast<ai_real>(1),
                deltaU1 * deltaU1 + deltaV1 * deltaV1,
                deltaU2 * deltaU2 + deltaV2 * deltaV2});
        const bool uvDegenerate = !std::isfinite(uvDeterminant) ||
                std::abs(uvDeterminant) <= options.uvDegenerateEpsilon * uvScale;

        if (uvDegenerate) {
            ++report.statistics.uvDegenerateTriangles;
            AddIssue(report, TangentIssueCode::UVDegenerate, TangentIssueSeverity::Warning, meshIndex,
                    faceIndex, kInvalidIndex, 0, 0,
                    "UV derivatives are collinear or zero; this triangle contributes no tangent basis");
            continue;
        }

        if (uvDeterminant < 0) {
            ++report.statistics.mirroredUVTriangles;
            AddIssue(report, TangentIssueCode::MirroredUV, TangentIssueSeverity::Info, meshIndex,
                    faceIndex, kInvalidIndex, static_cast<ai_real>(-1), static_cast<ai_real>(1),
                    "Negative UV winding flips tangent-space chirality");
        }

        if (zeroArea) {
            continue;
        }

        // tNumber = det(UV) * dPosition/dU. Dividing by det gives the positive-U derivative.
        const aiVector3D tangentNumber = edge1 * deltaV2 - edge2 * deltaV1;
        aiVector3D faceTangent = tangentNumber / uvDeterminant;
        faceTangent = SafeNormalized(faceTangent, eps);
        if (!IsFiniteVector(faceTangent) || faceTangent.SquareLength() == 0) {
            AddIssue(report, TangentIssueCode::InvalidTangent, TangentIssueSeverity::Warning, meshIndex,
                    faceIndex, kInvalidIndex, 0, 0, "UV derivative produced an invalid tangent");
            continue;
        }

        const aiVector3D normalizedGeometryNormal = SafeNormalized(geometryNormal, eps);
        const ai_real faceWeight = geometryNormal.Length();
        const int uvChirality = SignReal(uvDeterminant);
        const unsigned int corners[3] = {index0, index1, index2};
        for (unsigned int corner : corners) {
            tangentSum[corner] += faceTangent * faceWeight;
            hasContribution[corner] = 1;

            int normalOrientation = 1;
            if (normals != nullptr && IsFiniteVector(normals[corner]) &&
                    normals[corner].SquareLength() > eps * eps) {
                aiVector3D cornerNormal = SafeNormalized(normals[corner], eps);
                const ai_real orientationDot = normalizedGeometryNormal * cornerNormal;
                if (std::abs(orientationDot) > eps) {
                    normalOrientation = SignReal(orientationDot);
                }
            }

            const int cornerChirality = uvChirality * normalOrientation;
            chiralitySum[corner] += static_cast<ai_real>(cornerChirality) * faceWeight;
            const std::int8_t sign = static_cast<std::int8_t>(cornerChirality);
            if (firstChirality[corner] == 0) {
                firstChirality[corner] = sign;
            } else if (firstChirality[corner] != sign) {
                mixedChirality[corner] = 1;
            }
        }
    }

    std::vector<aiVector3D> effectiveNormals(vertexCount, aiVector3D(0, 0, 0));
    std::vector<aiVector3D> referenceTangents(vertexCount, aiVector3D(0, 0, 0));
    std::vector<aiVector3D> referenceBitangents(vertexCount, aiVector3D(0, 0, 0));
    std::vector<ai_real> referenceChiralities(vertexCount, 0);

    for (unsigned int vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex) {
        bool storedNormalValid = false;
        if (normals != nullptr && IsFiniteVector(normals[vertexIndex]) &&
                normals[vertexIndex].SquareLength() > eps * eps) {
            effectiveNormals[vertexIndex] = SafeNormalized(normals[vertexIndex], eps);
            storedNormalValid = effectiveNormals[vertexIndex].SquareLength() > 0;
        }

        if (!storedNormalValid) {
            effectiveNormals[vertexIndex] = SafeNormalized(fallbackNormalSum[vertexIndex], eps);
            if (effectiveNormals[vertexIndex].SquareLength() == 0) {
                effectiveNormals[vertexIndex] = aiVector3D(0, 0, 1);
            }
            ++report.statistics.missingNormalVertices;
        }

        const aiVector3D &normal = effectiveNormals[vertexIndex];
        aiVector3D tangent = tangentSum[vertexIndex] - normal * (tangentSum[vertexIndex] * normal);
        tangent = SafeNormalized(tangent, eps);
        if (tangent.SquareLength() == 0) {
            tangent = MakePerpendicular(normal, eps);
        }

        int chirality = 0;
        if (hasContribution[vertexIndex]) {
            chirality = chiralitySum[vertexIndex] < 0 ? -1 : 1;
            if (chiralitySum[vertexIndex] == 0 && firstChirality[vertexIndex] != 0) {
                chirality = static_cast<int>(firstChirality[vertexIndex]);
            }
        }

        const ai_real chiralityValue = static_cast<ai_real>(chirality);
        const ai_real frameSign = chirality == 0 ? static_cast<ai_real>(1) : chiralityValue;
        referenceTangents[vertexIndex] = tangent;
        referenceBitangents[vertexIndex] = (normal ^ tangent) * frameSign;
        referenceChiralities[vertexIndex] = chiralityValue;

        if (mixedChirality[vertexIndex]) {
            ++report.statistics.mixedChiralityVertices;
            AddIssue(report, TangentIssueCode::MixedChirality, TangentIssueSeverity::Warning, meshIndex,
                    kInvalidIndex, vertexIndex, 0, 0,
                    "Vertex receives triangles with conflicting UV winding/handedness");
        }
    }

    const bool hasCompleteImportedFrame = mesh.mTangents != nullptr && mesh.mBitangents != nullptr;
    const bool writeOutput = allowWrite && options.policy != TangentPolicy::ValidateOnly;
    if (writeOutput) {
        if (mesh.mTangents == nullptr) {
            mesh.mTangents = new aiVector3D[vertexCount]();
        }
        if (mesh.mBitangents == nullptr) {
            mesh.mBitangents = new aiVector3D[vertexCount]();
        }
    }
    const ai_real orthogonalityEpsilon = std::max(static_cast<ai_real>(1e-3), eps * static_cast<ai_real>(100));

    if (options.buildTable) {
        report.table.reserve(vertexCount);
    }

    for (unsigned int vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex) {
        const aiVector3D &normal = effectiveNormals[vertexIndex];
        const aiVector3D &referenceTangent = referenceTangents[vertexIndex];
        const aiVector3D &referenceBitangent = referenceBitangents[vertexIndex];
        const ai_real expectedChirality = referenceChiralities[vertexIndex];

        TangentSpaceRow row;
        row.meshIndex = meshIndex;
        row.vertexIndex = vertexIndex;
        row.tangent = referenceTangent;
        row.bitangent = referenceBitangent;
        row.chirality = expectedChirality;
        row.handedness = ToHandedness(expectedChirality);
        row.source = hasContribution[vertexIndex] ? TangentSource::Reconstructed : TangentSource::Degenerate;
        row.valid = hasContribution[vertexIndex] != 0;

        if (hasCompleteImportedFrame) {
            aiVector3D importedTangent = mesh.mTangents[vertexIndex];
            aiVector3D importedBitangent = mesh.mBitangents[vertexIndex];
            const bool tangentFinite = IsFiniteVector(importedTangent);
            const bool bitangentFinite = IsFiniteVector(importedBitangent);
            const bool tangentUsable = tangentFinite && importedTangent.SquareLength() > eps * eps;
            const bool bitangentUsable = bitangentFinite && importedBitangent.SquareLength() > eps * eps;
            if (tangentUsable) importedTangent.NormalizeSafe();
            if (bitangentUsable) importedBitangent.NormalizeSafe();

            ai_real actualChirality = 0;
            if (tangentUsable && bitangentUsable && IsFiniteVector(normal)) {
                actualChirality = static_cast<ai_real>(SignReal((normal ^ importedTangent) * importedBitangent));
            }

            const ai_real tangentAlignment = tangentUsable ? importedTangent * referenceTangent : static_cast<ai_real>(-1);
            const ai_real bitangentAlignment = bitangentUsable ? importedBitangent * referenceBitangent : static_cast<ai_real>(-1);
            const ai_real orthogonality = tangentUsable && bitangentUsable
                    ? std::abs(importedTangent * importedBitangent)
                    : static_cast<ai_real>(1);
            const bool orthogonal = orthogonality <= orthogonalityEpsilon;
            const bool tangentAligned = tangentUsable && tangentAlignment >= options.tangentAlignment;
            const bool chiralityMismatch = expectedChirality != 0 && actualChirality != 0 &&
                    actualChirality != expectedChirality;
            const bool frameUsable = tangentUsable && bitangentUsable && orthogonal && !chiralityMismatch;

            row.tangent = importedTangent;
            row.bitangent = importedBitangent;
            row.chirality = actualChirality;
            row.handedness = ToHandedness(actualChirality);
            row.source = TangentSource::Imported;
            row.valid = frameUsable;
            ++report.statistics.importedTangentVertices;

            if (!tangentUsable) {
                ++report.statistics.invalidTangentVertices;
                AddIssue(report, TangentIssueCode::InvalidTangent, TangentIssueSeverity::Warning, meshIndex,
                        kInvalidIndex, vertexIndex, expectedChirality, actualChirality,
                        "Imported tangent is missing, zero, or non-finite");
            }
            if (!bitangentUsable) {
                AddIssue(report, TangentIssueCode::InvalidBitangent, TangentIssueSeverity::Warning, meshIndex,
                        kInvalidIndex, vertexIndex, expectedChirality, actualChirality,
                        "Imported bitangent is missing, zero, or non-finite");
            }
            if (!orthogonal) {
                AddIssue(report, TangentIssueCode::NonOrthogonalFrame, TangentIssueSeverity::Warning, meshIndex,
                        kInvalidIndex, vertexIndex, expectedChirality, actualChirality,
                        "Imported tangent and bitangent are not orthogonal");
            }
            if (chiralityMismatch) {
                ++report.statistics.chiralityMismatches;
                AddIssue(report, TangentIssueCode::ChiralityMismatch, TangentIssueSeverity::Warning, meshIndex,
                        kInvalidIndex, vertexIndex, expectedChirality, actualChirality,
                        "Imported tangent-space chirality is opposite to the UV derivative");
            } else if (tangentUsable && !tangentAligned) {
                AddIssue(report, TangentIssueCode::InvalidTangent, TangentIssueSeverity::Warning, meshIndex,
                        kInvalidIndex, vertexIndex, expectedChirality, actualChirality,
                        "Imported tangent does not follow the positive U derivative");
            } else if (tangentAligned && bitangentUsable && bitangentAlignment < options.tangentAlignment &&
                    expectedChirality == actualChirality) {
                AddIssue(report, TangentIssueCode::InvalidBitangent, TangentIssueSeverity::Warning, meshIndex,
                        kInvalidIndex, vertexIndex, expectedChirality, actualChirality,
                        "Imported bitangent does not follow the positive V derivative");
            }

            if (writeOutput && options.policy == TangentPolicy::ReconstructAll) {
                mesh.mTangents[vertexIndex] = referenceTangent;
                mesh.mBitangents[vertexIndex] = referenceBitangent;
                row.tangent = referenceTangent;
                row.bitangent = referenceBitangent;
                row.chirality = expectedChirality;
                row.handedness = ToHandedness(expectedChirality);
                row.source = hasContribution[vertexIndex] ? TangentSource::Reconstructed : TangentSource::Degenerate;
                row.valid = hasContribution[vertexIndex] != 0;
                ++report.statistics.reconstructedVertices;
            } else if (writeOutput && options.policy == TangentPolicy::RepairCompatible &&
                    options.correctChirality &&
                    (!frameUsable || !tangentAligned || bitangentAlignment < options.tangentAlignment)) {
                aiVector3D repairedTangent = referenceTangent;
                if (tangentUsable && tangentAligned) {
                    repairedTangent = importedTangent - normal * (importedTangent * normal);
                    repairedTangent = SafeNormalized(repairedTangent, eps);
                    if (repairedTangent.SquareLength() == 0) {
                        repairedTangent = referenceTangent;
                    }
                }

                const ai_real repairChirality = expectedChirality != 0 ? expectedChirality : actualChirality;
                const ai_real repairSign = repairChirality == 0 ? static_cast<ai_real>(1) : repairChirality;
                const aiVector3D repairedBitangent = (normal ^ repairedTangent) * repairSign;

                mesh.mTangents[vertexIndex] = repairedTangent;
                mesh.mBitangents[vertexIndex] = repairedBitangent;
                row.tangent = repairedTangent;
                row.bitangent = repairedBitangent;
                row.chirality = repairChirality;
                row.handedness = ToHandedness(repairChirality);
                row.source = TangentSource::Corrected;
                row.valid = true;
                ++report.statistics.correctedVertices;
            }
        } else if (writeOutput) {
            mesh.mTangents[vertexIndex] = referenceTangent;
            mesh.mBitangents[vertexIndex] = referenceBitangent;
            if (hasContribution[vertexIndex]) {
                ++report.statistics.reconstructedVertices;
            } else {
                ++report.statistics.degenerateVertices;
            }
        } else if (hasContribution[vertexIndex]) {
            ++report.statistics.reconstructedVertices;
        } else {
            ++report.statistics.degenerateVertices;
        }

        if (options.buildTable) {
            report.table.push_back(row);
        }
    }

    return report;
}

} // namespace

void TangentSpaceReport::Clear() {
    *this = TangentSpaceReport();
}

bool TangentSpaceReport::HasErrors() const {
    return std::any_of(issues.begin(), issues.end(), [](const TangentSpaceIssue &issue) {
        return issue.severity == TangentIssueSeverity::Error;
    });
}

bool TangentSpaceReport::HasWarnings() const {
    return std::any_of(issues.begin(), issues.end(), [](const TangentSpaceIssue &issue) {
        return issue.severity == TangentIssueSeverity::Warning;
    });
}

const TangentSpaceRow *TangentSpaceReport::FindRow(unsigned int meshIndex, unsigned int vertexIndex) const {
    for (const TangentSpaceRow &row : table) {
        if (row.meshIndex == meshIndex && row.vertexIndex == vertexIndex) {
            return &row;
        }
    }
    return nullptr;
}

std::string TangentSpaceReport::ToString() const {
    std::ostringstream output;
    output << "mesh\tvertex\ttangent_x\ttangent_y\ttangent_z\t"
              "bitangent_x\tbitangent_y\tbitangent_z\tchirality\thandedness\tsource\tvalid\n";
    output.precision(9);
    for (const TangentSpaceRow &row : table) {
        output << row.meshIndex << '\t' << row.vertexIndex << '\t'
               << row.tangent.x << '\t' << row.tangent.y << '\t' << row.tangent.z << '\t'
               << row.bitangent.x << '\t' << row.bitangent.y << '\t' << row.bitangent.z << '\t'
               << row.chirality << '\t' << HandednessName(row.handedness) << '\t'
               << SourceName(row.source) << '\t' << (row.valid ? "1" : "0") << '\n';
    }

    output << "\nissues=" << issues.size()
           << " vertices=" << statistics.vertices
           << " triangles=" << statistics.triangles
           << " uv_degenerate=" << statistics.uvDegenerateTriangles
           << " mirrored_uv=" << statistics.mirroredUVTriangles
           << " zero_area=" << statistics.zeroAreaTriangles
           << " chirality_mismatches=" << statistics.chiralityMismatches
           << " repaired_vertices=" << statistics.correctedVertices
           << " elapsed_ms=" << elapsedMilliseconds << '\n';

    for (const TangentSpaceIssue &issue : issues) {
        output << IssueCodeName(issue.code) << '\t'
               << (issue.severity == TangentIssueSeverity::Error ? "error"
                       : issue.severity == TangentIssueSeverity::Warning ? "warning" : "info")
               << "\tmesh=" << issue.meshIndex
               << "\tface=" << issue.faceIndex
               << "\tvertex=" << issue.vertexIndex
               << "\texpected=" << issue.expectedChirality
               << "\tactual=" << issue.actualChirality
               << '\t' << issue.message << '\n';
    }

    return output.str();
}

TangentSpaceReport TangentSpaceService::ValidateScene(const aiScene &scene, const TangentSpaceOptions &options) {
    TangentSpaceReport result;
    result.inputValid = scene.mNumMeshes > 0 && scene.mMeshes != nullptr;
    if (scene.mNumMeshes == 0 || scene.mMeshes == nullptr) {
        AddIssue(result, TangentIssueCode::InvalidScene, TangentIssueSeverity::Error, 0, kInvalidIndex,
                kInvalidIndex, 0, 0, "Scene has no meshes");
        return result;
    }

    for (unsigned int meshIndex = 0; meshIndex < scene.mNumMeshes; ++meshIndex) {
        if (scene.mMeshes[meshIndex] == nullptr) {
            AddIssue(result, TangentIssueCode::InvalidMesh, TangentIssueSeverity::Error, meshIndex,
                    kInvalidIndex, kInvalidIndex, 0, 0, "Scene contains a null mesh");
            continue;
        }
        MergeReport(result, ValidateMesh(*scene.mMeshes[meshIndex], meshIndex, options));
    }
    return result;
}

TangentSpaceReport TangentSpaceService::RebuildScene(aiScene &scene, const TangentSpaceOptions &options) {
    TangentSpaceReport result;
    result.inputValid = scene.mNumMeshes > 0 && scene.mMeshes != nullptr;
    if (scene.mNumMeshes == 0 || scene.mMeshes == nullptr) {
        AddIssue(result, TangentIssueCode::InvalidScene, TangentIssueSeverity::Error, 0, kInvalidIndex,
                kInvalidIndex, 0, 0, "Scene has no meshes");
        return result;
    }

    for (unsigned int meshIndex = 0; meshIndex < scene.mNumMeshes; ++meshIndex) {
        if (scene.mMeshes[meshIndex] == nullptr) {
            AddIssue(result, TangentIssueCode::InvalidMesh, TangentIssueSeverity::Error, meshIndex,
                    kInvalidIndex, kInvalidIndex, 0, 0, "Scene contains a null mesh");
            continue;
        }
        MergeReport(result, RebuildMesh(*scene.mMeshes[meshIndex], meshIndex, options));
    }
    return result;
}

TangentSpaceReport TangentSpaceService::ValidateMesh(const aiMesh &mesh, unsigned int meshIndex,
        const TangentSpaceOptions &options) {
    const auto start = std::chrono::steady_clock::now();
    TangentSpaceReport report = ProcessMesh(const_cast<aiMesh &>(mesh), meshIndex, options, false);
    const auto finish = std::chrono::steady_clock::now();
    report.elapsedMilliseconds = std::chrono::duration<double, std::milli>(finish - start).count();
    return report;
}

TangentSpaceReport TangentSpaceService::RebuildMesh(aiMesh &mesh, unsigned int meshIndex,
        const TangentSpaceOptions &options) {
    const auto start = std::chrono::steady_clock::now();
    TangentSpaceReport report = ProcessMesh(mesh, meshIndex, options, true);
    const auto finish = std::chrono::steady_clock::now();
    report.elapsedMilliseconds = std::chrono::duration<double, std::milli>(finish - start).count();
    return report;
}

} // namespace Assimp
