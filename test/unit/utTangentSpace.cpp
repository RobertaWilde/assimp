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

#include <assimp/Importer.hpp>
#include <assimp/scene.h>
#include <assimp/TangentSpace.h>
#include <assimp/postprocess.h>

#include <cmath>
#include <fstream>
#include <string>

using namespace Assimp;

namespace {

void ExpectVectorNear(const aiVector3D &actual, const aiVector3D &expected, float epsilon = 1e-5f) {
    EXPECT_NEAR(actual.x, expected.x, epsilon);
    EXPECT_NEAR(actual.y, expected.y, epsilon);
    EXPECT_NEAR(actual.z, expected.z, epsilon);
}

bool IsFiniteVector(const aiVector3D &value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

unsigned CountIssues(const TangentSpaceReport &report, TangentIssueCode code) {
    unsigned count = 0;
    for (const TangentSpaceIssue &issue : report.issues) {
        if (issue.code == code) {
            ++count;
        }
    }
    return count;
}

aiMesh *MakeTriangleMesh(const aiVector3D &p0, const aiVector3D &p1, const aiVector3D &p2,
        const aiVector3D &uv0, const aiVector3D &uv1, const aiVector3D &uv2,
        const aiVector3D &normal = aiVector3D(0.0f, 0.0f, 1.0f)) {
    aiMesh *mesh = new aiMesh();
    mesh->mNumVertices = 3;
    mesh->mNumFaces = 1;
    mesh->mPrimitiveTypes = aiPrimitiveType_TRIANGLE;
    mesh->mVertices = new aiVector3D[3]{p0, p1, p2};
    mesh->mNormals = new aiVector3D[3]{normal, normal, normal};
    mesh->mTextureCoords[0] = new aiVector3D[3]{uv0, uv1, uv2};
    mesh->mNumUVComponents[0] = 2;
    mesh->mFaces = new aiFace[1];
    mesh->mFaces[0].mNumIndices = 3;
    mesh->mFaces[0].mIndices = new unsigned int[3]{0, 1, 2};
    return mesh;
}

aiMesh *MakeMixedDegenerateMesh() {
    aiMesh *mesh = new aiMesh();
    mesh->mNumVertices = 6;
    mesh->mNumFaces = 2;
    mesh->mPrimitiveTypes = aiPrimitiveType_TRIANGLE;

    const aiVector3D positions[6] = {
            aiVector3D(0.0f, 0.0f, 0.0f),
            aiVector3D(1.0f, 0.0f, 0.0f),
            aiVector3D(0.0f, 1.0f, 0.0f),
            aiVector3D(0.0f, 0.0f, 0.0f),
            aiVector3D(1.0f, 0.0f, 0.0f),
            aiVector3D(0.0f, 0.0f, 0.0f)};
    const aiVector3D uvs[6] = {
            aiVector3D(0.0f, 0.0f, 0.0f),
            aiVector3D(1.0f, 0.0f, 0.0f),
            aiVector3D(0.0f, 1.0f, 0.0f),
            aiVector3D(0.2f, 0.2f, 0.0f),
            aiVector3D(0.8f, 0.2f, 0.0f),
            aiVector3D(0.2f, 0.8f, 0.0f)};

    mesh->mVertices = new aiVector3D[6];
    mesh->mNormals = new aiVector3D[6];
    mesh->mTextureCoords[0] = new aiVector3D[6];
    for (unsigned int i = 0; i < 6; ++i) {
        mesh->mVertices[i] = positions[i];
        mesh->mNormals[i] = aiVector3D(0.0f, 0.0f, 1.0f);
        mesh->mTextureCoords[0][i] = uvs[i];
    }
    mesh->mNumUVComponents[0] = 2;

    mesh->mFaces = new aiFace[2];
    mesh->mFaces[0].mNumIndices = 3;
    mesh->mFaces[0].mIndices = new unsigned int[3]{0, 1, 2};
    mesh->mFaces[1].mNumIndices = 3;
    mesh->mFaces[1].mIndices = new unsigned int[3]{3, 4, 5};
    return mesh;
}

[[maybe_unused]] aiMesh *MakeMillionVertexGrid() {
    constexpr unsigned int kSide = 1000;
    constexpr unsigned int kVertexCount = kSide * kSide;
    constexpr unsigned int kFaceCount = 2 * (kSide - 1) * (kSide - 1);

    aiMesh *mesh = new aiMesh();
    mesh->mNumVertices = kVertexCount;
    mesh->mNumFaces = kFaceCount;
    mesh->mPrimitiveTypes = aiPrimitiveType_TRIANGLE;
    mesh->mVertices = new aiVector3D[kVertexCount];
    mesh->mNormals = new aiVector3D[kVertexCount];
    mesh->mTextureCoords[0] = new aiVector3D[kVertexCount];
    mesh->mNumUVComponents[0] = 2;

    for (unsigned int y = 0; y < kSide; ++y) {
        for (unsigned int x = 0; x < kSide; ++x) {
            const unsigned int index = y * kSide + x;
            mesh->mVertices[index] = aiVector3D(static_cast<float>(x), static_cast<float>(y), 0.0f);
            mesh->mNormals[index] = aiVector3D(0.0f, 0.0f, 1.0f);
            mesh->mTextureCoords[0][index] = aiVector3D(
                    static_cast<float>(x) / static_cast<float>(kSide - 1),
                    static_cast<float>(y) / static_cast<float>(kSide - 1), 0.0f);
        }
    }

    mesh->mFaces = new aiFace[kFaceCount];
    unsigned int faceIndex = 0;
    for (unsigned int y = 0; y + 1 < kSide; ++y) {
        for (unsigned int x = 0; x + 1 < kSide; ++x) {
            const unsigned int a = y * kSide + x;
            const unsigned int b = a + 1;
            const unsigned int c = a + kSide;
            const unsigned int d = c + 1;

            mesh->mFaces[faceIndex].mNumIndices = 3;
            mesh->mFaces[faceIndex].mIndices = new unsigned int[3]{a, b, d};
            ++faceIndex;
            mesh->mFaces[faceIndex].mNumIndices = 3;
            mesh->mFaces[faceIndex].mIndices = new unsigned int[3]{a, d, c};
            ++faceIndex;
        }
    }
    return mesh;
}

} // namespace

class utTangentSpace : public ::testing::Test {
protected:
    void TearDown() override {
        for (aiMesh *mesh : meshes) {
            delete mesh;
        }
        meshes.clear();
    }

