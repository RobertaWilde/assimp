/*
Open Asset Import Library (assimp)
----------------------------------------------------------------------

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

----------------------------------------------------------------------
*/

/** @file VertexFormatConverter.h
 *
 *  Precision-aware conversion of per-vertex attributes.
 *
 *  A conversion is split into two phases:
 *    1. Evaluate() walks the source data and builds a table containing
 *       attribute, source format, target format and the measured maximum
 *       error. Nothing is written in this phase.
 *    2. Convert() checks that table against the configured error budget.
 *       Only when every present attribute passes the target buffer is
 *       modified.
 *
 *  Integer targets are rounded to nearest and saturated to their declared
 *  bit width. Normalized integer targets use the regular GPU convention:
 *  unsigned values map to [0, 1] and signed values map to [-1, 1].
 */
#pragma once
#ifndef AI_VERTEX_FORMAT_CONVERTER_H_INC
#define AI_VERTEX_FORMAT_CONVERTER_H_INC

#include <assimp/defs.h>
#include <assimp/mesh.h>
#include <assimp/types.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace Assimp {

// ---------------------------------------------------------------------------
/** @brief Storage type of a single vertex-format component. */
enum class VertexFormatType : uint8_t {
    Float16,
    Float32,
    Float64,
    Int8,
    UInt8,
    Int16,
    UInt16,
    Int32,
    UInt32
};

// ---------------------------------------------------------------------------
/** @brief A packed vertex attribute format.
 *
 *  Components are tightly packed in declaration order. The format only
 *  describes storage; the semantic attribute is supplied separately.
 */
struct ASSIMP_API VertexFormat {
    VertexFormatType type = VertexFormatType::Float32;
    uint8_t componentCount = 3;
    bool normalized = false;

    constexpr VertexFormat() = default;

    constexpr VertexFormat(VertexFormatType componentType,
            uint8_t components, bool isNormalized = false) :
            type(componentType),
            componentCount(components),
            normalized(isNormalized) {
        // empty
    }

    /// @brief Number of bits used by one component.
    unsigned int bitWidth() const {
        switch (type) {
        case VertexFormatType::Float16:
        case VertexFormatType::Int16:
        case VertexFormatType::UInt16:
            return 16;
        case VertexFormatType::Float64:
            return 64;
        case VertexFormatType::Int8:
        case VertexFormatType::UInt8:
            return 8;
        case VertexFormatType::Float32:
        case VertexFormatType::Int32:
        case VertexFormatType::UInt32:
            return 32;
        }
        return 0;
    }

    /// @brief Number of bytes used by one component.
    unsigned int bytesPerComponent() const {
        return bitWidth() / 8;
    }

    /// @brief Number of bytes used by one vertex in this format.
    size_t bytesPerVertex() const {
        return static_cast<size_t>(bytesPerComponent()) * componentCount;
    }

    bool isFloatingPoint() const {
        return type == VertexFormatType::Float16 ||
               type == VertexFormatType::Float32 ||
               type == VertexFormatType::Float64;
    }

    bool isInteger() const {
        return !isFloatingPoint();
    }

    bool isSignedInteger() const {
        return type == VertexFormatType::Int8 ||
               type == VertexFormatType::Int16 ||
               type == VertexFormatType::Int32;
    }

    bool isValid() const {
        return componentCount > 0 && componentCount <= 4 &&
               (!normalized || isSignedInteger() || type == VertexFormatType::UInt8 ||
                       type == VertexFormatType::UInt16 || type == VertexFormatType::UInt32);
    }

    /// @brief Human readable format name, for example "Float16x3".
    std::string ToString() const;

    /// @brief Format matching Assimp's current in-memory vertex storage.
    static constexpr VertexFormat AiReal(uint8_t components) {
        return VertexFormat(
#ifdef ASSIMP_DOUBLE_PRECISION
                VertexFormatType::Float64,
#else
                VertexFormatType::Float32,
#endif
                components, false);
    }
};

// ---------------------------------------------------------------------------
/** @brief Semantic attribute addressed by a conversion rule. */
enum class VertexAttribute : uint8_t {
    Position,
    Normal,
    Tangent,
    Bitangent,
    TextureCoordinate,
    Color,
    Custom
};

// ---------------------------------------------------------------------------
/** @brief One requested attribute conversion.
 *
 *  Rules are evaluated against the current aiMesh source formats. Missing
 *  attributes are represented by a table row with present == false and are
 *  not considered a failure.
 */
struct VertexFormatRule {
    VertexAttribute attribute = VertexAttribute::Position;
    uint8_t index = 0;
    VertexFormat source = VertexFormat::AiReal(3);
    VertexFormat target;
    double maximumAllowedError = std::numeric_limits<double>::infinity();
};

