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

#include "UnitTestPCH.h"

#include <assimp/Importer.hpp>
#include <assimp/MaterialReferenceIntegrity.h>
#include <assimp/material.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <thread>
#include <unordered_set>
#include <vector>

#ifndef ASSIMP_TEST_MODELS_DIR
#define ASSIMP_TEST_MODELS_DIR "test/models"
#endif

using namespace Assimp;

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kInvalidMaterialIndex = std::numeric_limits<uint32_t>::max();

class FakeProbe : public MaterialReferenceExistenceProbe {
public:
    explicit FakeProbe(std::unordered_set<std::string> existing = {}) : m_existing(std::move(existing)) {}

    bool Exists(const std::string &resolvedPath) const override {
        ++calls;
        return m_existing.find(resolvedPath) != m_existing.end();
    }

    std::unordered_set<std::string> m_existing;
    mutable std::atomic<uint64_t> calls{0};
};

aiMaterial *MakeTextureMaterial(const std::string &materialName, const std::string &texturePath,
        aiTextureType textureType = aiTextureType_DIFFUSE, uint32_t slot = 0) {
    aiMaterial *material = new aiMaterial();
    const aiString name(materialName);
    material->AddProperty(&name, AI_MATKEY_NAME);
    const aiString path(texturePath);
    material->AddProperty(&path, AI_MATKEY_TEXTURE(textureType, slot));
    return material;
}

aiScene *MakeScene(std::vector<aiMaterial *> materials, std::vector<aiTexture *> textures = {}) {
    aiScene *scene = new aiScene();
    scene->mNumMaterials = static_cast<unsigned int>(materials.size());
    if (!materials.empty()) {
        scene->mMaterials = new aiMaterial *[materials.size()];
        for (size_t i = 0; i < materials.size(); ++i) {
            scene->mMaterials[i] = materials[i];
        }
    }
    scene->mNumTextures = static_cast<unsigned int>(textures.size());
    if (!textures.empty()) {
        scene->mTextures = new aiTexture *[textures.size()];
        for (size_t i = 0; i < textures.size(); ++i) {
            scene->mTextures[i] = textures[i];
        }
    }
    return scene;
}

MaterialReferenceOptions OptionsWithBase(const std::string &baseDirectory) {
    MaterialReferenceOptions options;
    options.baseDirectory = baseDirectory;
    return options;
}

/// Minimal on-disk OBJ+MTL asset used by the end-to-end import tests.
class TempAsset {
public:
    TempAsset() {
        static std::atomic<uint64_t> s_counter{0};
        const uint64_t stamp = static_cast<uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count());
        m_dir = fs::temp_directory_path() /
                ("assimp_mri_" + std::to_string(stamp) + "_" + std::to_string(s_counter.fetch_add(1)));
        fs::create_directories(m_dir / "textures");
    }

    ~TempAsset() {
        std::error_code error;
        fs::remove_all(m_dir, error);
    }

    const fs::path &Dir() const {
        return m_dir;
    }

    void Write(const std::string &relativePath, const std::string &content) const {
        const fs::path target = m_dir / relativePath;
        if (target.has_parent_path()) {
            fs::create_directories(target.parent_path());
        }
        std::ofstream stream(target, std::ios::binary | std::ios::trunc);
        stream << content;
    }

    void CreateTextureFile(const std::string &relativePath) const {
        Write(relativePath, std::string("\x89PNG\r\n\x1a\n", 8));
    }

    std::string PathString(const std::string &relativePath) const {
        return (m_dir / relativePath).string();
    }

private:
    fs::path m_dir;
};

const char *kIntegrityObj = R"OBJ(mtllib integrity.mtl
v 0 0 0
v 1 0 0
v 1 1 0
v 0 1 0
usemtl GoodMat
f 1 2 3
usemtl MissingMat
f 1 2 3
usemtl SharedA
f 1 2 3
usemtl SharedB
f 1 2 3
)OBJ";

const char *kIntegrityMtl = R"MTL(newmtl GoodMat
map_Kd textures/good.png

newmtl MissingMat
map_Kd textures/missing.png

newmtl SharedA
map_Kd textures/shared.png

newmtl SharedB
map_Kd textures/shared.png
)MTL";

void WriteIntegrityAsset(const TempAsset &asset) {
    asset.Write("integrity.obj", kIntegrityObj);
    asset.Write("integrity.mtl", kIntegrityMtl);
    asset.CreateTextureFile("textures/good.png");
    asset.CreateTextureFile("textures/shared.png");
}