    aiMesh *Track(aiMesh *mesh) {
        meshes.push_back(mesh);
        return mesh;
    }

    std::vector<aiMesh *> meshes;
};

TEST_F(utTangentSpace, ReconstructsTableFromPositiveUvDerivatives) {
    aiMesh *mesh = Track(MakeTriangleMesh(
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0),
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0)));

    TangentSpaceReport report = TangentSpaceService::RebuildMesh(*mesh, 7);

    ASSERT_EQ(report.table.size(), 3u);
    EXPECT_EQ(report.table[0].meshIndex, 7u);
    EXPECT_EQ(report.table[0].vertexIndex, 0u);
    ExpectVectorNear(report.table[0].tangent, aiVector3D(1, 0, 0));
    ExpectVectorNear(report.table[0].bitangent, aiVector3D(0, 1, 0));
    EXPECT_FLOAT_EQ(report.table[0].chirality, 1.0f);
    EXPECT_EQ(report.table[0].handedness, TangentHandedness::Positive);
    EXPECT_EQ(report.table[0].source, TangentSource::Reconstructed);
    EXPECT_TRUE(report.table[0].valid);

    EXPECT_EQ(report.statistics.triangles, 1u);
    EXPECT_EQ(report.statistics.reconstructedVertices, 3u);
    EXPECT_EQ(report.statistics.mirroredUVTriangles, 0u);
    EXPECT_EQ(report.statistics.uvDegenerateTriangles, 0u);
    EXPECT_EQ(report.statistics.zeroAreaTriangles, 0u);
    EXPECT_EQ(report.FindRow(7, 1), &report.table[1]);
    EXPECT_FALSE(report.HasErrors());
    EXPECT_FALSE(report.HasWarnings());
    EXPECT_NE(report.ToString().find("mesh\tvertex\ttangent_x"), std::string::npos);

    for (unsigned int i = 0; i < mesh->mNumVertices; ++i) {
        ExpectVectorNear(mesh->mTangents[i], aiVector3D(1, 0, 0));
        ExpectVectorNear(mesh->mBitangents[i], aiVector3D(0, 1, 0));
        EXPECT_NEAR(mesh->mTangents[i] * mesh->mBitangents[i], 0.0f, 1e-5f);
    }
}

