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

#include <assimp/VertexFormatConverter.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>

#ifndef ASSIMP_VFC_HAS_F16C
#if (defined(__i386__) || defined(__x86_64__)) && (defined(__GNUC__) || defined(__clang__))
#define ASSIMP_VFC_HAS_F16C 1
#else
#define ASSIMP_VFC_HAS_F16C 0
#endif
#endif

#if ASSIMP_VFC_HAS_F16C
#include <immintrin.h>
#endif

namespace Assimp {

namespace {

#if ASSIMP_VFC_HAS_F16C
__attribute__((target("f16c"))) uint16_t HardwareFloatToHalf(float value) {
    return _cvtss_sh(value, _MM_FROUND_TO_NEAREST_INT);
}

__attribute__((target("f16c"))) float HardwareHalfToFloat(uint16_t value) {
    return _cvtsh_ss(value);
}

using FloatToHalfFunction = uint16_t (*)(float);
using HalfToFloatFunction = float (*)(uint16_t);

FloatToHalfFunction SelectFloatToHalf() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("f16c") ? &HardwareFloatToHalf : nullptr;
}

HalfToFloatFunction SelectHalfToFloat() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("f16c") ? &HardwareHalfToFloat : nullptr;
}

const FloatToHalfFunction floatToHalfHardware = SelectFloatToHalf();
const HalfToFloatFunction halfToFloatHardware = SelectHalfToFloat();
#endif

template <typename T>
T LoadBits(const uint8_t *source) {
    T value;
    std::memcpy(&value, source, sizeof(T));
    return value;
}

template <typename T>
void StoreBits(uint8_t *target, T value) {
    std::memcpy(target, &value, sizeof(T));
}

double DecodeInteger(int64_t raw, const VertexFormat &format) {
    if (!format.normalized) {
        return static_cast<double>(raw);
    }

    if (format.isSignedInteger()) {
        const double scale = static_cast<double>((int64_t(1) << (format.bitWidth() - 1)) - 1);
        return std::max(static_cast<double>(raw) / scale, -1.0);
    }

    const double scale = static_cast<double>((int64_t(1) << format.bitWidth()) - 1);
    return static_cast<double>(raw) / scale;
}

double DecodeComponent(const uint8_t *source, const VertexFormat &format) {
    switch (format.type) {
    case VertexFormatType::Float16: {
        return static_cast<double>(VertexFormatConverter::HalfToFloat(LoadBits<uint16_t>(source)));
    }
    case VertexFormatType::Float32:
        return static_cast<double>(LoadBits<float>(source));
    case VertexFormatType::Float64:
        return LoadBits<double>(source);
    case VertexFormatType::Int8:
        return DecodeInteger(LoadBits<int8_t>(source), format);
    case VertexFormatType::UInt8:
        return DecodeInteger(LoadBits<uint8_t>(source), format);
    case VertexFormatType::Int16:
        return DecodeInteger(LoadBits<int16_t>(source), format);
    case VertexFormatType::UInt16:
        return DecodeInteger(LoadBits<uint16_t>(source), format);
    case VertexFormatType::Int32:
        return DecodeInteger(LoadBits<int32_t>(source), format);
    case VertexFormatType::UInt32:
        return DecodeInteger(static_cast<int64_t>(LoadBits<uint32_t>(source)), format);
    }
    return 0.0;
}

void IntegerRange(unsigned int bits, bool isSigned, int64_t &minimum, int64_t &maximum) {
    if (isSigned) {
        maximum = (int64_t(1) << (bits - 1)) - 1;
        minimum = -(int64_t(1) << (bits - 1));
    } else {
        minimum = 0;
        maximum = (int64_t(1) << bits) - 1;
    }
}

void StoreInteger(uint8_t *target, VertexFormatType type, int64_t value) {
    switch (type) {
    case VertexFormatType::Int8:
        StoreBits<int8_t>(target, static_cast<int8_t>(value));
        break;
    case VertexFormatType::UInt8:
        StoreBits<uint8_t>(target, static_cast<uint8_t>(value));
        break;
    case VertexFormatType::Int16:
        StoreBits<int16_t>(target, static_cast<int16_t>(value));
        break;
    case VertexFormatType::UInt16:
        StoreBits<uint16_t>(target, static_cast<uint16_t>(value));
        break;
    case VertexFormatType::Int32:
        StoreBits<int32_t>(target, static_cast<int32_t>(value));
        break;
    case VertexFormatType::UInt32:
        StoreBits<uint32_t>(target, static_cast<uint32_t>(value));
        break;
    default:
        break;
    }
}