MaterialReferenceNodeInput MakeNode(const std::string &id, const std::string &target,
        MaterialReferenceKind kind = MaterialReferenceKind::GraphLink,
        uint32_t materialIndex = kInvalidMaterialIndex) {
    MaterialReferenceNodeInput node;
    node.id = id;
    node.target = target;
    node.kind = kind;
    node.location.materialIndex = materialIndex;
    node.location.materialName = id;
    node.location.rawReference = target;
    return node;
}
} // namespace

// ---------------------------------------------------------------------------
// 1. Complete references: every target resolves, report stays clean.
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, CompleteSceneHasNoFindings) {
    const std::string base = "/assets";
    const std::string keyA = NormalizeMaterialReferencePath("textures/a.png", base);
    const std::string keyB = NormalizeMaterialReferencePath("textures/b.png", base);
    FakeProbe probe({keyA, keyB});

    aiScene *scene = MakeScene({
            MakeTextureMaterial("Metal", "textures/a.png"),
            MakeTextureMaterial("Paint", "textures/b.png", aiTextureType_DIFFUSE, 1)});
    const MaterialReferenceReport report =
            ValidateMaterialReferences(scene, OptionsWithBase(base), &probe);
    delete scene;

    EXPECT_EQ(report.referencesSeen, 2u);
    EXPECT_EQ(report.referencesIndexed, 2u);
    EXPECT_EQ(report.issues.size(), 0u);
    EXPECT_TRUE(report.AllResolved());
    EXPECT_FALSE(report.HasErrors());
    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::MissingTexture), 0u);
    EXPECT_EQ(probe.calls.load(), 2u);
}

TEST(utMaterialReferenceIntegrity, CompleteEmbeddedTextureResolves) {
    auto *texture = new aiTexture();
    aiScene *scene = MakeScene({MakeTextureMaterial("Embedded", "*0")}, {texture});
    MaterialReferenceOptions options;
    options.checkFileSystem = false;

    const MaterialReferenceReport report = ValidateMaterialReferences(scene, options, nullptr);
    delete scene;

    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::MissingTexture), 0u);
    EXPECT_TRUE(report.AllResolved());
}

// ---------------------------------------------------------------------------
// 2. Missing textures: exact material/slot/path location for file and embedded.
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, MissingExternalTextureReportsExactLocation) {
    const std::string base = "/project/models";
    FakeProbe probe; // nothing exists

    aiScene *scene = MakeScene({MakeTextureMaterial("HeroMaterial", "textures/hero_diffuse.png")});
    const MaterialReferenceReport report =
            ValidateMaterialReferences(scene, OptionsWithBase(base), &probe);
    delete scene;

    ASSERT_EQ(report.Count(MaterialReferenceIssueKind::MissingTexture), 1u);
    EXPECT_EQ(report.missingReferences, 1u);
    EXPECT_FALSE(report.AllResolved());
    EXPECT_FALSE(report.HasErrors()); // missing is a warning, import still succeeds

    const MaterialReferenceIssue *issue = report.Find(MaterialReferenceIssueKind::MissingTexture);
    ASSERT_NE(issue, nullptr);
    const MaterialReferenceLocation &loc = issue->location;
    EXPECT_EQ(loc.materialIndex, 0u);
    EXPECT_EQ(loc.materialName, "HeroMaterial");
    EXPECT_EQ(loc.textureType, aiTextureType_DIFFUSE);
    EXPECT_EQ(loc.textureSlot, 0u);
    EXPECT_EQ(loc.propertyKey, "$tex.file");
    EXPECT_EQ(loc.propertySemantic, "Diffuse");
    EXPECT_EQ(loc.ordinal, 0u);
    EXPECT_EQ(loc.rawReference, "textures/hero_diffuse.png");
    EXPECT_EQ(loc.resolvedTarget, "/project/models/textures/hero_diffuse.png");
    EXPECT_NE(issue->message.find("HeroMaterial"), std::string::npos);
    EXPECT_NE(issue->message.find("hero_diffuse.png"), std::string::npos);
}