TEST_F(utTangentSpace, MirroredUvFlipsChiralityAndBitangent) {
    aiMesh *mesh = Track(MakeTriangleMesh(
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0),
            aiVector3D(0, 0, 0), aiVector3D(0, 1, 0), aiVector3D(1, 0, 0)));

    TangentSpaceReport report = TangentSpaceService::RebuildMesh(*mesh, 0);

    EXPECT_EQ(report.statistics.mirroredUVTriangles, 1u);
    EXPECT_EQ(CountIssues(report, TangentIssueCode::MirroredUV), 1u);
    ASSERT_EQ(report.table.size(), 3u);
    EXPECT_FLOAT_EQ(report.table[0].chirality, -1.0f);
    EXPECT_EQ(report.table[0].handedness, TangentHandedness::Negative);
    ExpectVectorNear(report.table[0].tangent, aiVector3D(0, 1, 0));
    ExpectVectorNear(report.table[0].bitangent, aiVector3D(1, 0, 0));

    ExpectVectorNear(mesh->mTangents[0], aiVector3D(0, 1, 0));
    ExpectVectorNear(mesh->mBitangents[0], aiVector3D(1, 0, 0));
    EXPECT_NEAR((mesh->mTangents[0] ^ mesh->mBitangents[0]) * mesh->mNormals[0], -1.0f, 1e-5f);

    TangentSpaceReport validation = TangentSpaceService::ValidateMesh(*mesh);
    EXPECT_EQ(validation.statistics.chiralityMismatches, 0u);
}

TEST_F(utTangentSpace, UvDegenerateTriangleIsReportedAndUsesFallback) {
    aiMesh *mesh = Track(MakeTriangleMesh(
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0),
            aiVector3D(0, 0, 0), aiVector3D(0.5f, 0.5f, 0), aiVector3D(1, 1, 0)));

    TangentSpaceReport report = TangentSpaceService::RebuildMesh(*mesh, 0);

    EXPECT_EQ(report.statistics.uvDegenerateTriangles, 1u);
    EXPECT_EQ(CountIssues(report, TangentIssueCode::UVDegenerate), 1u);
    EXPECT_EQ(report.statistics.degenerateVertices, 3u);
    EXPECT_EQ(report.statistics.reconstructedVertices, 0u);
    EXPECT_TRUE(report.HasWarnings());
    EXPECT_FALSE(report.HasErrors());

    for (unsigned int i = 0; i < mesh->mNumVertices; ++i) {
        EXPECT_TRUE(IsFiniteVector(mesh->mTangents[i]));
        EXPECT_TRUE(IsFiniteVector(mesh->mBitangents[i]));
        EXPECT_NEAR(mesh->mTangents[i].Length(), 1.0f, 1e-5f);
        EXPECT_NEAR(mesh->mBitangents[i].Length(), 1.0f, 1e-5f);
        EXPECT_EQ(report.table[i].source, TangentSource::Degenerate);
        EXPECT_FALSE(report.table[i].valid);
    }
}

TEST_F(utTangentSpace, ZeroAreaTriangleIsReportedWithoutAffectingValidNeighbor) {
    aiMesh *mesh = Track(MakeMixedDegenerateMesh());

    TangentSpaceReport report = TangentSpaceService::RebuildMesh(*mesh, 3);

    EXPECT_EQ(report.statistics.zeroAreaTriangles, 1u);
    EXPECT_EQ(report.statistics.uvDegenerateTriangles, 0u);
    EXPECT_EQ(CountIssues(report, TangentIssueCode::ZeroAreaTriangle), 1u);
    EXPECT_EQ(CountIssues(report, TangentIssueCode::UVDegenerate), 0u);

    for (unsigned int i = 0; i < 3; ++i) {
        ExpectVectorNear(mesh->mTangents[i], aiVector3D(1, 0, 0));
        ExpectVectorNear(mesh->mBitangents[i], aiVector3D(0, 1, 0));
        EXPECT_EQ(report.table[i].source, TangentSource::Reconstructed);
        EXPECT_TRUE(report.table[i].valid);
    }
    for (unsigned int i = 3; i < 6; ++i) {
        EXPECT_EQ(report.table[i].meshIndex, 3u);
        EXPECT_EQ(report.table[i].vertexIndex, i);
        EXPECT_EQ(report.table[i].source, TangentSource::Degenerate);
        EXPECT_FALSE(report.table[i].valid);
        EXPECT_TRUE(IsFiniteVector(mesh->mTangents[i]));
        EXPECT_NEAR(mesh->mTangents[i].Length(), 1.0f, 1e-5f);
    }
}