struct QuantizedComponent {
    double value = 0.0;
    uint16_t halfBits = 0;
    int64_t integerBits = 0;
    bool saturated = false;
};

QuantizedComponent QuantizeComponent(double value, const VertexFormat &target) {
    QuantizedComponent result;
    result.value = value;

    switch (target.type) {
    case VertexFormatType::Float16: {
        bool saturated = false;
        const uint16_t half = VertexFormatConverter::FloatToHalf(static_cast<float>(value), &saturated);
        result.halfBits = half;
        result.value = static_cast<double>(VertexFormatConverter::HalfToFloat(half));
        result.saturated = saturated;
        return result;
    }
    case VertexFormatType::Float32: {
        if (std::isnan(value)) {
            result.value = std::numeric_limits<double>::quiet_NaN();
            return result;
        }
        if (value > static_cast<double>(FLT_MAX)) {
            result.value = static_cast<double>(FLT_MAX);
            result.saturated = true;
            return result;
        }
        if (value < -static_cast<double>(FLT_MAX)) {
            result.value = -static_cast<double>(FLT_MAX);
            result.saturated = true;
            return result;
        }
        result.value = static_cast<double>(static_cast<float>(value));
        return result;
    }
    case VertexFormatType::Float64:
        return result;
    default:
        break;
    }

    const unsigned int bits = target.bitWidth();
    int64_t minimum = 0;
    int64_t maximum = 0;
    IntegerRange(bits, target.isSignedInteger(), minimum, maximum);

    if (std::isnan(value)) {
        result.value = 0.0;
        return result;
    }

    double scaled = value;
    if (target.normalized) {
        const double normalizedMinimum = target.isSignedInteger() ? -1.0 : 0.0;
        const double normalizedMaximum = 1.0;
        if (value < normalizedMinimum || value > normalizedMaximum) {
            result.saturated = true;
        }

        if (target.isSignedInteger()) {
            scaled = value * static_cast<double>((int64_t(1) << (bits - 1)) - 1);
        } else {
            scaled = value * static_cast<double>((int64_t(1) << bits) - 1);
        }
    } else if (value < static_cast<double>(minimum) || value > static_cast<double>(maximum)) {
        result.saturated = true;
    }

    const double rounded = std::round(scaled);
    int64_t raw = 0;
    if (rounded < static_cast<double>(minimum)) {
        raw = minimum;
    } else if (rounded > static_cast<double>(maximum)) {
        raw = maximum;
    } else {
        raw = static_cast<int64_t>(rounded);
    }
    result.integerBits = raw;
    result.value = DecodeInteger(raw, target);
    return result;
}

double ComponentError(double source, double target) {
    if (source == target) {
        return 0.0;
    }
    if (std::isnan(source)) {
        return std::isnan(target) ? 0.0 : std::numeric_limits<double>::infinity();
    }
    if (std::isnan(target)) {
        return std::numeric_limits<double>::infinity();
    }
    return std::fabs(source - target);
}

double ComponentRelativeError(double source, double target) {
    const double error = ComponentError(source, target);
    const double magnitude = std::fabs(source);
    if (!std::isfinite(error) || magnitude == 0.0) {
        return error == 0.0 ? 0.0 : error;
    }
    return error / magnitude;
}

void AccumulateError(VertexFormatTableEntry &entry, double source, double target) {
    const double error = ComponentError(source, target);
    if (error > entry.maxError) {
        entry.maxError = error;
    }
    const double relativeError = ComponentRelativeError(source, target);
    if (relativeError > entry.maxRelativeError) {
        entry.maxRelativeError = relativeError;
    }
}

bool ValidatePackedFormats(const VertexFormat &source, const VertexFormat &target) {
    return source.isValid() && target.isValid() &&
           source.componentCount == target.componentCount;
}

struct MeshAttributeView {
    void *data = nullptr;
    size_t componentCount = 0;
    VertexFormatType type = VertexFormatType::Float32;

    bool present() const {
        return data != nullptr && componentCount != 0;
    }
};