TEST(utMaterialReferenceIntegrity, MissingEmbeddedIndexIsLocated) {
    aiScene *scene = MakeScene({MakeTextureMaterial("BadEmbedded", "*7")});
    MaterialReferenceOptions options;
    options.checkFileSystem = false;

    const MaterialReferenceReport report = ValidateMaterialReferences(scene, options, nullptr);
    delete scene;

    ASSERT_EQ(report.Count(MaterialReferenceIssueKind::MissingTexture), 1u);
    const MaterialReferenceIssue *issue = report.Find(MaterialReferenceIssueKind::MissingTexture);
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->location.materialName, "BadEmbedded");
    EXPECT_EQ(issue->location.rawReference, "*7");
    EXPECT_NE(issue->message.find("*7"), std::string::npos);
    EXPECT_NE(issue->message.find("mTextures[7]"), std::string::npos);
}

// ---------------------------------------------------------------------------
// 3. Cyclic references: precise cycle nodes and bounded termination.
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, DetectsThreeNodeCycleWithChainPath) {
    MaterialReferenceGraphInput graph;
    graph.options.limits.maxChainDepth = 1024;
    graph.nodes = {
            MakeNode("A", "B", MaterialReferenceKind::GraphLink, 0),
            MakeNode("B", "C", MaterialReferenceKind::GraphLink, 1),
            MakeNode("C", "A", MaterialReferenceKind::GraphLink, 2)};

    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);

    EXPECT_EQ(report.cycles, 1u);
    ASSERT_EQ(report.Count(MaterialReferenceIssueKind::CyclicReference), 1u);
    const MaterialReferenceIssue *issue = report.Find(MaterialReferenceIssueKind::CyclicReference);
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->severity, MaterialReferenceSeverity::Error);
    EXPECT_NE(issue->location.chainPath.find("A -> B -> C -> A"), std::string::npos);
    ASSERT_EQ(issue->related.size(), 3u);
    EXPECT_EQ(issue->related[0].materialName, "A");
    EXPECT_EQ(issue->related[1].materialName, "B");
    EXPECT_EQ(issue->related[2].materialName, "C");
}

TEST(utMaterialReferenceIntegrity, DetectsSelfLoop) {
    MaterialReferenceGraphInput graph;
    graph.nodes = {MakeNode("Self", "Self")};

    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);

    EXPECT_EQ(report.cycles, 1u);
    ASSERT_EQ(report.Count(MaterialReferenceIssueKind::CyclicReference), 1u);
    EXPECT_NE(report.Find(MaterialReferenceIssueKind::CyclicReference)->location.chainPath.find(
                      "Self -> Self"),
            std::string::npos);
}

TEST(utMaterialReferenceIntegrity, DetectsLongCycleWithinDepthBudget) {
    constexpr uint32_t kCycleLength = 500;
    MaterialReferenceGraphInput graph;
    graph.options.limits.maxIndexEntries = 100000;
    graph.options.limits.maxChainDepth = 2048;
    for (uint32_t i = 0; i < kCycleLength; ++i) {
        const std::string id = "n" + std::to_string(i);
        const std::string next = "n" + std::to_string((i + 1) % kCycleLength);
        graph.nodes.push_back(MakeNode(id, next, MaterialReferenceKind::GraphLink, i));
    }

    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);

    EXPECT_EQ(report.cycles, 1u);
    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::CyclicReference), 1u);
    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::ChainTooLong), 0u);
}

// ---------------------------------------------------------------------------
// 4. Duplicate references: normalized-key grouping with every site located.
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, DuplicatePathsWithEquivalentSpellingsAreGrouped) {
    const std::string base = "/assets";
    FakeProbe probe;

    aiScene *scene = MakeScene({
            MakeTextureMaterial("MatA", "textures/shared.png"),
            MakeTextureMaterial("MatB", "./textures/shared.png"),
            MakeTextureMaterial("MatC", "textures/./shared.png")});
    const MaterialReferenceReport report =
            ValidateMaterialReferences(scene, OptionsWithBase(base), &probe);
    delete scene;

    EXPECT_EQ(report.duplicateGroups, 1u);
    EXPECT_EQ(report.duplicateOccurrences, 2u);
    ASSERT_EQ(report.Count(MaterialReferenceIssueKind::DuplicateReference), 1u);
    const MaterialReferenceIssue *issue = report.Find(MaterialReferenceIssueKind::DuplicateReference);
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->location.materialName, "MatA");
    EXPECT_EQ(issue->location.materialIndex, 0u);
    ASSERT_EQ(issue->related.size(), 2u);
    EXPECT_EQ(issue->related[0].materialName, "MatB");
    EXPECT_EQ(issue->related[0].materialIndex, 1u);
    EXPECT_EQ(issue->related[1].materialName, "MatC");
    EXPECT_EQ(issue->related[1].materialIndex, 2u);
    EXPECT_EQ(issue->severity, MaterialReferenceSeverity::Info);
}

