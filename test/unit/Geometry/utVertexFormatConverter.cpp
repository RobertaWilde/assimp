/*
---------------------------------------------------------------------------
Open Asset Import Library (assimp)
---------------------------------------------------------------------------

Copyright (c) 2006-2026, assimp team

All rights reserved.

Redistribution and use of this software in source and binary forms,
with or without modification, are permitted provided that the
following conditions are met:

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

#include <assimp/VertexFormatConverter.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace Assimp;

TEST(utVertexFormatConverter, half_conversion_and_saturation) {
    EXPECT_EQ(VertexFormatConverter::FloatToHalf(1.0f), 0x3c00u);
    EXPECT_NEAR(VertexFormatConverter::HalfToFloat(0x3c00u), 1.0, 1e-7);
    EXPECT_NEAR(VertexFormatConverter::HalfToFloat(
                        VertexFormatConverter::FloatToHalf(0.1f)),
            0.0999755859375, 1e-7);

    bool saturated = false;
    EXPECT_EQ(VertexFormatConverter::FloatToHalf(65504.0f, &saturated), 0x7bffu);
    EXPECT_FALSE(saturated);
    EXPECT_EQ(VertexFormatConverter::FloatToHalf(70000.0f, &saturated), 0x7bffu);
    EXPECT_TRUE(saturated);
}

TEST(utVertexFormatConverter, float_to_half_precision_table_and_no_write_on_reject) {
    std::vector<float> source = {0.1f};
    uint16_t target = 0xa5a5u;
    VertexFormatConversionResult result;

    EXPECT_FALSE(VertexFormatConverter::Convert(source.data(), &target,
            source.size(), VertexFormat(VertexFormatType::Float32, 1),
            VertexFormat(VertexFormatType::Float16, 1), result, 0.0));
    EXPECT_FALSE(result.accepted);
    EXPECT_FALSE(result.converted);
    EXPECT_EQ(target, 0xa5a5u);
    EXPECT_GT(result.table.maxError(), 0.0);
    EXPECT_EQ(result.table.entries.size(), 1u);
    EXPECT_EQ(result.table.entries[0].attribute, VertexAttribute::Custom);
    EXPECT_EQ(result.table.entries[0].source.type, VertexFormatType::Float32);
    EXPECT_EQ(result.table.entries[0].target.type, VertexFormatType::Float16);

    result = VertexFormatConversionResult();
    EXPECT_TRUE(VertexFormatConverter::Convert(source.data(), &target,
            source.size(), VertexFormat(VertexFormatType::Float32, 1),
            VertexFormat(VertexFormatType::Float16, 1), result));
    EXPECT_TRUE(result.accepted);
    EXPECT_TRUE(result.converted);
    EXPECT_NEAR(VertexFormatConverter::HalfToFloat(target), 0.1, 3e-5);
}

TEST(utVertexFormatConverter, normalized_unsigned_and_signed_integer_targets) {
    std::vector<float> unsignedSource = {0.0f, 0.25f, 0.5f, 1.0f};
    std::vector<uint8_t> unsignedTarget(unsignedSource.size());
    VertexFormatConversionResult unsignedResult;
    EXPECT_TRUE(VertexFormatConverter::Convert(unsignedSource.data(),
            unsignedTarget.data(), unsignedSource.size(),
            VertexFormat(VertexFormatType::Float32, 1),
            VertexFormat(VertexFormatType::UInt8, 1, true), unsignedResult));
    EXPECT_EQ(unsignedTarget[0], 0u);
    EXPECT_EQ(unsignedTarget[1], 64u);
    EXPECT_EQ(unsignedTarget[2], 128u);
    EXPECT_EQ(unsignedTarget[3], 255u);
    EXPECT_NEAR(unsignedResult.maxError, 1.0 / 510.0, 1e-12);

    std::vector<float> signedSource = {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f};
    std::vector<int8_t> signedTarget(signedSource.size());
    VertexFormatConversionResult signedResult;
    EXPECT_TRUE(VertexFormatConverter::Convert(signedSource.data(),
            signedTarget.data(), signedSource.size(),
            VertexFormat(VertexFormatType::Float32, 1),
            VertexFormat(VertexFormatType::Int8, 1, true), signedResult));
    EXPECT_EQ(signedTarget[0], -127);
    EXPECT_EQ(signedTarget[1], -64);
    EXPECT_EQ(signedTarget[2], 0);
    EXPECT_EQ(signedTarget[3], 64);
    EXPECT_EQ(signedTarget[4], 127);
    EXPECT_NEAR(signedResult.maxError, 1.0 / 254.0, 1e-12);
}

TEST(utVertexFormatConverter, normalized_integer_source_decoding) {
    std::vector<uint8_t> source = {0u, 128u, 255u};
    std::vector<float> target(source.size());
    VertexFormatConversionResult result;
    EXPECT_TRUE(VertexFormatConverter::Convert(source.data(), target.data(),
            source.size(), VertexFormat(VertexFormatType::UInt8, 1, true),
            VertexFormat(VertexFormatType::Float32, 1), result));
    EXPECT_NEAR(target[0], 0.0, 1e-7);
    EXPECT_NEAR(target[1], 128.0 / 255.0, 1e-7);
    EXPECT_NEAR(target[2], 1.0, 1e-7);
    EXPECT_LT(result.maxError, 1e-7);
}

TEST(utVertexFormatConverter, out_of_range_values_saturate) {
    std::vector<float> source = {-2.0f, 2.0f, 1000000.0f};
    std::vector<uint8_t> target(source.size());
    VertexFormatConversionResult result;
    EXPECT_TRUE(VertexFormatConverter::Convert(source.data(), target.data(),
            source.size(), VertexFormat(VertexFormatType::Float32, 1),
            VertexFormat(VertexFormatType::UInt8, 1, true), result));
    EXPECT_EQ(target[0], 0u);
    EXPECT_EQ(target[1], 255u);
    EXPECT_EQ(target[2], 255u);
    EXPECT_EQ(result.saturatedComponents, 3u);

    std::vector<float> halfSource = {70000.0f, -70000.0f};
    std::vector<uint16_t> halfTarget(halfSource.size());
    VertexFormatConversionResult halfResult;
    EXPECT_TRUE(VertexFormatConverter::Convert(halfSource.data(), halfTarget.data(),
            halfSource.size(), VertexFormat(VertexFormatType::Float32, 1),
            VertexFormat(VertexFormatType::Float16, 1), halfResult));
    EXPECT_EQ(halfTarget[0], 0x7bffu);
    EXPECT_EQ(halfTarget[1], 0xfbffu);
    EXPECT_EQ(halfResult.saturatedComponents, 2u);
}

TEST(utVertexFormatConverter, missing_attributes_are_reported_and_skipped) {
    aiMesh mesh;
    mesh.mNumVertices = 2;
    mesh.mVertices = new aiVector3D[mesh.mNumVertices];
    mesh.mVertices[0] = aiVector3D(0.1f, 2.0f, 3.0f);
    mesh.mVertices[1] = aiVector3D(-0.1f, 4.0f, 5.0f);

    std::vector<VertexFormatRule> rules;
    VertexFormatRule position;
    position.attribute = VertexAttribute::Position;
    position.source = VertexFormat::AiReal(3);
    position.target = VertexFormat(VertexFormatType::Float16, 3);
    rules.push_back(position);

    VertexFormatRule normal;
    normal.attribute = VertexAttribute::Normal;
    normal.source = VertexFormat::AiReal(3);
    normal.target = VertexFormat(VertexFormatType::Float16, 3);
    rules.push_back(normal);

    VertexFormatRule texCoord;
    texCoord.attribute = VertexAttribute::TextureCoordinate;
    texCoord.source = VertexFormat::AiReal(3);
    texCoord.target = VertexFormat(VertexFormatType::Float16, 3);
    rules.push_back(texCoord);

    VertexFormatConversionResult result;
    EXPECT_TRUE(VertexFormatConverter::Convert(mesh, rules, result));
    EXPECT_TRUE(result.accepted);
    EXPECT_TRUE(result.converted);
    EXPECT_EQ(result.convertedComponents, 6u);
    EXPECT_GT(result.table.entries[0].maxError, 0.0);
    EXPECT_FALSE(result.table.entries[1].present);
    EXPECT_FALSE(result.table.entries[2].present);
    EXPECT_EQ(result.table.entries[1].maxError, 0.0);
    EXPECT_EQ(result.table.entries[2].maxError, 0.0);

    delete[] mesh.mVertices;
    mesh.mVertices = nullptr;
}

TEST(utVertexFormatConverter, ten_million_vertices_under_one_second) {
    constexpr size_t vertexCount = 10000000;
    constexpr size_t componentCount = 3;
    std::vector<float> source(vertexCount * componentCount);
    for (size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<float>(i % 1000) * 0.001f;
    }
    std::vector<uint16_t> target(source.size());

    const auto start = std::chrono::steady_clock::now();
    VertexFormatConversionResult result;
    const bool converted = VertexFormatConverter::Convert(source.data(),
            target.data(), vertexCount, VertexFormat(VertexFormatType::Float32, 3),
            VertexFormat(VertexFormatType::Float16, 3), result);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);

    EXPECT_TRUE(converted);
    EXPECT_TRUE(result.accepted);
    EXPECT_TRUE(result.converted);
    EXPECT_EQ(result.convertedComponents, source.size());
#ifdef NDEBUG
    EXPECT_LT(elapsed.count(), 1000);
#else
    // Unoptimized test builds carry too much call overhead for this to be
    // a meaningful production throughput assertion.
    EXPECT_LT(elapsed.count(), 3000);
#endif
}