double ReadMeshComponent(const MeshAttributeView &view, size_t offset) {
    if (view.type == VertexFormatType::Float64) {
        return static_cast<const double *>(view.data)[offset];
    }
    return static_cast<double>(static_cast<const float *>(view.data)[offset]);
}

void WriteMeshComponent(const MeshAttributeView &view, size_t offset, double value) {
    if (view.type == VertexFormatType::Float64) {
        static_cast<double *>(view.data)[offset] = value;
    } else {
        static_cast<float *>(view.data)[offset] = static_cast<float>(value);
    }
}

MeshAttributeView GetMeshAttributeData(const aiMesh &mesh, VertexAttribute attribute,
        uint8_t index) {
    MeshAttributeView view;
    switch (attribute) {
    case VertexAttribute::Position:
        if (mesh.mVertices != nullptr) {
            view.data = const_cast<ai_real *>(&mesh.mVertices[0].x);
            view.componentCount = 3;
            view.type = VertexFormat::AiReal(3).type;
        }
        break;
    case VertexAttribute::Normal:
        if (mesh.mNormals != nullptr) {
            view.data = const_cast<ai_real *>(&mesh.mNormals[0].x);
            view.componentCount = 3;
            view.type = VertexFormat::AiReal(3).type;
        }
        break;
    case VertexAttribute::Tangent:
        if (mesh.mTangents != nullptr) {
            view.data = const_cast<ai_real *>(&mesh.mTangents[0].x);
            view.componentCount = 3;
            view.type = VertexFormat::AiReal(3).type;
        }
        break;
    case VertexAttribute::Bitangent:
        if (mesh.mBitangents != nullptr) {
            view.data = const_cast<ai_real *>(&mesh.mBitangents[0].x);
            view.componentCount = 3;
            view.type = VertexFormat::AiReal(3).type;
        }
        break;
    case VertexAttribute::TextureCoordinate:
        if (index < AI_MAX_NUMBER_OF_TEXTURECOORDS && mesh.mTextureCoords[index] != nullptr) {
            view.data = const_cast<ai_real *>(&mesh.mTextureCoords[index][0].x);
            view.componentCount = 3;
            view.type = VertexFormat::AiReal(3).type;
        }
        break;
    case VertexAttribute::Color:
        if (index < AI_MAX_NUMBER_OF_COLOR_SETS && mesh.mColors[index] != nullptr) {
            view.data = const_cast<float *>(&mesh.mColors[index][0].r);
            view.componentCount = 4;
            view.type = VertexFormatType::Float32;
        }
        break;
    case VertexAttribute::Custom:
        break;
    }
    return view;
}

bool ValidateMeshRule(const VertexFormatRule &rule, const MeshAttributeView &view,
        VertexFormatTableEntry &entry) {
    VertexFormat source(view.type, static_cast<uint8_t>(view.componentCount), false);
    if (rule.source.type != source.type || rule.source.normalized) {
        entry.source = rule.source;
        entry.valid = false;
        return false;
    }

    entry.source = source;
    if (!rule.target.isValid() || rule.target.componentCount > view.componentCount) {
        entry.valid = false;
        return false;
    }
    return true;
}

size_t IndexOffset(size_t vertexIndex, size_t componentIndex, size_t componentCount) {
    return vertexIndex * componentCount + componentIndex;
}

} // namespace

// ---------------------------------------------------------------------------
const char *GetVertexFormatTypeName(VertexFormatType type) {
    switch (type) {
    case VertexFormatType::Float16:
        return "Float16";
    case VertexFormatType::Float32:
        return "Float32";
    case VertexFormatType::Float64:
        return "Float64";
    case VertexFormatType::Int8:
        return "Int8";
    case VertexFormatType::UInt8:
        return "UInt8";
    case VertexFormatType::Int16:
        return "Int16";
    case VertexFormatType::UInt16:
        return "UInt16";
    case VertexFormatType::Int32:
        return "Int32";
    case VertexFormatType::UInt32:
        return "UInt32";
    }
    return "Unknown";
}