TEST(utMaterialReferenceIntegrity, DuplicateGraphIdsAreReported) {
    MaterialReferenceGraphInput graph;
    graph.nodes = {MakeNode("SameId", "a", MaterialReferenceKind::GraphLink, 3),
            MakeNode("SameId", "b", MaterialReferenceKind::GraphLink, 7)};

    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);

    EXPECT_EQ(report.duplicateGroups, 1u);
    ASSERT_EQ(report.Count(MaterialReferenceIssueKind::DuplicateReference), 1u);
    const MaterialReferenceIssue *issue = report.Find(MaterialReferenceIssueKind::DuplicateReference);
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->location.materialIndex, 3u);
    ASSERT_EQ(issue->related.size(), 1u);
    EXPECT_EQ(issue->related[0].materialIndex, 7u);
}

// ---------------------------------------------------------------------------
// Robustness: forged paths, super-long chains, corrupted structures.
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, ForgedPathsAreHandledWithoutCrashAndObserved) {
    const std::vector<std::string> forged = {
            "/etc/passwd",
            "../../../../../../etc/shadow",
            "..\\..\\..\\windows\\system32\\config\\SAM",
            "\\\\evil-server\\share\\secret.png",
            "file:///etc/passwd",
            "C:\\Windows\\System32\\drivers\\etc\\hosts",
            std::string("embedded-nul\0-path.png", 20)};

    FakeProbe probe;
    for (const std::string &path : forged) {
        aiScene *scene = MakeScene({MakeTextureMaterial("Forged", path)});
        MaterialReferenceOptions options = OptionsWithBase("/work/assets");
        const MaterialReferenceReport report = ValidateMaterialReferences(scene, options, &probe);
        delete scene;

        EXPECT_GE(report.referencesSeen, 1u);
        for (const MaterialReferenceIssue &issue : report.issues) {
            EXPECT_FALSE(issue.message.empty());
            EXPECT_NE(issue.kind, MaterialReferenceIssueKind::NoIssue);
        }
    }

    // An over-long reference is rejected with a precise malformed finding.
    // aiString itself caps at AI_MAXLEN, so lower the component budget below
    // that bound to exercise the per-reference hard length enforcement.
    const std::string huge(2048, 'a');
    aiScene *scene = MakeScene({MakeTextureMaterial("Huge", huge)});
    MaterialReferenceOptions options = OptionsWithBase("/work/assets");
    options.limits.maxPathBytes = 64;
    const MaterialReferenceReport report = ValidateMaterialReferences(scene, options, &probe);
    delete scene;

    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::MalformedReference), 1u);
    EXPECT_GE(report.rejectedReferences, 1u);
    EXPECT_EQ(report.referencesIndexed, 0u);

    // The generic graph API accepts arbitrary std::string ids, so a 50k id
    // is rejected by the same length cap without copying it into the index.
    MaterialReferenceGraphInput graph;
    graph.options.limits.maxPathBytes = 4096;
    graph.nodes.push_back(MakeNode(std::string(50000, 'b'), "target"));
    const MaterialReferenceReport graphReport = ValidateMaterialReferenceGraph(graph);
    EXPECT_EQ(graphReport.Count(MaterialReferenceIssueKind::MalformedReference), 1u);
    EXPECT_EQ(graphReport.referencesIndexed, 0u);
}

TEST(utMaterialReferenceIntegrity, PathNormalizationLexicalCases) {
    EXPECT_EQ(NormalizeMaterialReferencePath("textures/a.png", "/proj"), "/proj/textures/a.png");
    EXPECT_EQ(NormalizeMaterialReferencePath("../t/a.png", "/proj/assets"), "/proj/t/a.png");
    EXPECT_EQ(NormalizeMaterialReferencePath("a/./b/../c.png", "/"), "/a/c.png");
    EXPECT_EQ(NormalizeMaterialReferencePath("x/../../y.png", "/root/dir"), "/root/y.png");
    EXPECT_EQ(NormalizeMaterialReferencePath("../../y.png", "/root/dir"), "/y.png");
    EXPECT_EQ(NormalizeMaterialReferencePath("..\\..\\x.png", "C:\\proj\\assets"), "C:/x.png");
    EXPECT_EQ(NormalizeMaterialReferencePath("textures\\a.png", "/proj"), "/proj/textures/a.png");

    uint32_t index = 0;
    EXPECT_TRUE(ParseEmbeddedMaterialReference("*12", index));
    EXPECT_EQ(index, 12u);
    EXPECT_FALSE(ParseEmbeddedMaterialReference("*", index));
    EXPECT_FALSE(ParseEmbeddedMaterialReference("*abc", index));
    EXPECT_FALSE(ParseEmbeddedMaterialReference("tex.png", index));
}