TEST_F(utTangentSpace, ExistingOppositeChiralityIsDetectedAndRepaired) {
    aiMesh *mesh = Track(MakeTriangleMesh(
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0),
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0)));
    mesh->mTangents = new aiVector3D[3]{
            aiVector3D(1, 0, 0), aiVector3D(1, 0, 0), aiVector3D(1, 0, 0)};
    mesh->mBitangents = new aiVector3D[3]{
            aiVector3D(0, -1, 0), aiVector3D(0, -1, 0), aiVector3D(0, -1, 0)};

    TangentSpaceReport validation = TangentSpaceService::ValidateMesh(*mesh, 2);
    EXPECT_EQ(validation.statistics.chiralityMismatches, 3u);
    EXPECT_EQ(CountIssues(validation, TangentIssueCode::ChiralityMismatch), 3u);
    EXPECT_EQ(validation.table[0].source, TangentSource::Imported);
    EXPECT_EQ(validation.table[0].handedness, TangentHandedness::Negative);
    EXPECT_FALSE(validation.table[0].valid);
    ExpectVectorNear(mesh->mBitangents[0], aiVector3D(0, -1, 0));

    TangentSpaceReport repaired = TangentSpaceService::RebuildMesh(*mesh, 2);
    EXPECT_EQ(repaired.statistics.chiralityMismatches, 3u);
    EXPECT_EQ(repaired.statistics.correctedVertices, 3u);
    EXPECT_EQ(repaired.table[0].source, TangentSource::Corrected);
    EXPECT_EQ(repaired.table[0].handedness, TangentHandedness::Positive);
    EXPECT_FLOAT_EQ(repaired.table[0].chirality, 1.0f);

    ExpectVectorNear(mesh->mTangents[0], aiVector3D(1, 0, 0));
    ExpectVectorNear(mesh->mBitangents[0], aiVector3D(0, 1, 0));

    TangentSpaceReport revalidated = TangentSpaceService::ValidateMesh(*mesh, 2);
    EXPECT_EQ(revalidated.statistics.chiralityMismatches, 0u);
    EXPECT_TRUE(revalidated.table[0].valid);
}

TEST_F(utTangentSpace, ChiralityCorrectionCanBeDisabled) {
    aiMesh *mesh = Track(MakeTriangleMesh(
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0),
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0)));
    mesh->mTangents = new aiVector3D[3]{
            aiVector3D(1, 0, 0), aiVector3D(1, 0, 0), aiVector3D(1, 0, 0)};
    mesh->mBitangents = new aiVector3D[3]{
            aiVector3D(0, -1, 0), aiVector3D(0, -1, 0), aiVector3D(0, -1, 0)};

    TangentSpaceOptions options;
    options.correctChirality = false;
    TangentSpaceReport report = TangentSpaceService::RebuildMesh(*mesh, 0, options);

    EXPECT_EQ(report.statistics.chiralityMismatches, 3u);
    EXPECT_EQ(report.statistics.correctedVertices, 0u);
    ExpectVectorNear(mesh->mBitangents[0], aiVector3D(0, -1, 0));
}

TEST_F(utTangentSpace, SceneReportAggregatesTheTableByMesh) {
    aiMesh *positive = Track(MakeTriangleMesh(
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0),
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0)));
    aiMesh *mirrored = Track(MakeTriangleMesh(
            aiVector3D(0, 0, 0), aiVector3D(1, 0, 0), aiVector3D(0, 1, 0),
            aiVector3D(0, 0, 0), aiVector3D(0, 1, 0), aiVector3D(1, 0, 0)));

    aiScene scene;
    scene.mNumMeshes = 2;
    scene.mMeshes = new aiMesh *[2]{positive, mirrored};

    TangentSpaceReport report = TangentSpaceService::ValidateScene(scene);
    EXPECT_EQ(report.statistics.meshes, 2u);
    EXPECT_EQ(report.table.size(), 6u);
    EXPECT_EQ(report.statistics.mirroredUVTriangles, 1u);
    EXPECT_NE(report.FindRow(0, 0), nullptr);
    EXPECT_NE(report.FindRow(1, 0), nullptr);
    EXPECT_EQ(report.FindRow(1, 0)->handedness, TangentHandedness::Negative);

    scene.mMeshes = nullptr;
    scene.mNumMeshes = 0;
    delete[] scene.mMeshes;
}