// ---------------------------------------------------------------------------
const char *GetVertexAttributeName(VertexAttribute attribute) {
    switch (attribute) {
    case VertexAttribute::Position:
        return "Position";
    case VertexAttribute::Normal:
        return "Normal";
    case VertexAttribute::Tangent:
        return "Tangent";
    case VertexAttribute::Bitangent:
        return "Bitangent";
    case VertexAttribute::TextureCoordinate:
        return "TextureCoordinate";
    case VertexAttribute::Color:
        return "Color";
    case VertexAttribute::Custom:
        return "Custom";
    }
    return "Unknown";
}

// ---------------------------------------------------------------------------
std::string VertexFormat::ToString() const {
    std::ostringstream stream;
    stream << GetVertexFormatTypeName(type);
    if (normalized) {
        stream << "Normalized";
    }
    stream << "x" << static_cast<unsigned int>(componentCount);
    return stream.str();
}

// ---------------------------------------------------------------------------
std::string VertexFormatTableEntry::AttributeName() const {
    std::ostringstream stream;
    stream << GetVertexAttributeName(attribute);
    if (attribute == VertexAttribute::TextureCoordinate ||
            attribute == VertexAttribute::Color) {
        stream << "[" << static_cast<unsigned int>(index) << "]";
    }
    return stream.str();
}