TEST(utMaterialReferenceIntegrity, SuperLongChainTriggersDepthCapAndTerminates) {
    constexpr uint32_t kChainLength = 5000;
    MaterialReferenceGraphInput graph;
    graph.options.limits.maxIndexEntries = 100000;
    graph.options.limits.maxChainDepth = 256;
    graph.nodes.reserve(kChainLength);
    for (uint32_t i = 0; i < kChainLength; ++i) {
        const std::string id = "chain_" + std::to_string(i);
        const std::string next = "chain_" + std::to_string(i + 1);
        graph.nodes.push_back(MakeNode(id, next));
    }

    const auto start = std::chrono::steady_clock::now();
    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();

    EXPECT_EQ(report.referencesSeen, kChainLength);
    EXPECT_GE(report.chainTruncations, 1u);
    EXPECT_GE(report.Count(MaterialReferenceIssueKind::ChainTooLong), 1u);
    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::CyclicReference), 0u);
    EXPECT_LT(elapsedMs, 5000);
}

TEST(utMaterialReferenceIntegrity, IndexEntryCapIsAHardMemoryBound) {
    constexpr uint32_t kChainLength = 200000;
    constexpr uint32_t kCap = 4096;
    MaterialReferenceGraphInput graph;
    graph.options.limits.maxIndexEntries = kCap;
    graph.options.limits.maxChainDepth = MaterialReferenceLimits::kHardMaxChainDepth;
    graph.nodes.reserve(kChainLength);
    for (uint32_t i = 0; i < kChainLength; ++i) {
        graph.nodes.push_back(MakeNode("capnode_" + std::to_string(i), "capnode_" + std::to_string(i + 1)));
    }

    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);

    EXPECT_EQ(report.referencesSeen, kChainLength);
    EXPECT_TRUE(report.indexCapped);
    EXPECT_LE(report.referencesIndexed, static_cast<uint64_t>(kCap));
    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::IndexCapacityExceeded), 1u);
    EXPECT_GT(report.rejectedReferences, 0u);
    // Counters stay exact even though detailed issues are bounded.
    EXPECT_GE(report.issues.size(), 1u);
}

TEST(utMaterialReferenceIntegrity, IssueVectorCapKeepsCountersExact) {
    MaterialReferenceGraphInput graph;
    graph.options.limits.maxIssues = 2;
    for (uint32_t i = 0; i < 20; ++i) {
        graph.nodes.push_back(MakeNode("dangling_" + std::to_string(i), "missing_target_" + std::to_string(i)));
    }

    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);

    EXPECT_TRUE(report.reportCapped);
    EXPECT_EQ(report.missingReferences, 20u);
    EXPECT_LE(report.issues.size(), 2u);
    EXPECT_NE(report.Find(MaterialReferenceIssueKind::ReportCapacityExceeded), nullptr);
}

TEST(utMaterialReferenceIntegrity, NullSceneAndInconsistentArraysAreRejectedObservably) {
    const MaterialReferenceReport nullReport = ValidateMaterialReferences(nullptr);
    EXPECT_TRUE(nullReport.corrupted);
    EXPECT_TRUE(nullReport.HasErrors());
    EXPECT_EQ(nullReport.Count(MaterialReferenceIssueKind::CorruptedAsset), 1u);

    aiScene *nullMaterials = new aiScene();
    nullMaterials->mNumMaterials = 3;
    nullMaterials->mMaterials = nullptr;
    const MaterialReferenceReport badArray = ValidateMaterialReferences(nullMaterials);
    delete nullMaterials;
    EXPECT_TRUE(badArray.corrupted);
    EXPECT_GE(badArray.Count(MaterialReferenceIssueKind::CorruptedAsset), 1u);

    aiScene *bogusCount = new aiScene();
    bogusCount->mNumMaterials = 0xFFFFFFFFu;
    bogusCount->mMaterials = nullptr;
    const MaterialReferenceReport bogus = ValidateMaterialReferences(bogusCount);
    delete bogusCount;
    EXPECT_EQ(bogus.Count(MaterialReferenceIssueKind::CorruptedAsset), 1u);

    aiScene *nullMaterialSlot = MakeScene({nullptr});
    const MaterialReferenceReport nullSlot = ValidateMaterialReferences(nullMaterialSlot);
    delete nullMaterialSlot;
    ASSERT_GE(nullSlot.Count(MaterialReferenceIssueKind::CorruptedAsset), 1u);
    EXPECT_NE(nullSlot.Find(MaterialReferenceIssueKind::CorruptedAsset)->location.materialIndex,
            kInvalidMaterialIndex);
}