TEST_F(utTangentSpace, ImportedObjRunsPostImportValidationAndExposesReport) {
    const std::string path = testing::TempDir() + "assimp_ut_tangent_space_mirrored.obj";
    {
        std::ofstream file(path, std::ios::out | std::ios::trunc);
        ASSERT_TRUE(file.good());
        file << "v 0 0 0\n"
                "v 1 0 0\n"
                "v 0 1 0\n"
                "vn 0 0 1\n"
                "vt 0 0\n"
                "vt 0 1\n"
                "vt 1 0\n"
                "f 1/1/1 2/2/1 3/3/1\n";
    }

    Importer importer;
    const aiScene *scene = importer.ReadFile(path.c_str(), aiProcess_CalcTangentSpace);
    ASSERT_NE(scene, nullptr) << importer.GetErrorString();
    ASSERT_EQ(scene->mNumMeshes, 1u);

    const TangentSpaceReport *report = importer.GetTangentSpaceReport();
    ASSERT_NE(report, nullptr);
    EXPECT_EQ(report->statistics.mirroredUVTriangles, 1u);
    EXPECT_EQ(CountIssues(*report, TangentIssueCode::MirroredUV), 1u);
    ExpectVectorNear(scene->mMeshes[0]->mTangents[0], aiVector3D(0, 1, 0));
    ExpectVectorNear(scene->mMeshes[0]->mBitangents[0], aiVector3D(1, 0, 0));
}

TEST_F(utTangentSpace, ValidatesSceneImmediatelyAfterPlainImport) {
    const std::string path = testing::TempDir() + "assimp_ut_tangent_space_plain_import.obj";
    {
        std::ofstream file(path, std::ios::out | std::ios::trunc);
        ASSERT_TRUE(file.good());
        file << "v 0 0 0\n"
                "v 1 0 0\n"
                "v 0 1 0\n"
                "vn 0 0 1\n"
                "vt 0 0\n"
                "vt 0 1\n"
                "vt 1 0\n"
                "f 1/1/1 2/2/1 3/3/1\n";
    }

    Importer importer;
    const aiScene *imported = importer.ReadFile(path.c_str(), 0);
    ASSERT_NE(imported, nullptr) << importer.GetErrorString();
    ASSERT_EQ(imported->mMeshes[0]->mTangents, nullptr);

    const TangentSpaceReport *importReport = importer.GetTangentSpaceReport();
    ASSERT_NE(importReport, nullptr);
    EXPECT_EQ(importReport->statistics.mirroredUVTriangles, 1u);
    EXPECT_EQ(CountIssues(*importReport, TangentIssueCode::MirroredUV), 1u);

    TangentSpaceReport validation = TangentSpaceService::ValidateScene(*imported);
    EXPECT_EQ(validation.statistics.mirroredUVTriangles, 1u);
    EXPECT_EQ(validation.table.size(), 3u);
    EXPECT_EQ(validation.table[0].source, TangentSource::Reconstructed);
    EXPECT_EQ(validation.table[0].handedness, TangentHandedness::Negative);
    EXPECT_EQ(imported->mMeshes[0]->mTangents, nullptr);

    aiScene *mutableScene = const_cast<aiScene *>(imported);
    TangentSpaceReport rebuilt = TangentSpaceService::RebuildScene(*mutableScene);
    EXPECT_EQ(rebuilt.statistics.mirroredUVTriangles, 1u);
    ExpectVectorNear(mutableScene->mMeshes[0]->mTangents[0], aiVector3D(0, 1, 0));
    ExpectVectorNear(mutableScene->mMeshes[0]->mBitangents[0], aiVector3D(1, 0, 0));
}

#ifdef NDEBUG
TEST_F(utTangentSpace, OneMillionVerticesReconstructWithin300Ms) {
    aiMesh *mesh = Track(MakeMillionVertexGrid());

    TangentSpaceOptions options;
    options.policy = TangentPolicy::ReconstructAll;
    options.buildTable = true;

    const TangentSpaceReport report = TangentSpaceService::RebuildMesh(*mesh, 0, options);
    std::cout << "[utTangentSpace] 1,000,000 vertices elapsed=" << report.elapsedMilliseconds
              << " ms rows=" << report.table.size() << '\n';
    EXPECT_EQ(report.statistics.vertices, 1000000u);
    EXPECT_EQ(report.table.size(), 1000000u);
    EXPECT_LT(report.elapsedMilliseconds, 300.0);
}
#else
TEST_F(utTangentSpace, OneMillionVerticesPerformanceCheckRequiresRelease) {
    GTEST_SKIP() << "Performance threshold is enforced in optimized Release builds";
}
#endif