// ---------------------------------------------------------------------------
bool VertexFormatTable::accepted() const {
    for (const VertexFormatTableEntry &entry : entries) {
        if (!entry.valid) {
            return false;
        }
        if (entry.present && entry.maxError > entry.maximumAllowedError) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
const VertexFormatTableEntry *VertexFormatTable::find(VertexAttribute attribute,
        uint8_t index) const {
    for (const VertexFormatTableEntry &entry : entries) {
        if (entry.attribute == attribute && entry.index == index) {
            return &entry;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
double VertexFormatTable::maxError() const {
    double result = 0.0;
    for (const VertexFormatTableEntry &entry : entries) {
        if (entry.present && entry.valid && entry.maxError > result) {
            result = entry.maxError;
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
double VertexFormatTable::maxRelativeError() const {
    double result = 0.0;
    for (const VertexFormatTableEntry &entry : entries) {
        if (entry.present && entry.valid && entry.maxRelativeError > result) {
            result = entry.maxRelativeError;
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
size_t VertexFormatTable::saturatedComponents() const {
    size_t result = 0;
    for (const VertexFormatTableEntry &entry : entries) {
        if (entry.present && entry.valid) {
            result += entry.saturatedComponents;
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
std::string VertexFormatTable::ToString() const {
    std::ostringstream stream;
    stream << "Attribute,Source Format,Target Format,Max Error,"
           << "Max Relative Error,Allowed Error,Components,Saturated,Present,Valid\n";
    stream << std::setprecision(17);
    for (const VertexFormatTableEntry &entry : entries) {
        stream << entry.AttributeName() << ','
               << entry.source.ToString() << ','
               << entry.target.ToString() << ','
               << entry.maxError << ','
               << entry.maxRelativeError << ','
               << entry.maximumAllowedError << ','
               << entry.componentCount << ','
               << entry.saturatedComponents << ','
               << (entry.present ? "true" : "false") << ','
               << (entry.valid ? "true" : "false") << '\n';
    }
    return stream.str();
}

// ---------------------------------------------------------------------------
float VertexFormatConverter::HalfToFloat(uint16_t value) {
#if ASSIMP_VFC_HAS_F16C
    if (halfToFloatHardware != nullptr) {
        return halfToFloatHardware(value);
    }
#endif

    const uint32_t sign = static_cast<uint32_t>(value & 0x8000u) << 16;
    uint32_t exponent = (value >> 10) & 0x1fu;
    uint32_t mantissa = value & 0x03ffu;
    uint32_t bits = 0;

    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            int32_t unbiasedExponent = -14;
            while ((mantissa & 0x0400u) == 0) {
                mantissa <<= 1;
                --unbiasedExponent;
            }
            mantissa &= 0x03ffu;
            bits = sign |
                   (static_cast<uint32_t>(unbiasedExponent + 127) << 23) |
                   (mantissa << 13);
        }
    } else if (exponent == 0x1fu) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign |
               (static_cast<uint32_t>(exponent - 15 + 127) << 23) |
               (mantissa << 13);
    }

    float result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

// ---------------------------------------------------------------------------
uint16_t VertexFormatConverter::FloatToHalf(float value, bool *saturated) {
    if (saturated != nullptr) {
        *saturated = false;
    }

    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));

    const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
    const uint32_t absolute = bits & 0x7fffffffu;

    if (absolute > 0x7f800000u) {
        return static_cast<uint16_t>(sign | 0x7e00u);
    }
    if (absolute >= 0x7f800000u) {
        if (saturated != nullptr) {
            *saturated = true;
        }
        return static_cast<uint16_t>(sign | 0x7bffu);
    }
    if (absolute > 0x477fe000u) {
        if (saturated != nullptr) {
            *saturated = true;
        }
        return static_cast<uint16_t>(sign | 0x7bffu);
    }

#if ASSIMP_VFC_HAS_F16C
    if (floatToHalfHardware != nullptr) {
        return floatToHalfHardware(value);
    }
#endif

    const int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xffu) - 127;
    const uint32_t mantissa = bits & 0x7fffffu;

    if (exponent >= -14) {
        uint32_t halfMantissa = mantissa >> 13;
        const uint32_t remainder = mantissa & 0x1fffu;
        if (remainder >= 0x1000u && (remainder > 0x1000u || (halfMantissa & 1u) != 0)) {
            ++halfMantissa;
        }
        const uint32_t halfExponent = static_cast<uint32_t>(exponent + 15) << 10;
        return static_cast<uint16_t>(sign | (halfExponent + halfMantissa));
    }

    const uint32_t significand = 0x800000u | mantissa;
    const int32_t shift = -exponent - 1;
    if (shift > 24) {
        return sign;
    }
    if (shift == 24) {
        if (significand > 0x800000u) {
            return static_cast<uint16_t>(sign | 1u);
        }
        return sign;
    }

    const uint32_t raw = significand >> shift;
    const uint32_t remainderMask = (uint32_t(1) << shift) - 1u;
    const uint32_t remainder = significand & remainderMask;
    const uint32_t halfway = uint32_t(1) << (shift - 1);
    uint32_t rounded = raw;
    if (remainder >= halfway && (remainder > halfway || (raw & 1u) != 0)) {
        ++rounded;
    }
    return static_cast<uint16_t>(sign | rounded);
}

// ---------------------------------------------------------------------------
int64_t VertexFormatConverter::QuantizeNormalized(double value, unsigned int bits,
        bool isSigned, bool *saturated) {
    if (saturated != nullptr) {
        *saturated = false;
    }
    if (bits == 0 || bits > 32) {
        return 0;
    }

    int64_t minimum = 0;
    int64_t maximum = 0;
    IntegerRange(bits, isSigned, minimum, maximum);

    if (std::isnan(value)) {
        return 0;
    }

    const double normalizedMinimum = isSigned ? -1.0 : 0.0;
    if (value < normalizedMinimum || value > 1.0) {
        if (saturated != nullptr) {
            *saturated = true;
        }
    }

    double scale = 1.0;
    if (isSigned) {
        scale = static_cast<double>((int64_t(1) << (bits - 1)) - 1);
    } else {
        scale = static_cast<double>((int64_t(1) << bits) - 1);
    }

    const double scaled = std::round(value * scale);
    if (scaled < static_cast<double>(minimum)) {
        return minimum;
    }
    if (scaled > static_cast<double>(maximum)) {
        return maximum;
    }
    return static_cast<int64_t>(scaled);
}

// ---------------------------------------------------------------------------
VertexFormatTable VertexFormatConverter::Evaluate(const void *source,
        size_t vertexCount, const VertexFormat &sourceFormat,
        const VertexFormat &targetFormat, double maximumAllowedError) {
    VertexFormatTable table;
    VertexFormatTableEntry entry;
    entry.attribute = VertexAttribute::Custom;
    entry.source = sourceFormat;
    entry.target = targetFormat;
    entry.maximumAllowedError = maximumAllowedError;
    entry.present = true;

    if (!ValidatePackedFormats(sourceFormat, targetFormat) ||
            (source == nullptr && vertexCount != 0)) {
        entry.valid = false;
        entry.maxError = std::numeric_limits<double>::infinity();
        table.entries.push_back(entry);
        return table;
    }

    entry.componentCount = vertexCount * sourceFormat.componentCount;
    if (vertexCount != 0) {
        const uint8_t *sourceBytes = static_cast<const uint8_t *>(source);
        const size_t sourceComponentSize = sourceFormat.bytesPerComponent();
        const size_t sourceStride = sourceFormat.bytesPerVertex();

        if (sourceFormat.type == VertexFormatType::Float32 &&
                targetFormat.type == VertexFormatType::Float16) {
            for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex) {
                const uint8_t *vertex = sourceBytes + vertexIndex * sourceStride;
                for (size_t componentIndex = 0; componentIndex < sourceFormat.componentCount;
                        ++componentIndex) {
                    const double sourceValue = static_cast<double>(LoadBits<float>(
                            vertex + componentIndex * sourceComponentSize));
                    bool saturated = false;
                    const uint16_t half = VertexFormatConverter::FloatToHalf(
                            static_cast<float>(sourceValue), &saturated);
                    const double targetValue = static_cast<double>(
                            VertexFormatConverter::HalfToFloat(half));
                    AccumulateError(entry, sourceValue, targetValue);
                    if (saturated) {
                        ++entry.saturatedComponents;
                    }
                }
            }
            table.entries.push_back(entry);
            return table;
        }

        for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex) {
            const uint8_t *vertex = sourceBytes + vertexIndex * sourceStride;
            for (size_t componentIndex = 0; componentIndex < sourceFormat.componentCount;
                    ++componentIndex) {
                const uint8_t *component = vertex + componentIndex * sourceComponentSize;
                const double sourceValue = DecodeComponent(component, sourceFormat);
                const QuantizedComponent quantized = QuantizeComponent(sourceValue, targetFormat);
                AccumulateError(entry, sourceValue, quantized.value);
                if (quantized.saturated) {
                    ++entry.saturatedComponents;
                }
            }
        }
    }

    table.entries.push_back(entry);
    return table;
}

// ---------------------------------------------------------------------------
bool VertexFormatConverter::Convert(const void *source, void *target,
        size_t vertexCount, const VertexFormat &sourceFormat,
        const VertexFormat &targetFormat, VertexFormatConversionResult &result,
        double maximumAllowedError) {
    result = VertexFormatConversionResult();
    result.vertexCount = vertexCount;
    result.table = Evaluate(source, vertexCount, sourceFormat, targetFormat,
            maximumAllowedError);
    result.accepted = result.table.accepted();
    result.maxError = result.table.maxError();
    result.saturatedComponents = result.table.saturatedComponents();
    if (!result.accepted) {
        return false;
    }
    if (vertexCount != 0 && target == nullptr) {
        result.accepted = false;
        return false;
    }

    const uint8_t *sourceBytes = static_cast<const uint8_t *>(source);
    uint8_t *targetBytes = static_cast<uint8_t *>(target);
    if (vertexCount == 0) {
        result.converted = true;
        return true;
    }

    const size_t sourceComponentSize = sourceFormat.bytesPerComponent();
    const size_t targetComponentSize = targetFormat.bytesPerComponent();
    const size_t sourceStride = sourceFormat.bytesPerVertex();
    const size_t targetStride = targetFormat.bytesPerVertex();

    if (sourceFormat.type == VertexFormatType::Float32 &&
            targetFormat.type == VertexFormatType::Float16) {
        for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex) {
            const uint8_t *sourceVertex = sourceBytes + vertexIndex * sourceStride;
            uint8_t *targetVertex = targetBytes + vertexIndex * targetStride;
            for (size_t componentIndex = 0; componentIndex < sourceFormat.componentCount;
                    ++componentIndex) {
                const float sourceValue = LoadBits<float>(
                        sourceVertex + componentIndex * sourceComponentSize);
                StoreBits<uint16_t>(targetVertex + componentIndex * targetComponentSize,
                        FloatToHalf(sourceValue));
                ++result.convertedComponents;
            }
        }
        result.converted = true;
        return true;
    }

    for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex) {
        const uint8_t *sourceVertex = sourceBytes + vertexIndex * sourceStride;
        uint8_t *targetVertex = targetBytes + vertexIndex * targetStride;
        for (size_t componentIndex = 0; componentIndex < sourceFormat.componentCount;
                ++componentIndex) {
            const size_t sourceOffset = componentIndex * sourceComponentSize;
            const size_t targetOffset = componentIndex * targetComponentSize;
            const double sourceValue = DecodeComponent(sourceVertex + sourceOffset, sourceFormat);
            const QuantizedComponent quantized = QuantizeComponent(sourceValue, targetFormat);

            switch (targetFormat.type) {
            case VertexFormatType::Float16:
                StoreBits<uint16_t>(targetVertex + targetOffset, quantized.halfBits);
                break;
            case VertexFormatType::Float32:
                StoreBits<float>(targetVertex + targetOffset,
                        static_cast<float>(quantized.value));
                break;
            case VertexFormatType::Float64:
                StoreBits<double>(targetVertex + targetOffset, quantized.value);
                break;
            default:
                StoreInteger(targetVertex + targetOffset, targetFormat.type,
                        quantized.integerBits);
                break;
            }
            ++result.convertedComponents;
        }
    }

    result.converted = true;
    return true;
}

// ---------------------------------------------------------------------------
VertexFormatTable VertexFormatConverter::Evaluate(const aiMesh &mesh,
        const std::vector<VertexFormatRule> &rules) {
    VertexFormatTable table;
    table.entries.reserve(rules.size());

    for (const VertexFormatRule &rule : rules) {
        VertexFormatTableEntry entry;
        entry.attribute = rule.attribute;
        entry.index = rule.index;
        entry.source = rule.source;
        entry.target = rule.target;
        entry.maximumAllowedError = rule.maximumAllowedError;

        const MeshAttributeView view = GetMeshAttributeData(mesh, rule.attribute,
                rule.index);
        if (!view.present()) {
            entry.present = false;
            entry.valid = rule.target.isValid();
            table.entries.push_back(entry);
            continue;
        }

        entry.present = true;
        if (!ValidateMeshRule(rule, view, entry)) {
            entry.maxError = std::numeric_limits<double>::infinity();
            table.entries.push_back(entry);
            continue;
        }

        const size_t componentCount = rule.target.componentCount;
        const size_t sourceStride = view.componentCount;
        entry.componentCount = static_cast<size_t>(mesh.mNumVertices) * componentCount;

        for (size_t vertexIndex = 0; vertexIndex < mesh.mNumVertices; ++vertexIndex) {
            for (size_t componentIndex = 0; componentIndex < componentCount;
                    ++componentIndex) {
                const double sourceValue = ReadMeshComponent(view,
                        IndexOffset(vertexIndex, componentIndex, sourceStride));
                const QuantizedComponent quantized = QuantizeComponent(sourceValue,
                        rule.target);
                AccumulateError(entry, sourceValue, quantized.value);
                if (quantized.saturated) {
                    ++entry.saturatedComponents;
                }
            }
        }

        table.entries.push_back(entry);
    }
    return table;
}

// ---------------------------------------------------------------------------
bool VertexFormatConverter::Convert(aiMesh &mesh,
        const std::vector<VertexFormatRule> &rules,
        VertexFormatConversionResult &result) {
    result = VertexFormatConversionResult();
    result.vertexCount = mesh.mNumVertices;
    result.table = Evaluate(mesh, rules);
    result.accepted = result.table.accepted();
    result.maxError = result.table.maxError();
    result.saturatedComponents = result.table.saturatedComponents();
    if (!result.accepted) {
        return false;
    }

    for (size_t ruleIndex = 0; ruleIndex < rules.size(); ++ruleIndex) {
        const VertexFormatRule &rule = rules[ruleIndex];
        const VertexFormatTableEntry &entry = result.table.entries[ruleIndex];
        if (!entry.present || !entry.valid) {
            continue;
        }

        const MeshAttributeView view = GetMeshAttributeData(mesh, rule.attribute,
                rule.index);
        const size_t componentCount = rule.target.componentCount;

        for (size_t vertexIndex = 0; vertexIndex < mesh.mNumVertices; ++vertexIndex) {
            for (size_t componentIndex = 0; componentIndex < componentCount;
                    ++componentIndex) {
                const size_t offset = IndexOffset(vertexIndex, componentIndex,
                        view.componentCount);
                const double sourceValue = ReadMeshComponent(view, offset);
                const QuantizedComponent quantized = QuantizeComponent(sourceValue,
                        rule.target);
                WriteMeshComponent(view, offset, quantized.value);
                ++result.convertedComponents;
            }
        }
    }

    result.converted = true;
    return true;
}

} // namespace Assimp