TEST(utMaterialReferenceIntegrity, NullAndMalformedPropertiesDoNotCrash) {
    // Material whose property array count is non-zero but pointer is null.
    aiMaterial *nullProps = new aiMaterial();
    nullProps->mNumProperties = 2;
    nullProps->mProperties = nullptr;
    aiScene *sceneA = MakeScene({nullProps});
    const MaterialReferenceReport reportA = ValidateMaterialReferences(sceneA);
    EXPECT_GE(reportA.Count(MaterialReferenceIssueKind::CorruptedAsset), 1u);
    // The aiMaterial destructor walks mProperties; neutralize the bogus count
    // before releasing the scene so cleanup stays well defined.
    nullProps->mNumProperties = 0;
    delete sceneA;

    // Material with a null property slot.
    aiMaterial *nullPropSlot = MakeTextureMaterial("WithNullProp", "tex.png");
    const unsigned int capacity = nullPropSlot->mNumAllocated + 2;
    aiMaterialProperty **grown = new aiMaterialProperty *[capacity]();
    for (unsigned int i = 0; i < nullPropSlot->mNumProperties; ++i) {
        grown[i] = nullPropSlot->mProperties[i];
    }
    delete[] nullPropSlot->mProperties;
    nullPropSlot->mProperties = grown;
    nullPropSlot->mNumAllocated = capacity;
    grown[nullPropSlot->mNumProperties++] = nullptr;

    aiScene *sceneB = MakeScene({nullPropSlot});
    const MaterialReferenceReport reportB = ValidateMaterialReferences(sceneB);
    // The null slot is reported; the real texture property is still processed.
    EXPECT_GE(reportB.Count(MaterialReferenceIssueKind::CorruptedAsset), 1u);
    delete sceneB;
}

TEST(utMaterialReferenceIntegrity, InflatedAiStringLengthIsBounded) {
    aiMaterial *material = MakeTextureMaterial("CorruptLength", "textures/ok.png");
    ASSERT_GT(material->mNumProperties, 0u);
    aiMaterialProperty *textureProp = nullptr;
    for (unsigned int i = 0; i < material->mNumProperties; ++i) {
        if (std::strcmp(material->mProperties[i]->mKey.data, "$tex.file") == 0) {
            textureProp = material->mProperties[i];
            break;
        }
    }
    ASSERT_NE(textureProp, nullptr);
    // Corrupt the declared aiString length; SafeAiString must stay inside data[AI_MAXLEN].
    textureProp->mKey.length = 0xFFFFFFu;

    const std::string key = NormalizeMaterialReferencePath("textures/ok.png", "/assets");
    FakeProbe probe({key});
    aiScene *scene = MakeScene({material});
    const MaterialReferenceReport report = ValidateMaterialReferences(scene, OptionsWithBase("/assets"), &probe);
    delete scene;

    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::MissingTexture), 0u);
    EXPECT_TRUE(report.AllResolved());
}

TEST(utMaterialReferenceIntegrity, UndecodableStringPropertyIsReported) {
    aiMaterial *material = new aiMaterial();
    aiMaterialProperty *prop = new aiMaterialProperty();
    prop->mKey.Set("$tex.file");
    prop->mType = aiPTI_String;
    prop->mSemantic = aiTextureType_DIFFUSE;
    prop->mIndex = 0;
    prop->mDataLength = 8; // claims 4 length bytes + 4 payload, but payload is not a valid aiString
    prop->mData = new char[prop->mDataLength];
    const uint32_t bogusLength = 1000; // exceeds AI_MAXLEN-1 -> decoder rejects
    std::memcpy(prop->mData, &bogusLength, sizeof(bogusLength));
    std::memset(prop->mData + 4, 0, 4);
    // Attach the crafted property into the material's default property array.
    material->mProperties[0] = prop;
    material->mNumProperties = 1;

    aiScene *scene = MakeScene({material});
    const MaterialReferenceReport report = ValidateMaterialReferences(scene);
    delete scene;

    EXPECT_EQ(report.Count(MaterialReferenceIssueKind::MalformedReference), 1u);
    EXPECT_GE(report.rejectedReferences, 1u);
}