// ---------------------------------------------------------------------------
/** @brief A row in the attribute/source/target/max-error precision table. */
struct ASSIMP_API VertexFormatTableEntry {
    VertexAttribute attribute = VertexAttribute::Position;
    uint8_t index = 0;
    VertexFormat source;
    VertexFormat target;

    /// @brief Distinguishes a missing attribute from an invalid rule.
    bool present = false;

    /// @brief False when the rule or format pair cannot be applied.
    bool valid = true;

    /// @brief Maximum absolute error measured by the pre-conversion scan.
    double maxError = 0.0;

    /// @brief Maximum relative error measured by the pre-conversion scan.
    double maxRelativeError = 0.0;

    /// @brief Error budget used to accept or reject the conversion.
    double maximumAllowedError = std::numeric_limits<double>::infinity();

    size_t componentCount = 0;
    size_t saturatedComponents = 0;

    bool withinTolerance() const {
        return valid && (!present || maxError <= maximumAllowedError);
    }

    std::string AttributeName() const;
};

// ---------------------------------------------------------------------------
/** @brief Result of applying the precision table to some source data.
 *
 *  Rows always correspond, in order, to the supplied rules. A conversion
 *  only starts when accepted() is true.
 */
class ASSIMP_API VertexFormatTable {
public:
    std::vector<VertexFormatTableEntry> entries;

    bool accepted() const;
    const VertexFormatTableEntry *find(VertexAttribute attribute,
            uint8_t index = 0) const;
    double maxError() const;
    double maxRelativeError() const;
    size_t saturatedComponents() const;

    /// @brief CSV rendering with the mandatory attribute/source/target/error columns.
    std::string ToString() const;
};

// ---------------------------------------------------------------------------
/** @brief Outcome of an evaluated and, if accepted, performed conversion. */
struct VertexFormatConversionResult {
    VertexFormatTable table;
    bool accepted = false;
    bool converted = false;
    size_t vertexCount = 0;
    size_t convertedComponents = 0;
    double maxError = 0.0;
    size_t saturatedComponents = 0;
};

// ---------------------------------------------------------------------------
/** @brief Precision-aware packed vertex-format converter.
 *
 *  All conversions are saturating. The two Evaluate overloads never modify
 *  their input. The Convert overloads call Evaluate first and leave the
 *  destination untouched when the precision budget is exceeded.
 */
class ASSIMP_API VertexFormatConverter {
public:
    /// @brief Evaluate a raw, tightly packed vertex stream.
    static VertexFormatTable Evaluate(const void *source, size_t vertexCount,
            const VertexFormat &sourceFormat, const VertexFormat &targetFormat,
            double maximumAllowedError = std::numeric_limits<double>::infinity());

    /// @brief Evaluate and convert a raw, tightly packed vertex stream.
    static bool Convert(const void *source, void *target, size_t vertexCount,
            const VertexFormat &sourceFormat, const VertexFormat &targetFormat,
            VertexFormatConversionResult &result,
            double maximumAllowedError = std::numeric_limits<double>::infinity());

    /// @brief Evaluate all rules against an aiMesh without changing it.
    static VertexFormatTable Evaluate(const aiMesh &mesh,
            const std::vector<VertexFormatRule> &rules);

    /// @brief Quantize matching aiMesh attributes in place if the table passes.
    static bool Convert(aiMesh &mesh,
            const std::vector<VertexFormatRule> &rules,
            VertexFormatConversionResult &result);

    /// @brief IEEE 754 binary16 to binary32 conversion.
    static float HalfToFloat(uint16_t value);

    /// @brief IEEE 754 binary32 to binary16 conversion with saturation.
    /// @param saturated Set to true when the value was clamped to finite 16-bit range.
    static uint16_t FloatToHalf(float value, bool *saturated = nullptr);

    /// @brief Quantize to a signed or unsigned normalized integer.
    /// @param bits Width in bits.
    /// @param isSigned Selects signed normalized range [-1, 1] or unsigned [0, 1].
    /// @param saturated Set to true when the input was outside the target range.
    static int64_t QuantizeNormalized(double value, unsigned int bits, bool isSigned,
            bool *saturated = nullptr);
};

/// @brief Printable name of a format type.
ASSIMP_API const char *GetVertexFormatTypeName(VertexFormatType type);

/// @brief Printable name of an attribute.
ASSIMP_API const char *GetVertexAttributeName(VertexAttribute attribute);

} // namespace Assimp

#endif // AI_VERTEX_FORMAT_CONVERTER_H_INC