// ---------------------------------------------------------------------------
// End-to-end through the real import pipeline (OBJ + MTL on disk).
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, ImporterRunsCheckAndExposesReport) {
    TempAsset asset;
    WriteIntegrityAsset(asset);

    Assimp::Importer importer;
    const aiScene *scene = importer.ReadFile(asset.PathString("integrity.obj"), 0);
    ASSERT_NE(scene, nullptr) << importer.GetErrorString();

    const MaterialReferenceReport *report = importer.GetMaterialReferenceReport();
    ASSERT_NE(report, nullptr);

    EXPECT_EQ(report->Count(MaterialReferenceIssueKind::MissingTexture), 1u);
    const MaterialReferenceIssue *missing = report->Find(MaterialReferenceIssueKind::MissingTexture);
    ASSERT_NE(missing, nullptr);
    EXPECT_EQ(missing->location.materialName, "MissingMat");
    EXPECT_EQ(missing->location.textureType, aiTextureType_DIFFUSE);
    EXPECT_NE(missing->location.resolvedTarget.find("textures/missing.png"), std::string::npos);
    EXPECT_TRUE(fs::exists(asset.Dir() / "textures" / "missing.png") == false);

    EXPECT_EQ(report->Count(MaterialReferenceIssueKind::DuplicateReference), 1u);
    const MaterialReferenceIssue *duplicate = report->Find(MaterialReferenceIssueKind::DuplicateReference);
    ASSERT_NE(duplicate, nullptr);
    EXPECT_EQ(duplicate->location.materialName, "SharedA");
    ASSERT_EQ(duplicate->related.size(), 1u);
    EXPECT_EQ(duplicate->related[0].materialName, "SharedB");

    // The complete texture (good.png) must not be flagged as missing.
    for (const MaterialReferenceIssue &issue : report->issues) {
        if (issue.kind == MaterialReferenceIssueKind::MissingTexture) {
            EXPECT_EQ(issue.message.find("good.png"), std::string::npos);
        }
    }

    // The check is read-only: the scene still contains the four authored
    // materials (the OBJ importer additionally inserts a DefaultMaterial).
    EXPECT_GE(scene->mNumMaterials, 4u);
}

TEST(utMaterialReferenceIntegrity, ImporterCheckCanBeDisabled) {
    TempAsset asset;
    WriteIntegrityAsset(asset);

    Assimp::Importer importer;
    importer.SetPropertyInteger(AI_CONFIG_IMPORT_MATERIAL_REFERENCE_CHECK, 0);
    const aiScene *scene = importer.ReadFile(asset.PathString("integrity.obj"), 0);
    ASSERT_NE(scene, nullptr) << importer.GetErrorString();
    EXPECT_EQ(importer.GetMaterialReferenceReport(), nullptr);
}

TEST(utMaterialReferenceIntegrity, CheckRunsWithPostProcessingAndShippedModel) {
    const std::string model = std::string(ASSIMP_TEST_MODELS_DIR) + "/OBJ/cube_usemtl.obj";
    ASSERT_TRUE(fs::exists(model)) << model;

    Assimp::Importer importer;
    const aiScene *scene = importer.ReadFile(model, aiProcess_Triangulate);
    ASSERT_NE(scene, nullptr) << importer.GetErrorString();

    const MaterialReferenceReport *report = importer.GetMaterialReferenceReport();
    ASSERT_NE(report, nullptr);
    EXPECT_EQ(report->Count(MaterialReferenceIssueKind::MissingTexture), 0u);
    EXPECT_EQ(report->referencesSeen, 0u); // cube_usemtl.mtl has no map_* references
}

// ---------------------------------------------------------------------------
// Thread safety: concurrent validation on a shared const scene and concurrent
// imports through independent Importer instances.
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, ConcurrentValidationOfSharedSceneHasNoRaces) {
    const std::string base = "/assets";
    FakeProbe probe; // empty: every external reference is missing

    aiScene *scene = MakeScene({
            MakeTextureMaterial("SharedA", "tex/missing.png"),
            MakeTextureMaterial("SharedB", "tex/missing.png")});
    const MaterialReferenceOptions options = OptionsWithBase(base);

    constexpr uint32_t kThreads = 8;
    constexpr uint32_t kIterations = 200;
    std::vector<std::atomic<bool>> results(kThreads);
    for (auto &flag : results) {
        flag.store(true);
    }

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            bool ok = true;
            for (uint32_t i = 0; i < kIterations; ++i) {
                const MaterialReferenceReport report = ValidateMaterialReferences(scene, options, &probe);
                if (report.Count(MaterialReferenceIssueKind::MissingTexture) != 2u ||
                    report.Count(MaterialReferenceIssueKind::DuplicateReference) != 1u) {
                    ok = false;
                    break;
                }
            }
            results[t].store(ok);
        });
    }
    for (std::thread &thread : threads) {
        thread.join();
    }
    delete scene;

    for (const std::atomic<bool> &flag : results) {
        EXPECT_TRUE(flag.load());
    }
}

TEST(utMaterialReferenceIntegrity, ConcurrentImportsUseIndependentImporters) {
    TempAsset asset;
    WriteIntegrityAsset(asset);
    const std::string modelPath = asset.PathString("integrity.obj");

    constexpr uint32_t kThreads = 8;
    constexpr uint32_t kIterations = 5;
    std::vector<std::atomic<int>> missingCounts(kThreads);
    std::vector<std::atomic<int>> duplicateCounts(kThreads);
    std::vector<std::atomic<bool>> importOk(kThreads);
    for (uint32_t t = 0; t < kThreads; ++t) {
        missingCounts[t].store(-1);
        duplicateCounts[t].store(-1);
        importOk[t].store(false);
    }

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            int missing = -1;
            int duplicates = -1;
            bool ok = true;
            for (uint32_t i = 0; i < kIterations; ++i) {
                Assimp::Importer importer;
                const aiScene *scene = importer.ReadFile(modelPath, 0);
                if (scene == nullptr) {
                    ok = false;
                    break;
                }
                const MaterialReferenceReport *report = importer.GetMaterialReferenceReport();
                if (report == nullptr) {
                    ok = false;
                    break;
                }
                missing = static_cast<int>(report->Count(MaterialReferenceIssueKind::MissingTexture));
                duplicates = static_cast<int>(report->Count(MaterialReferenceIssueKind::DuplicateReference));
                if (missing != 1 || duplicates != 1) {
                    ok = false;
                    break;
                }
            }
            missingCounts[t].store(missing);
            duplicateCounts[t].store(duplicates);
            importOk[t].store(ok);
        });
    }
    for (std::thread &thread : threads) {
        thread.join();
    }

    for (uint32_t t = 0; t < kThreads; ++t) {
        EXPECT_TRUE(importOk[t].load()) << "thread " << t;
        EXPECT_EQ(missingCounts[t].load(), 1);
        EXPECT_EQ(duplicateCounts[t].load(), 1);
    }
}

// ---------------------------------------------------------------------------
// Scale smoke: linear time and bounded work on a large graph. The strict
// 1.10x overhead gate is enforced by the material_reference_integrity_bench
// executable, which compares enabled vs disabled import end-to-end.
// ---------------------------------------------------------------------------
TEST(utMaterialReferenceIntegrity, LargeGraphRunsInLinearBoundedTime) {
    constexpr uint32_t kNodes = 100000;
    MaterialReferenceGraphInput graph;
    graph.options.limits.maxIndexEntries = 200000;
    graph.options.limits.maxChainDepth = MaterialReferenceLimits::kHardMaxChainDepth;
    graph.nodes.reserve(kNodes);
    for (uint32_t i = 0; i < kNodes; ++i) {
        graph.nodes.push_back(
                MakeNode("scale_" + std::to_string(i), "scale_" + std::to_string(i + 1)));
    }

    const auto start = std::chrono::steady_clock::now();
    const MaterialReferenceReport report = ValidateMaterialReferenceGraph(graph);
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();

    EXPECT_EQ(report.referencesSeen, kNodes);
    EXPECT_EQ(report.referencesIndexed, kNodes);
    EXPECT_GE(report.chainTruncations, 1u);
    EXPECT_LT(elapsedMs, 5000);
}
