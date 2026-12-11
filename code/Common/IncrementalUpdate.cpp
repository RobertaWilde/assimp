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

#include <assimp/IncrementalUpdate.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace Assimp {

namespace {

namespace fs = std::filesystem;

constexpr char kPatchMagic[8] = { 'A', 'I', 'P', 'K', '0', '0', '0', '1' };
constexpr uint32_t kPatchVersion = 1u;
constexpr size_t kDigestBytes = 32u;
constexpr size_t kPatchHeaderBytes = 120u;
constexpr uint64_t kMaxSegmentCount = 10000000ull;
constexpr char kJournalMagic[] = "AIPKJ1";

uint32_t ClampU32(uint32_t value, uint32_t minimum, uint32_t maximum) {
    return std::max(minimum, std::min(value, maximum));
}

uint64_t ClampU64(uint64_t value, uint64_t maximum) {
    return std::min(value, maximum);
}

void StoreU16LE(uint8_t *out, uint16_t value) {
    out[0] = static_cast<uint8_t>(value & 0xffu);
    out[1] = static_cast<uint8_t>((value >> 8u) & 0xffu);
}

void StoreU32LE(uint8_t *out, uint32_t value) {
    for (size_t i = 0; i < 4; ++i) {
        out[i] = static_cast<uint8_t>((value >> (i * 8u)) & 0xffu);
    }
}

void StoreU64LE(uint8_t *out, uint64_t value) {
    for (size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<uint8_t>((value >> (i * 8u)) & 0xffu);
    }
}

uint16_t LoadU16LE(const uint8_t *in) {
    return static_cast<uint16_t>(in[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(in[1]) << 8u);
}

uint32_t LoadU32LE(const uint8_t *in) {
    uint32_t value = 0u;
    for (size_t i = 0; i < 4; ++i) {
        value |= static_cast<uint32_t>(in[i]) << (i * 8u);
    }
    return value;
}

uint64_t LoadU64LE(const uint8_t *in) {
    uint64_t value = 0u;
    for (size_t i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(in[i]) << (i * 8u);
    }
    return value;
}

void AppendU8(std::vector<uint8_t> &out, uint8_t value) {
    out.push_back(value);
}

void AppendU16LE(std::vector<uint8_t> &out, uint16_t value) {
    const size_t offset = out.size();
    out.resize(offset + 2u);
    StoreU16LE(out.data() + offset, value);
}

void AppendU32LE(std::vector<uint8_t> &out, uint32_t value) {
    const size_t offset = out.size();
    out.resize(offset + 4u);
    StoreU32LE(out.data() + offset, value);
}

void AppendU64LE(std::vector<uint8_t> &out, uint64_t value) {
    const size_t offset = out.size();
    out.resize(offset + 8u);
    StoreU64LE(out.data() + offset, value);
}

void AppendDigest(std::vector<uint8_t> &out, const Sha256Digest &digest) {
    out.insert(out.end(), digest.begin(), digest.end());
}

void AppendBytes(std::vector<uint8_t> &out, const void *data, size_t size) {
    const uint8_t *begin = static_cast<const uint8_t *>(data);
    out.insert(out.end(), begin, begin + size);
}

class ByteCursor {
public:
    ByteCursor(const uint8_t *data, size_t size) :
            m_data(data),
            m_size(size),
            m_offset(0u) {
        // empty
    }

    bool ReadU8(uint8_t &value) {
        if (!Has(1u)) {
            return false;
        }
        value = m_data[m_offset++];
        return true;
    }

    bool ReadU16(uint16_t &value) {
        if (!Has(2u)) {
            return false;
        }
        value = LoadU16LE(m_data + m_offset);
        m_offset += 2u;
        return true;
    }

    bool ReadU32(uint32_t &value) {
        if (!Has(4u)) {
            return false;
        }
        value = LoadU32LE(m_data + m_offset);
        m_offset += 4u;
        return true;
    }

    bool ReadU64(uint64_t &value) {
        if (!Has(8u)) {
            return false;
        }
        value = LoadU64LE(m_data + m_offset);
        m_offset += 8u;
        return true;
    }

    bool ReadDigest(Sha256Digest &digest) {
        if (!Has(kDigestBytes)) {
            return false;
        }
        std::memcpy(digest.data(), m_data + m_offset, kDigestBytes);
        m_offset += kDigestBytes;
        return true;
    }

    bool ReadBytes(size_t size, std::string &value) {
        if (!Has(size)) {
            return false;
        }
        value.assign(reinterpret_cast<const char *>(m_data + m_offset), size);
        m_offset += size;
        return true;
    }

    bool ReadRaw(size_t size, const uint8_t *&data) {
        if (!Has(size)) {
            return false;
        }
        data = m_data + m_offset;
        m_offset += size;
        return true;
    }

    size_t Offset() const {
        return m_offset;
    }

    size_t Remaining() const {
        return m_size - m_offset;
    }

private:
    bool Has(size_t size) const {
        return size <= m_size - m_offset;
    }

    const uint8_t *m_data;
    size_t m_size;
    size_t m_offset;
};

class Sha256 {
public:
    Sha256() {
        Reset();
    }

    void Reset() {
        mState[0] = 0x6a09e667u;
        mState[1] = 0xbb67ae85u;
        mState[2] = 0x3c6ef372u;
        mState[3] = 0xa54ff53au;
        mState[4] = 0x510e527fu;
        mState[5] = 0x9b05688cu;
        mState[6] = 0x1f83d9abu;
        mState[7] = 0x5be0cd19u;
        mBitLength = 0u;
        mBufferLength = 0u;
        std::memset(mBuffer, 0, sizeof(mBuffer));
    }

    void Update(const void *data, size_t size) {
        const uint8_t *bytes = static_cast<const uint8_t *>(data);
        mBitLength += static_cast<uint64_t>(size) * 8u;
        while (size > 0u) {
            const size_t available = sizeof(mBuffer) - mBufferLength;
            const size_t take = std::min(size, available);
            std::memcpy(mBuffer + mBufferLength, bytes, take);
            mBufferLength += take;
            bytes += take;
            size -= take;
            if (mBufferLength == sizeof(mBuffer)) {
                Transform(mBuffer);
                mBufferLength = 0u;
            }
        }
    }

    Sha256Digest Final() {
        const uint64_t bitLength = mBitLength;
        const uint8_t one = 0x80u;
        Update(&one, 1u);
        const uint8_t zero = 0u;
        while (mBufferLength != 56u) {
            Update(&zero, 1u);
        }
        uint8_t lengthBytes[8];
        for (size_t i = 0; i < 8u; ++i) {
            lengthBytes[7u - i] = static_cast<uint8_t>((bitLength >> (i * 8u)) & 0xffu);
        }
        Update(lengthBytes, sizeof(lengthBytes));

        Sha256Digest digest{};
        for (size_t i = 0; i < 8u; ++i) {
            digest[i * 4u + 0u] = static_cast<uint8_t>((mState[i] >> 24u) & 0xffu);
            digest[i * 4u + 1u] = static_cast<uint8_t>((mState[i] >> 16u) & 0xffu);
            digest[i * 4u + 2u] = static_cast<uint8_t>((mState[i] >> 8u) & 0xffu);
            digest[i * 4u + 3u] = static_cast<uint8_t>(mState[i] & 0xffu);
        }
        return digest;
    }

private:
    static uint32_t RotateRight(uint32_t value, uint32_t bits) {
        return (value >> bits) | (value << (32u - bits));
    }

    void Transform(const uint8_t *block) {
        static const uint32_t constants[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
            0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
            0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
            0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
            0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
        };

        uint32_t words[64]{};
        for (size_t i = 0; i < 16u; ++i) {
            words[i] = (static_cast<uint32_t>(block[i * 4u]) << 24u) |
                       (static_cast<uint32_t>(block[i * 4u + 1u]) << 16u) |
                       (static_cast<uint32_t>(block[i * 4u + 2u]) << 8u) |
                       static_cast<uint32_t>(block[i * 4u + 3u]);
        }
        for (size_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = RotateRight(words[i - 15u], 7u) ^ RotateRight(words[i - 15u], 18u) ^ (words[i - 15u] >> 3u);
            const uint32_t s1 = RotateRight(words[i - 2u], 17u) ^ RotateRight(words[i - 2u], 19u) ^ (words[i - 2u] >> 10u);
            words[i] = words[i - 16u] + s0 + words[i - 7u] + s1;
        }

        uint32_t a = mState[0];
        uint32_t b = mState[1];
        uint32_t c = mState[2];
        uint32_t d = mState[3];
        uint32_t e = mState[4];
        uint32_t f = mState[5];
        uint32_t g = mState[6];
        uint32_t h = mState[7];

        for (size_t i = 0; i < 64u; ++i) {
            const uint32_t sum1 = RotateRight(e, 6u) ^ RotateRight(e, 11u) ^ RotateRight(e, 25u);
            const uint32_t choice = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + sum1 + choice + constants[i] + words[i];
            const uint32_t sum0 = RotateRight(a, 2u) ^ RotateRight(a, 13u) ^ RotateRight(a, 22u);
            const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = sum0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        mState[0] += a;
        mState[1] += b;
        mState[2] += c;
        mState[3] += d;
        mState[4] += e;
        mState[5] += f;
        mState[6] += g;
        mState[7] += h;
    }

    uint32_t mState[8];
    uint64_t mBitLength;
    uint8_t mBuffer[64];
    size_t mBufferLength;
};

Sha256Digest HashBytes(const void *data, size_t size) {
    Sha256 hash;
    hash.Update(data, size);
    return hash.Final();
}

bool ReadExact(std::istream &input, void *data, size_t size) {
    if (size == 0u) {
        return true;
    }
    input.read(static_cast<char *>(data), static_cast<std::streamsize>(size));
    return input.good() && static_cast<size_t>(input.gcount()) == size;
}

bool WriteExact(std::ostream &output, const void *data, size_t size) {
    if (size == 0u) {
        return true;
    }
    output.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
    return output.good();
}

bool CanonicalizeLogicalPath(
        const std::string &input,
        uint32_t maxPathBytes,
        std::string &output,
        std::string &error) {
    if (input.empty()) {
        error = "resource path is empty";
        return false;
    }
    if (input.find('\0') != std::string::npos) {
        error = "resource path contains a NUL byte";
        return false;
    }

    std::string normalized = input;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    if (normalized.front() == '/') {
        error = "absolute resource path is not allowed: " + input;
        return false;
    }
    if (normalized.size() >= 2u &&
        ((normalized[0] >= 'a' && normalized[0] <= 'z') ||
                (normalized[0] >= 'A' && normalized[0] <= 'Z')) &&
        normalized[1] == ':') {
        error = "drive-qualified resource path is not allowed: " + input;
        return false;
    }

    std::string result;
    size_t offset = 0u;
    while (offset <= normalized.size()) {
        const size_t separator = normalized.find('/', offset);
        const size_t end = separator == std::string::npos ? normalized.size() : separator;
        const std::string component = normalized.substr(offset, end - offset);
        if (component.empty()) {
            error = "resource path contains an empty component: " + input;
            return false;
        }
        if (component == "." || component == "..") {
            error = "resource path contains a traversal component: " + input;
            return false;
        }
        if (!result.empty()) {
            result.push_back('/');
        }
        result += component;
        if (separator == std::string::npos) {
            break;
        }
        offset = separator + 1u;
    }

    if (result.size() > maxPathBytes || result.size() > IncrementalUpdateLimits::kHardMaxPathBytes) {
        error = "resource path exceeds the configured path budget: " + input;
        return false;
    }
    output = result;
    return true;
}

bool IsWithinDirectory(const fs::path &child, const fs::path &parent) {
    std::error_code ec;
    const fs::path canonicalChild = fs::weakly_canonical(child, ec);
    if (ec) {
        return false;
    }
    ec.clear();
    const fs::path canonicalParent = fs::weakly_canonical(parent, ec);
    if (ec) {
        return false;
    }
    const fs::path relative = canonicalChild.lexically_relative(canonicalParent);
    if (relative.empty()) {
        return canonicalChild == canonicalParent;
    }
    if (relative.is_absolute()) {
        return false;
    }
    return *relative.begin() != "..";
}

bool CollectRegularFiles(
        const fs::path &directory,
        uint32_t maxResources,
        uint32_t maxPathBytes,
        std::vector<std::pair<std::string, fs::path>> &files,
        std::string &error) {
    std::error_code ec;
    if (!fs::exists(directory, ec) || ec) {
        error = "resource directory does not exist: " + directory.string();
        return false;
    }
    if (!fs::is_directory(directory, ec) || ec) {
        error = "resource path is not a directory: " + directory.string();
        return false;
    }

    const fs::path absolute = fs::absolute(directory, ec);
    if (ec) {
        error = "failed to resolve resource directory: " + directory.string();
        return false;
    }

    files.clear();
    fs::recursive_directory_iterator iterator(absolute, ec);
    if (ec) {
        error = "failed to enumerate resource directory: " + directory.string();
        return false;
    }
    const fs::recursive_directory_iterator end;
    while (iterator != end) {
        const fs::directory_entry &entry = *iterator;
        const fs::file_status status = entry.symlink_status(ec);
        if (ec) {
            error = "failed to inspect resource entry: " + entry.path().string();
            return false;
        }
        if (status.type() == fs::file_type::regular) {
            const fs::path relative = entry.path().lexically_relative(absolute);
            if (relative.empty() || relative.is_absolute()) {
                error = "failed to compute relative resource path: " + entry.path().string();
                return false;
            }
            std::string logical;
            if (!CanonicalizeLogicalPath(relative.generic_string(), maxPathBytes, logical, error)) {
                return false;
            }
            files.emplace_back(logical, entry.path());
            if (files.size() > maxResources) {
                error = "resource tree exceeds the configured resource budget";
                return false;
            }
        } else if (status.type() != fs::file_type::directory) {
            if (status.type() != fs::file_type::symlink) {
                error = "resource tree contains a non-regular file: " + entry.path().string();
                return false;
            }
        }
        iterator.increment(ec);
        if (ec) {
            error = "failed while enumerating resource directory: " + directory.string();
            return false;
        }
    }

    std::sort(files.begin(), files.end(), [](const auto &left, const auto &right) {
        return left.first < right.first;
    });
    return true;
}

void UpdateManifestHash(Sha256 &hash, const IncrementalResource &resource) {
    uint8_t buffer[8];
    StoreU32LE(buffer, static_cast<uint32_t>(resource.path.size()));
    hash.Update(buffer, 4u);
    hash.Update(resource.path.data(), resource.path.size());
    StoreU64LE(buffer, resource.size);
    hash.Update(buffer, 8u);
    hash.Update(resource.sha256.data(), resource.sha256.size());
}

Sha256Digest ComputeManifestHash(const std::vector<IncrementalResource> &manifest) {
    Sha256 hash;
    for (const IncrementalResource &resource : manifest) {
        UpdateManifestHash(hash, resource);
    }
    return hash.Final();
}

std::string MakeUniqueSuffix() {
    static std::atomic<uint64_t> counter{ 0u };
    const uint64_t now = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return std::to_string(now) + "-" + std::to_string(counter.fetch_add(1u, std::memory_order_relaxed));
}

class ScopedPathRemoval {
public:
    explicit ScopedPathRemoval(fs::path path) :
            m_path(std::move(path)) {
        // empty
    }

    ~ScopedPathRemoval() {
        std::error_code ec;
        fs::remove(m_path, ec);
    }

private:
    fs::path m_path;
};

bool RemoveFileIfPresent(const fs::path &path, std::string &error) {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "failed to inspect file: " + path.string();
        return false;
    }
    if (!fs::exists(status)) {
        return true;
    }
    if (fs::is_directory(status)) {
        error = "expected a file but found a directory: " + path.string();
        return false;
    }
    fs::remove(path, ec);
    if (ec) {
        error = "failed to remove file: " + path.string();
        return false;
    }
    return true;
}

bool CopyFileBytes(
        const fs::path &source,
        const fs::path &destination,
        uint64_t &bytesCopied,
        std::string &error) {
    std::ifstream input(source, std::ios::binary);
    if (!input) {
        error = "failed to open source file: " + source.string();
        return false;
    }
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "failed to open destination file: " + destination.string();
        return false;
    }
    std::vector<char> buffer(256u * 1024u);
    bytesCopied = 0u;
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        if (count > 0) {
            output.write(buffer.data(), count);
            if (!output) {
                error = "failed to write destination file: " + destination.string();
                return false;
            }
            bytesCopied += static_cast<uint64_t>(count);
        }
    }
    if (!input.eof()) {
        error = "failed to read source file: " + source.string();
        return false;
    }
    output.flush();
    if (!output) {
        error = "failed to flush destination file: " + destination.string();
        return false;
    }
    return true;
}

enum class OperationType : uint8_t {
    Copy = 0u,
    Delta = 1u,
    Add = 2u,
    Remove = 3u
};

enum class SegmentType : uint8_t {
    BaseCopy = 0u,
    Literal = 1u
};

struct Segment {
    SegmentType type = SegmentType::Literal;
    uint64_t sourceOffset = 0u;
    uint64_t length = 0u;
};

struct Operation {
    OperationType type = OperationType::Copy;
    std::string path;
    std::string basePath;
    uint64_t targetSize = 0u;
    Sha256Digest targetHash{};
    uint64_t baseSize = 0u;
    Sha256Digest baseHash{};
    std::vector<Segment> segments;
};

struct ParsedPackage {
    uint64_t fullPackageBytes = 0u;
    uint64_t payloadBytes = 0u;
    uint64_t payloadOffset = 0u;
    uint32_t blockSize = 0u;
    Sha256Digest baseManifestHash{};
    Sha256Digest targetManifestHash{};
    Sha256Digest packageHash{};
    std::vector<IncrementalResource> targetManifest;
    std::vector<Operation> operations;
};

bool ReadManifest(
        const fs::path &directory,
        const IncrementalUpdateLimits &limits,
        std::vector<IncrementalResource> &manifest,
        Sha256Digest &manifestHash,
        uint64_t &totalBytes,
        std::string &error) {
    std::vector<std::pair<std::string, fs::path>> files;
    const uint32_t maxResources = ClampU32(limits.maxResources, 1u, IncrementalUpdateLimits::kHardMaxResources);
    const uint32_t maxPathBytes = ClampU32(limits.maxPathBytes, 1u, IncrementalUpdateLimits::kHardMaxPathBytes);
    if (!CollectRegularFiles(directory, maxResources, maxPathBytes, files, error)) {
        return false;
    }

    manifest.clear();
    manifest.reserve(files.size());
    totalBytes = 0u;
    for (const auto &entry : files) {
        IncrementalResource resource;
        resource.path = entry.first;
        std::string hashError;
        if (!IncrementalUpdate::HashFile(entry.second.string(), resource.size, resource.sha256, hashError)) {
            error = "failed to hash resource '" + resource.path + "': " + hashError;
            return false;
        }
        if (resource.size > ClampU64(limits.maxFileBytes, IncrementalUpdateLimits::kHardMaxFileBytes)) {
            error = "resource exceeds the configured file budget: " + resource.path;
            return false;
        }
        if (resource.size > std::numeric_limits<uint64_t>::max() - totalBytes) {
            error = "resource tree size overflow";
            return false;
        }
        totalBytes += resource.size;
        manifest.push_back(resource);
    }
    manifestHash = ComputeManifestHash(manifest);
    return true;
}

} // namespace

std::string Sha256ToHex(const Sha256Digest &digest) {
    static const char digits[] = "0123456789abcdef";
    std::string output;
    output.resize(digest.size() * 2u);
    for (size_t i = 0; i < digest.size(); ++i) {
        output[i * 2u] = digits[(digest[i] >> 4u) & 0x0fu];
        output[i * 2u + 1u] = digits[digest[i] & 0x0fu];
    }
    return output;
}

bool Sha256FromHex(const std::string &hex, Sha256Digest &digest) AI_NO_EXCEPT {
    if (hex.size() != kDigestBytes * 2u) {
        return false;
    }
    auto valueOf = [](char character) -> int {
        if (character >= '0' && character <= '9') {
            return character - '0';
        }
        if (character >= 'a' && character <= 'f') {
            return character - 'a' + 10;
        }
        if (character >= 'A' && character <= 'F') {
            return character - 'A' + 10;
        }
        return -1;
    };
    for (size_t i = 0; i < kDigestBytes; ++i) {
        const int high = valueOf(hex[i * 2u]);
        const int low = valueOf(hex[i * 2u + 1u]);
        if (high < 0 || low < 0) {
            return false;
        }
        digest[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

bool IncrementalUpdate::HashFile(
        const std::string &path,
        uint64_t &size,
        Sha256Digest &digest,
        std::string &error) {
    std::error_code ec;
    const fs::path filePath(path);
    const fs::file_status status = fs::symlink_status(filePath, ec);
    if (ec) {
        error = "failed to inspect file: " + path;
        return false;
    }
    if (!fs::is_regular_file(status)) {
        error = "path is not a regular file: " + path;
        return false;
    }
    size = fs::file_size(filePath, ec);
    if (ec) {
        error = "failed to read file size: " + path;
        return false;
    }

    std::ifstream input(filePath, std::ios::binary);
    if (!input) {
        error = "failed to open file: " + path;
        return false;
    }
    Sha256 hash;
    std::vector<char> buffer(256u * 1024u);
    uint64_t readBytes = 0u;
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        if (count > 0) {
            hash.Update(buffer.data(), static_cast<size_t>(count));
            readBytes += static_cast<uint64_t>(count);
        }
    }
    if (!input.eof()) {
        error = "failed while reading file: " + path;
        return false;
    }
    if (readBytes != size) {
        error = "file changed while it was being hashed: " + path;
        return false;
    }
    digest = hash.Final();
    return true;
}

bool IncrementalUpdate::BuildManifest(
        const std::string &directory,
        uint32_t maxResources,
        std::vector<IncrementalResource> &manifest,
        Sha256Digest &manifestHash,
        uint64_t &totalBytes,
        std::string &error) {
    IncrementalUpdateLimits limits;
    limits.maxResources = maxResources;
    return ReadManifest(fs::path(directory), limits, manifest, manifestHash, totalBytes, error);
}

namespace {

class PayloadWriter {
public:
    explicit PayloadWriter(fs::path path) :
            m_path(std::move(path)),
            m_size(0u) {
        // empty
    }

    ~PayloadWriter() {
        Close();
        std::error_code ec;
        fs::remove(m_path, ec);
    }

    bool Open(std::string &error) {
        std::error_code ec;
        if (!m_path.parent_path().empty()) {
            fs::create_directories(m_path.parent_path(), ec);
            if (ec) {
                error = "failed to create payload directory: " + m_path.parent_path().string();
                return false;
            }
        }
        m_file.open(m_path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!m_file) {
            error = "failed to create payload file: " + m_path.string();
            return false;
        }
        m_size = 0u;
        return true;
    }

    bool Append(const void *data, size_t size, std::string &error) {
        if (!m_file.is_open()) {
            error = "payload file is not open";
            return false;
        }
        if (!WriteExact(m_file, data, size)) {
            error = "failed to write payload file: " + m_path.string();
            return false;
        }
        m_size += size;
        return true;
    }

    uint64_t Size() const {
        return m_size;
    }

    bool Truncate(uint64_t size, std::string &error) {
        if (size > m_size) {
            error = "cannot grow payload file through truncation";
            return false;
        }
        m_file.flush();
        if (!m_file) {
            error = "failed to flush payload file";
            return false;
        }
        Close();
        std::error_code ec;
        fs::resize_file(m_path, size, ec);
        if (ec) {
            error = "failed to truncate payload file: " + m_path.string();
            return false;
        }
        m_file.open(m_path, std::ios::binary | std::ios::out | std::ios::app);
        if (!m_file) {
            error = "failed to reopen payload file: " + m_path.string();
            return false;
        }
        m_size = size;
        return true;
    }

    void Close() {
        if (m_file.is_open()) {
            m_file.flush();
            m_file.close();
        }
    }

    const fs::path &Path() const {
        return m_path;
    }

private:
    fs::path m_path;
    std::ofstream m_file;
    uint64_t m_size;
};

class HashingWriter {
public:
    explicit HashingWriter(const fs::path &path) :
            m_file(path, std::ios::binary | std::ios::out | std::ios::trunc) {
        // empty
    }

    bool IsOpen() const {
        return m_file.is_open();
    }

    bool Write(const void *data, size_t size, std::string &error) {
        if (!WriteExact(m_file, data, size)) {
            error = "failed to write patch file";
            return false;
        }
        m_hash.Update(data, size);
        return true;
    }

    bool Finish(Sha256Digest &digest, std::string &error) {
        if (!m_file.flush()) {
            error = "failed to flush patch file";
            return false;
        }
        digest = m_hash.Final();
        m_file.close();
        if (!m_file) {
            error = "failed to close patch file";
            return false;
        }
        return true;
    }

private:
    std::ofstream m_file;
    Sha256 m_hash;
};

struct DeltaResult {
    std::vector<Segment> segments;
    uint64_t literalBytes = 0u;
    uint64_t baseBytes = 0u;
};

bool ReadAt(
        std::ifstream &input,
        uint64_t offset,
        void *data,
        size_t size,
        const fs::path &path,
        std::string &error) {
    input.clear();
    input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!input) {
        error = "failed to seek base file: " + path.string();
        return false;
    }
    if (!ReadExact(input, data, size)) {
        error = "failed to read base file: " + path.string();
        return false;
    }
    return true;
}

std::string MakeBlockKey(const Sha256Digest &digest, uint32_t length) {
    std::string key(reinterpret_cast<const char *>(digest.data()), digest.size());
    uint8_t encoded[4];
    StoreU32LE(encoded, length);
    key.append(reinterpret_cast<const char *>(encoded), sizeof(encoded));
    return key;
}

bool AppendWholeFileToPayload(
        const fs::path &path,
        PayloadWriter &payload,
        uint64_t expectedSize,
        uint64_t &payloadOffset,
        std::string &error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "failed to open target file: " + path.string();
        return false;
    }
    payloadOffset = payload.Size();
    std::vector<char> buffer(256u * 1024u);
    uint64_t readBytes = 0u;
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        if (count > 0) {
            if (!payload.Append(buffer.data(), static_cast<size_t>(count), error)) {
                return false;
            }
            readBytes += static_cast<uint64_t>(count);
        }
    }
    if (!input.eof()) {
        error = "failed to read target file: " + path.string();
        return false;
    }
    if (readBytes != expectedSize) {
        error = "target file changed while it was being packaged: " + path.string();
        return false;
    }
    return true;
}

bool BuildDelta(
        const fs::path &basePath,
        const fs::path &targetPath,
        const IncrementalResource &target,
        uint32_t blockSize,
        PayloadWriter &payload,
        bool estimateOnly,
        DeltaResult &result,
        std::string &error) {
    result = DeltaResult();
    std::ifstream baseInput(basePath, std::ios::binary);
    std::ifstream targetInput(targetPath, std::ios::binary);
    if (!baseInput) {
        error = "failed to open base file: " + basePath.string();
        return false;
    }
    if (!targetInput) {
        error = "failed to open target file: " + targetPath.string();
        return false;
    }

    std::unordered_multimap<std::string, uint64_t> baseBlocks;
    std::vector<char> baseBuffer(blockSize);
    uint64_t baseOffset = 0u;
    while (baseInput) {
        baseInput.read(baseBuffer.data(), static_cast<std::streamsize>(baseBuffer.size()));
        const std::streamsize count = baseInput.gcount();
        if (count > 0) {
            const uint32_t length = static_cast<uint32_t>(count);
            const Sha256Digest digest = HashBytes(baseBuffer.data(), static_cast<size_t>(length));
            baseBlocks.emplace(MakeBlockKey(digest, length), baseOffset);
            baseOffset += static_cast<uint64_t>(length);
        }
    }
    if (!baseInput.eof()) {
        error = "failed to read base file: " + basePath.string();
        return false;
    }

    std::vector<char> targetBuffer(blockSize);
    std::vector<char> comparisonBuffer(blockSize);
    uint64_t targetOffset = 0u;
    while (targetOffset < target.size) {
        const uint64_t remaining = target.size - targetOffset;
        const uint32_t length = static_cast<uint32_t>(std::min<uint64_t>(remaining, blockSize));
        if (!ReadExact(targetInput, targetBuffer.data(), length)) {
            error = "failed to read target file: " + targetPath.string();
            return false;
        }

        bool matched = false;
        const Sha256Digest digest = HashBytes(targetBuffer.data(), length);
        const std::string key = MakeBlockKey(digest, length);
        const auto range = baseBlocks.equal_range(key);
        for (auto iterator = range.first; iterator != range.second; ++iterator) {
            if (!ReadAt(baseInput, iterator->second, comparisonBuffer.data(), length, basePath, error)) {
                return false;
            }
            if (std::memcmp(targetBuffer.data(), comparisonBuffer.data(), length) == 0) {
                if (!result.segments.empty() &&
                        result.segments.back().type == SegmentType::BaseCopy &&
                        result.segments.back().sourceOffset + result.segments.back().length == iterator->second) {
                    result.segments.back().length += length;
                } else {
                    Segment segment;
                    segment.type = SegmentType::BaseCopy;
                    segment.sourceOffset = iterator->second;
                    segment.length = length;
                    result.segments.push_back(segment);
                }
                result.baseBytes += length;
                matched = true;
                break;
            }
        }

        if (!matched) {
            if (estimateOnly) {
                result.literalBytes += length;
                targetOffset += length;
                continue;
            }
            const uint64_t payloadOffset = payload.Size();
            if (!payload.Append(targetBuffer.data(), length, error)) {
                return false;
            }
            if (!result.segments.empty() &&
                    result.segments.back().type == SegmentType::Literal &&
                    result.segments.back().sourceOffset + result.segments.back().length == payloadOffset) {
                result.segments.back().length += length;
            } else {
                Segment segment;
                segment.type = SegmentType::Literal;
                segment.sourceOffset = payloadOffset;
                segment.length = length;
                result.segments.push_back(segment);
            }
            result.literalBytes += length;
        }
        targetOffset += length;
    }
    targetInput.clear();
    if (targetInput.peek() != std::char_traits<char>::eof()) {
        error = "target file changed while it was being packaged: " + targetPath.string();
        return false;
    }
    return true;
}

std::string ContentKey(uint64_t size, const Sha256Digest &digest) {
    return std::to_string(size) + ":" + Sha256ToHex(digest);
}

uint32_t CommonPrefixLength(const std::string &left, const std::string &right) {
    const size_t limit = std::min(left.size(), right.size());
    size_t index = 0u;
    while (index < limit && left[index] == right[index]) {
        ++index;
    }
    return static_cast<uint32_t>(index);
}

uint64_t ComputeBudgetBytes(
        uint64_t fullPackageBytes,
        const IncrementalPatchBuildOptions &options) {
    uint64_t budget = UINT64_MAX;
    if (options.packageBudgetBytes > 0u) {
        budget = std::min(budget, options.packageBudgetBytes);
    }
    if (options.packageBudgetRatio > 0.0 && fullPackageBytes > 0u) {
        const long double relative = static_cast<long double>(fullPackageBytes) *
                                     static_cast<long double>(options.packageBudgetRatio);
        if (relative < static_cast<long double>(UINT64_MAX)) {
            budget = std::min(budget, static_cast<uint64_t>(relative));
        }
    }
    const uint64_t hardLimit = ClampU64(
            options.limits.maxPackageBytes,
            IncrementalUpdateLimits::kHardMaxPackageBytes);
    budget = std::min(budget, hardLimit);
    return budget;
}

} // namespace

bool IncrementalUpdate::BuildPatch(
        const std::string &baseDirectory,
        const std::string &targetDirectory,
        const std::string &patchPath,
        const IncrementalPatchBuildOptions &options,
        IncrementalPatchBuildReport &report) {
    report = IncrementalPatchBuildReport();
    try {
        if (patchPath.empty()) {
            report.error = "patch path is empty";
            return false;
        }
        if (baseDirectory.empty() || targetDirectory.empty()) {
            report.error = "base and target directories are required";
            return false;
        }
        const fs::path basePath(baseDirectory);
        const fs::path targetPath(targetDirectory);
        if (IsWithinDirectory(targetPath, basePath) || IsWithinDirectory(basePath, targetPath)) {
            report.error = "base and target directories must not overlap";
            return false;
        }

        std::vector<IncrementalResource> baseManifest;
        std::vector<IncrementalResource> targetManifest;
        Sha256Digest baseManifestHash{};
        Sha256Digest targetManifestHash{};
        uint64_t baseBytes = 0u;
        uint64_t targetBytes = 0u;
        std::string manifestError;
        if (!ReadManifest(basePath, options.limits, baseManifest, baseManifestHash, baseBytes, manifestError)) {
            report.error = "base manifest failed: " + manifestError;
            return false;
        }
        if (!ReadManifest(targetPath, options.limits, targetManifest, targetManifestHash, targetBytes, manifestError)) {
            report.error = "target manifest failed: " + manifestError;
            return false;
        }

        report.fullPackageBytes = targetBytes;
        report.targetResources = static_cast<uint32_t>(targetManifest.size());
        report.baseManifestHash = Sha256ToHex(baseManifestHash);
        report.targetManifestHash = Sha256ToHex(targetManifestHash);

        std::unordered_map<std::string, const IncrementalResource *> baseByPath;
        std::unordered_map<std::string, const IncrementalResource *> baseByContent;
        std::unordered_map<uint64_t, std::vector<const IncrementalResource *>> baseBySize;
        baseByPath.reserve(baseManifest.size());
        baseByContent.reserve(baseManifest.size());
        for (const IncrementalResource &resource : baseManifest) {
            baseByPath.emplace(resource.path, &resource);
            baseByContent.emplace(ContentKey(resource.size, resource.sha256), &resource);
            if (resource.size > 0u) {
                baseBySize[resource.size].push_back(&resource);
            }
        }
        std::unordered_set<std::string> targetPaths;
        targetPaths.reserve(targetManifest.size());
        for (const IncrementalResource &resource : targetManifest) {
            targetPaths.insert(resource.path);
        }

        const fs::path outputPath(patchPath);
        if (IsWithinDirectory(outputPath, basePath) || IsWithinDirectory(outputPath, targetPath)) {
            report.error = "patch output must be outside the base and target trees";
            return false;
        }
        std::error_code ec;
        if (!outputPath.parent_path().empty()) {
            fs::create_directories(outputPath.parent_path(), ec);
            if (ec) {
                report.error = "failed to create patch directory: " + outputPath.parent_path().string();
                return false;
            }
        }
        const std::string suffix = MakeUniqueSuffix();
        const fs::path tempPatch = outputPath.string() + ".tmp-" + suffix;
        const fs::path payloadPath = outputPath.string() + ".payload-" + suffix;
        ScopedPathRemoval tempPatchCleanup(tempPatch);
        PayloadWriter payload(payloadPath);
        if (!payload.Open(report.error)) {
            return false;
        }

        const uint32_t blockSize = ClampU32(
                options.blockSize,
                IncrementalUpdateLimits::kHardMinBlockSize,
                IncrementalUpdateLimits::kHardMaxBlockSize);
        std::vector<Operation> operations;
        operations.reserve(targetManifest.size() + baseManifest.size());

        for (const IncrementalResource &target : targetManifest) {
            Operation operation;
            operation.path = target.path;
            operation.targetSize = target.size;
            operation.targetHash = target.sha256;
            const fs::path targetFile = targetPath / fs::path(target.path);

            const auto baseIterator = baseByPath.find(target.path);
            const IncrementalResource *source = baseIterator == baseByPath.end() ? nullptr : baseIterator->second;
            const bool samePath = source != nullptr;
            if (source == nullptr) {
                const auto contentIterator = baseByContent.find(ContentKey(target.size, target.sha256));
                if (contentIterator != baseByContent.end()) {
                    operation.type = OperationType::Copy;
                    operation.basePath = contentIterator->second->path;
                    operation.baseSize = contentIterator->second->size;
                    operation.baseHash = contentIterator->second->sha256;
                    operations.push_back(std::move(operation));
                    report.addedFiles++;
                    report.reusedBytes += target.size;
                    continue;
                }

                const auto sizeIterator = baseBySize.find(target.size);
                if (sizeIterator != baseBySize.end() && target.size > 0u) {
                    std::vector<const IncrementalResource *> candidates = sizeIterator->second;
                    std::sort(candidates.begin(), candidates.end(), [&target](const IncrementalResource *left, const IncrementalResource *right) {
                        const uint32_t leftPrefix = CommonPrefixLength(left->path, target.path);
                        const uint32_t rightPrefix = CommonPrefixLength(right->path, target.path);
                        if (leftPrefix != rightPrefix) {
                            return leftPrefix > rightPrefix;
                        }
                        return left->path < right->path;
                    });
                    constexpr size_t kMaxCandidates = 8u;
                    if (candidates.size() > kMaxCandidates) {
                        candidates.resize(kMaxCandidates);
                    }

                    uint64_t bestLiteralBytes = target.size;
                    const IncrementalResource *bestCandidate = nullptr;
                    std::string estimateError;
                    for (const IncrementalResource *candidate : candidates) {
                        const fs::path candidateFile = basePath / fs::path(candidate->path);
                        DeltaResult estimate;
                        if (!BuildDelta(
                                    candidateFile,
                                    targetFile,
                                    target,
                                    blockSize,
                                    payload,
                                    true,
                                    estimate,
                                    estimateError)) {
                            report.error = "delta estimate failed for '" + target.path + "': " + estimateError;
                            return false;
                        }
                        if (estimate.literalBytes < bestLiteralBytes) {
                            bestLiteralBytes = estimate.literalBytes;
                            bestCandidate = candidate;
                        }
                    }
                    source = bestCandidate;
                }
            }

            if (source != nullptr) {
                const IncrementalResource &base = *source;
                operation.basePath = base.path;
                operation.baseSize = base.size;
                operation.baseHash = base.sha256;
                if (base.size == target.size && base.sha256 == target.sha256) {
                    operation.type = OperationType::Copy;
                    operations.push_back(operation);
                    if (samePath) {
                        report.unchangedFiles++;
                    } else {
                        report.addedFiles++;
                    }
                    report.reusedBytes += target.size;
                    continue;
                }

                const fs::path baseFile = basePath / fs::path(base.path);
                const uint64_t payloadStart = payload.Size();
                DeltaResult delta;
                std::string deltaError;
                if (!BuildDelta(baseFile, targetFile, target, blockSize, payload, false, delta, deltaError)) {
                    report.error = "delta failed for '" + target.path + "': " + deltaError;
                    return false;
                }

                if (delta.literalBytes >= target.size) {
                    if (!payload.Truncate(payloadStart, report.error)) {
                        return false;
                    }
                    operation.type = OperationType::Add;
                    operation.basePath.clear();
                    operation.baseSize = 0u;
                    operation.baseHash = Sha256Digest{};
                    if (target.size > 0u) {
                        uint64_t payloadOffset = 0u;
                        if (!AppendWholeFileToPayload(targetFile, payload, target.size, payloadOffset, report.error)) {
                            return false;
                        }
                        Segment segment;
                        segment.type = SegmentType::Literal;
                        segment.sourceOffset = payloadOffset;
                        segment.length = target.size;
                        operation.segments.push_back(segment);
                    }
                    report.changedBytes += target.size;
                } else {
                    operation.type = OperationType::Delta;
                    operation.segments = std::move(delta.segments);
                    report.reusedBytes += delta.baseBytes;
                    report.changedBytes += delta.literalBytes;
                }
                if (samePath) {
                    report.modifiedFiles++;
                } else {
                    report.addedFiles++;
                }
                operations.push_back(std::move(operation));
                continue;
            }

            operation.type = OperationType::Add;
            if (target.size > 0u) {
                uint64_t payloadOffset = 0u;
                if (!AppendWholeFileToPayload(targetFile, payload, target.size, payloadOffset, report.error)) {
                    return false;
                }
                Segment segment;
                segment.type = SegmentType::Literal;
                segment.sourceOffset = payloadOffset;
                segment.length = target.size;
                operation.segments.push_back(segment);
            }
            operations.push_back(std::move(operation));
            report.addedFiles++;
            report.changedBytes += target.size;
        }

        for (const IncrementalResource &base : baseManifest) {
            if (targetPaths.find(base.path) != targetPaths.end()) {
                continue;
            }
            Operation operation;
            operation.type = OperationType::Remove;
            operation.path = base.path;
            operation.baseSize = base.size;
            operation.baseHash = base.sha256;
            operations.push_back(std::move(operation));
            report.deletedFiles++;
        }

        payload.Close();
        report.payloadBytes = payload.Size();
        report.operationCount = static_cast<uint32_t>(operations.size());

        std::vector<uint8_t> targetRecords;
        targetRecords.reserve(targetManifest.size() * 80u);
        for (const IncrementalResource &resource : targetManifest) {
            AppendU16LE(targetRecords, static_cast<uint16_t>(resource.path.size()));
            AppendBytes(targetRecords, resource.path.data(), resource.path.size());
            AppendU64LE(targetRecords, resource.size);
            AppendDigest(targetRecords, resource.sha256);
        }

        std::vector<uint8_t> operationRecords;
        operationRecords.reserve(operations.size() * 160u);
        for (const Operation &operation : operations) {
            AppendU8(operationRecords, static_cast<uint8_t>(operation.type));
            AppendU16LE(operationRecords, static_cast<uint16_t>(operation.path.size()));
            AppendBytes(operationRecords, operation.path.data(), operation.path.size());
            AppendU16LE(operationRecords, static_cast<uint16_t>(operation.basePath.size()));
            AppendBytes(operationRecords, operation.basePath.data(), operation.basePath.size());
            AppendU64LE(operationRecords, operation.targetSize);
            AppendDigest(operationRecords, operation.targetHash);
            AppendU64LE(operationRecords, operation.baseSize);
            AppendDigest(operationRecords, operation.baseHash);
            AppendU32LE(operationRecords, static_cast<uint32_t>(operation.segments.size()));
            for (const Segment &segment : operation.segments) {
                AppendU8(operationRecords, static_cast<uint8_t>(segment.type));
                AppendU64LE(operationRecords, segment.sourceOffset);
                AppendU64LE(operationRecords, segment.length);
            }
        }

        if (targetRecords.size() > UINT64_MAX - kPatchHeaderBytes ||
                operationRecords.size() > UINT64_MAX - kPatchHeaderBytes - targetRecords.size() ||
                payload.Size() > UINT64_MAX - kPatchHeaderBytes - targetRecords.size() - operationRecords.size()) {
            report.error = "patch size overflow";
            return false;
        }
        const uint64_t bodySize = kPatchHeaderBytes + targetRecords.size() +
                                  operationRecords.size() + payload.Size();
        uint8_t header[kPatchHeaderBytes]{};
        std::memcpy(header, kPatchMagic, sizeof(kPatchMagic));
        StoreU32LE(header + 8u, kPatchVersion);
        StoreU32LE(header + 12u, 0u);
        StoreU64LE(header + 16u, bodySize);
        StoreU64LE(header + 24u, targetBytes);
        StoreU64LE(header + 32u, payload.Size());
        StoreU32LE(header + 40u, static_cast<uint32_t>(targetManifest.size()));
        StoreU32LE(header + 44u, static_cast<uint32_t>(operations.size()));
        StoreU32LE(header + 48u, blockSize);
        StoreU32LE(header + 52u, 0u);
        std::memcpy(header + 56u, baseManifestHash.data(), baseManifestHash.size());
        std::memcpy(header + 88u, targetManifestHash.data(), targetManifestHash.size());

        HashingWriter writer(tempPatch);
        if (!writer.IsOpen()) {
            report.error = "failed to create patch file: " + tempPatch.string();
            return false;
        }
        if (!writer.Write(header, sizeof(header), report.error) ||
                !writer.Write(targetRecords.data(), targetRecords.size(), report.error) ||
                !writer.Write(operationRecords.data(), operationRecords.size(), report.error)) {
            return false;
        }

        std::ifstream payloadInput(payloadPath, std::ios::binary);
        if (!payloadInput) {
            report.error = "failed to reopen payload file";
            return false;
        }
        std::vector<char> buffer(256u * 1024u);
        uint64_t copiedPayload = 0u;
        while (payloadInput) {
            payloadInput.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = payloadInput.gcount();
            if (count > 0) {
                if (!writer.Write(buffer.data(), static_cast<size_t>(count), report.error)) {
                    return false;
                }
                copiedPayload += static_cast<uint64_t>(count);
            }
        }
        if (!payloadInput.eof() || copiedPayload != payload.Size()) {
            report.error = "failed to copy payload into patch";
            return false;
        }

        Sha256Digest packageDigest{};
        if (!writer.Finish(packageDigest, report.error)) {
            return false;
        }
        std::ofstream footer(tempPatch, std::ios::binary | std::ios::app);
        if (!footer) {
            report.error = "failed to append patch checksum";
            return false;
        }
        if (!WriteExact(footer, packageDigest.data(), packageDigest.size())) {
            report.error = "failed to write patch checksum";
            return false;
        }
        footer.flush();
        if (!footer) {
            report.error = "failed to flush patch checksum";
            return false;
        }
        footer.close();

        report.patchBytes = fs::file_size(tempPatch, ec);
        if (ec) {
            report.error = "failed to measure patch size";
            return false;
        }
        report.budgetBytes = ComputeBudgetBytes(targetBytes, options);
        report.withinBudget = report.patchBytes <= report.budgetBytes;

        if (report.patchBytes > ClampU64(options.limits.maxPackageBytes, IncrementalUpdateLimits::kHardMaxPackageBytes)) {
            fs::remove(tempPatch, ec);
            report.error = "patch exceeds the hard package size limit";
            return false;
        }
        if (options.enforceBudget && !report.withinBudget) {
            fs::remove(tempPatch, ec);
            report.error = "patch exceeds the accepted size budget";
            return false;
        }

        fs::rename(tempPatch, outputPath, ec);
        if (ec) {
            fs::remove(outputPath, ec);
            ec.clear();
            fs::rename(tempPatch, outputPath, ec);
        }
        if (ec) {
            report.error = "failed to publish patch file: " + outputPath.string();
            fs::remove(tempPatch, ec);
            return false;
        }

        report.success = true;
        report.error.clear();
        return true;
    } catch (const std::exception &exception) {
        report.error = std::string("incremental patch build failed: ") + exception.what();
        return false;
    } catch (...) {
        report.error = "incremental patch build failed with an unknown error";
        return false;
    }
}

namespace {

struct JournalState {
    bool exists = false;
    bool complete = false;
    std::string patchHash;
    std::string baseHash;
    std::string targetHash;
    std::set<uint32_t> completed;
};

fs::path JournalPath(const fs::path &stateDirectory, const std::string &transactionId) {
    if (transactionId.empty()) {
        return stateDirectory / "journal";
    }
    return stateDirectory / ("journal-" + transactionId);
}

bool LoadJournal(const fs::path &path, JournalState &state, std::string &error) {
    state = JournalState();
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return !ec;
    }
    if (ec) {
        error = "failed to inspect resume journal: " + path.string();
        return false;
    }

    std::ifstream input(path);
    if (!input) {
        error = "failed to open resume journal: " + path.string();
        return false;
    }
    std::string line;
    if (!std::getline(input, line) || line != kJournalMagic) {
        error = "resume journal has an invalid header";
        return false;
    }
    state.exists = true;
    while (std::getline(input, line)) {
        if (line.empty()) {
            continue;
        }
        if (line.rfind("patch ", 0u) == 0u) {
            state.patchHash = line.substr(6u);
        } else if (line.rfind("base ", 0u) == 0u) {
            state.baseHash = line.substr(5u);
        } else if (line.rfind("target ", 0u) == 0u) {
            state.targetHash = line.substr(7u);
        } else if (line.rfind("done ", 0u) == 0u) {
            const std::string value = line.substr(5u);
            try {
                const unsigned long index = std::stoul(value);
                if (index > std::numeric_limits<uint32_t>::max()) {
                    error = "resume journal contains an out-of-range operation index";
                    return false;
                }
                state.completed.insert(static_cast<uint32_t>(index));
            } catch (...) {
                error = "resume journal contains an invalid operation index";
                return false;
            }
        } else if (line == "complete") {
            state.complete = true;
        } else {
            error = "resume journal contains an unknown record";
            return false;
        }
    }
    return true;
}

bool WriteJournalHeader(
        const fs::path &path,
        const ParsedPackage &package,
        std::string &error) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "failed to create resume journal directory: " + path.parent_path().string();
        return false;
    }
    const fs::path temporary = path.string() + ".tmp-" + MakeUniqueSuffix();
    ScopedPathRemoval temporaryCleanup(temporary);
    {
        std::ofstream output(temporary, std::ios::out | std::ios::trunc);
        if (!output) {
            error = "failed to create resume journal: " + temporary.string();
            return false;
        }
        output << kJournalMagic << '\n'
               << "patch " << Sha256ToHex(package.packageHash) << '\n'
               << "base " << Sha256ToHex(package.baseManifestHash) << '\n'
               << "target " << Sha256ToHex(package.targetManifestHash) << '\n';
        output.flush();
        if (!output) {
            error = "failed to write resume journal: " + temporary.string();
            return false;
        }
    }
    fs::remove(path, ec);
    ec.clear();
    fs::rename(temporary, path, ec);
    if (ec) {
        fs::remove(temporary, ec);
        error = "failed to publish resume journal: " + path.string();
        return false;
    }
    return true;
}

class JournalWriter {
public:
    explicit JournalWriter(const fs::path &path) :
            m_path(path),
            m_pendingRecords(0u) {
        // empty
    }

    ~JournalWriter() {
        if (m_output.is_open()) {
            m_output.flush();
            m_output.close();
        }
    }

    bool Open(std::string &error) {
        m_output.open(m_path, std::ios::out | std::ios::app);
        if (!m_output) {
            error = "failed to open resume journal for append: " + m_path.string();
            return false;
        }
        return true;
    }

    bool Append(const std::string &record, std::string &error) {
        m_output << record << '\n';
        if (!m_output.good()) {
            error = "failed to append resume journal: " + m_path.string();
            return false;
        }
        m_pendingRecords++;
        if (m_pendingRecords >= 32u || record == "complete") {
            return Flush(error);
        }
        return m_output.good();
    }

    bool Flush(std::string &error) {
        m_output.flush();
        m_pendingRecords = 0u;
        if (!m_output) {
            error = "failed to append resume journal: " + m_path.string();
            return false;
        }
        return true;
    }

private:
    fs::path m_path;
    std::ofstream m_output;
    uint32_t m_pendingRecords;
};

bool EnsureTargetDirectory(const fs::path &target, std::string &error) {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(target, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "failed to inspect target directory: " + target.string();
        return false;
    }
    if (fs::exists(status)) {
        if (!fs::is_directory(status) || fs::is_symlink(status)) {
            error = "target path is not a directory: " + target.string();
            return false;
        }
        return true;
    }
    fs::create_directories(target, ec);
    if (ec) {
        error = "failed to create target directory: " + target.string();
        return false;
    }
    return true;
}

bool PruneTargetExtras(
        const fs::path &target,
        const std::unordered_map<std::string, const IncrementalResource *> &expected,
        uint64_t &removedFiles,
        std::string &error) {
    std::error_code ec;
    std::vector<fs::path> directories;
    fs::recursive_directory_iterator iterator(target, ec);
    if (ec) {
        error = "failed to enumerate target directory: " + target.string();
        return false;
    }
    const fs::recursive_directory_iterator end;
    const fs::path absolute = fs::absolute(target, ec);
    if (ec) {
        error = "failed to resolve target directory: " + target.string();
        return false;
    }
    while (iterator != end) {
        const fs::directory_entry &entry = *iterator;
        const fs::file_status status = entry.symlink_status(ec);
        if (ec) {
            error = "failed to inspect target entry: " + entry.path().string();
            return false;
        }
        if (status.type() == fs::file_type::directory) {
            directories.push_back(entry.path());
        } else if (status.type() == fs::file_type::regular) {
            const fs::path relative = entry.path().lexically_relative(absolute);
            std::string logical;
            if (!CanonicalizeLogicalPath(
                        relative.generic_string(),
                        IncrementalUpdateLimits::kHardMaxPathBytes,
                        logical,
                        error)) {
                return false;
            }
            if (expected.find(logical) == expected.end()) {
                fs::remove(entry.path(), ec);
                if (ec) {
                    error = "failed to remove stale target file: " + entry.path().string();
                    return false;
                }
                removedFiles++;
            }
        } else if (status.type() == fs::file_type::symlink) {
            fs::remove(entry.path(), ec);
            if (ec) {
                error = "failed to remove symlink from target: " + entry.path().string();
                return false;
            }
            removedFiles++;
        } else {
            error = "target tree contains a non-regular file: " + entry.path().string();
            return false;
        }
        iterator.increment(ec);
        if (ec) {
            error = "failed while enumerating target directory: " + target.string();
            return false;
        }
    }

    std::sort(directories.begin(), directories.end(), [](const fs::path &left, const fs::path &right) {
        return left.native().size() > right.native().size();
    });
    for (const fs::path &directory : directories) {
        if (directory == target) {
            continue;
        }
        fs::remove(directory, ec);
        ec.clear();
    }
    return true;
}

bool VerifyDirectoryManifest(
        const fs::path &target,
        const std::vector<IncrementalResource> &expected,
        const IncrementalUpdateLimits &limits,
        std::vector<std::string> &issues,
        std::string &error) {
    std::vector<IncrementalResource> actual;
    Sha256Digest actualHash{};
    uint64_t actualBytes = 0u;
    if (!ReadManifest(target, limits, actual, actualHash, actualBytes, error)) {
        return false;
    }

    std::unordered_map<std::string, const IncrementalResource *> actualByPath;
    actualByPath.reserve(actual.size());
    for (const IncrementalResource &resource : actual) {
        actualByPath.emplace(resource.path, &resource);
    }
    std::unordered_set<std::string> expectedPaths;
    expectedPaths.reserve(expected.size());
    issues.clear();
    constexpr size_t kMaxIssues = 128u;
    for (const IncrementalResource &resource : expected) {
        expectedPaths.insert(resource.path);
        const auto iterator = actualByPath.find(resource.path);
        if (iterator == actualByPath.end()) {
            if (issues.size() < kMaxIssues) {
                issues.push_back("missing: " + resource.path);
            }
            continue;
        }
        const IncrementalResource &found = *iterator->second;
        if (found.size != resource.size) {
            if (issues.size() < kMaxIssues) {
                issues.push_back("size mismatch: " + resource.path);
            }
        } else if (found.sha256 != resource.sha256) {
            if (issues.size() < kMaxIssues) {
                issues.push_back("hash mismatch: " + resource.path);
            }
        }
    }
    for (const IncrementalResource &resource : actual) {
        if (expectedPaths.find(resource.path) == expectedPaths.end() && issues.size() < kMaxIssues) {
            issues.push_back("unexpected: " + resource.path);
        }
    }
    if (actualHash != ComputeManifestHash(expected) && issues.empty()) {
        issues.push_back("manifest hash mismatch");
    }
    return true;
}

bool VerifyDirectoryStructure(
        const fs::path &target,
        const std::vector<IncrementalResource> &expected,
        const IncrementalUpdateLimits &limits,
        std::vector<std::string> &issues,
        std::string &error) {
    std::vector<std::pair<std::string, fs::path>> files;
    const uint32_t maxResources = ClampU32(
            limits.maxResources,
            1u,
            IncrementalUpdateLimits::kHardMaxResources);
    const uint32_t maxPathBytes = ClampU32(
            limits.maxPathBytes,
            1u,
            IncrementalUpdateLimits::kHardMaxPathBytes);
    if (!CollectRegularFiles(target, maxResources, maxPathBytes, files, error)) {
        return false;
    }

    std::unordered_set<std::string> actualPaths;
    actualPaths.reserve(files.size());
    for (const auto &file : files) {
        actualPaths.insert(file.first);
    }
    std::unordered_set<std::string> expectedPaths;
    expectedPaths.reserve(expected.size());
    issues.clear();
    constexpr size_t kMaxIssues = 128u;
    for (const IncrementalResource &resource : expected) {
        expectedPaths.insert(resource.path);
        if (actualPaths.find(resource.path) == actualPaths.end()) {
            if (issues.size() < kMaxIssues) {
                issues.push_back("missing: " + resource.path);
            }
            continue;
        }
        const fs::path physical = target / fs::path(resource.path);
        std::error_code ec;
        const uint64_t size = fs::file_size(physical, ec);
        if (ec || size != resource.size) {
            if (issues.size() < kMaxIssues) {
                issues.push_back("size mismatch: " + resource.path);
            }
        }
    }
    for (const auto &file : files) {
        if (expectedPaths.find(file.first) == expectedPaths.end() && issues.size() < kMaxIssues) {
            issues.push_back("unexpected: " + file.first);
        }
    }
    return true;
}

bool ReadPackage(
        const fs::path &patchPath,
        const IncrementalUpdateLimits &limits,
        ParsedPackage &package,
        std::string &error) {
    std::error_code ec;
    const uintmax_t fileSize = fs::file_size(patchPath, ec);
    if (ec) {
        error = "failed to read patch size: " + patchPath.string();
        return false;
    }
    if (fileSize > ClampU64(limits.maxPackageBytes, IncrementalUpdateLimits::kHardMaxPackageBytes)) {
        error = "patch exceeds the configured package size limit";
        return false;
    }
    if (fileSize < kPatchHeaderBytes + kDigestBytes) {
        error = "patch file is too small";
        return false;
    }

    std::ifstream input(patchPath, std::ios::binary);
    if (!input) {
        error = "failed to open patch file: " + patchPath.string();
        return false;
    }
    uint8_t header[kPatchHeaderBytes];
    if (!ReadExact(input, header, sizeof(header))) {
        error = "failed to read patch header";
        return false;
    }
    if (std::memcmp(header, kPatchMagic, sizeof(kPatchMagic)) != 0) {
        error = "patch magic is invalid";
        return false;
    }
    const uint32_t version = LoadU32LE(header + 8u);
    if (version != kPatchVersion) {
        error = "patch format version is not supported";
        return false;
    }
    const uint64_t bodySize = LoadU64LE(header + 16u);
    const uint64_t fullPackageBytes = LoadU64LE(header + 24u);
    const uint64_t payloadBytes = LoadU64LE(header + 32u);
    const uint32_t targetCount = LoadU32LE(header + 40u);
    const uint32_t operationCount = LoadU32LE(header + 44u);
    const uint32_t blockSize = LoadU32LE(header + 48u);
    std::memcpy(package.baseManifestHash.data(), header + 56u, kDigestBytes);
    std::memcpy(package.targetManifestHash.data(), header + 88u, kDigestBytes);

    if (bodySize < kPatchHeaderBytes ||
            bodySize > static_cast<uint64_t>(fileSize) - kDigestBytes ||
            bodySize + kDigestBytes != static_cast<uint64_t>(fileSize)) {
        error = "patch body size is inconsistent";
        return false;
    }
    if (payloadBytes > bodySize - kPatchHeaderBytes) {
        error = "patch payload size is inconsistent";
        return false;
    }
    if (blockSize != 0u &&
            (blockSize < IncrementalUpdateLimits::kHardMinBlockSize ||
                    blockSize > IncrementalUpdateLimits::kHardMaxBlockSize)) {
        error = "patch block size is outside the supported range";
        return false;
    }
    const uint32_t maxResources = ClampU32(
            limits.maxResources,
            1u,
            IncrementalUpdateLimits::kHardMaxResources);
    if (targetCount > maxResources) {
        error = "patch target manifest exceeds the resource budget";
        return false;
    }
    if (operationCount > static_cast<uint64_t>(maxResources) * 2u + 1u) {
        error = "patch operation count exceeds the resource budget";
        return false;
    }
    const uint32_t maxPathBytes = ClampU32(
            limits.maxPathBytes,
            1u,
            IncrementalUpdateLimits::kHardMaxPathBytes);
    const uint64_t maxFileBytes = ClampU64(
            limits.maxFileBytes,
            IncrementalUpdateLimits::kHardMaxFileBytes);

    package = ParsedPackage();
    package.fullPackageBytes = fullPackageBytes;
    package.payloadBytes = payloadBytes;
    package.blockSize = blockSize;
    std::memcpy(package.baseManifestHash.data(), header + 56u, kDigestBytes);
    std::memcpy(package.targetManifestHash.data(), header + 88u, kDigestBytes);

    std::unordered_set<std::string> targetPaths;
    targetPaths.reserve(targetCount);
    uint64_t targetBytes = 0u;
    package.targetManifest.reserve(targetCount);
    for (uint32_t index = 0u; index < targetCount; ++index) {
        uint16_t pathLength = 0u;
        std::string rawPath;
        if (!ReadExact(input, &pathLength, sizeof(pathLength))) {
            error = "patch target manifest is truncated";
            return false;
        }
        const uint16_t pathLengthLE = static_cast<uint16_t>(pathLength);
        const uint16_t storedLength = LoadU16LE(reinterpret_cast<const uint8_t *>(&pathLengthLE));
        if (storedLength == 0u || storedLength > maxPathBytes) {
            error = "patch target path length is invalid";
            return false;
        }
        rawPath.resize(storedLength);
        uint64_t size = 0u;
        Sha256Digest digest{};
        if (!ReadExact(input, &rawPath[0], storedLength) ||
                !ReadExact(input, &size, sizeof(size)) ||
                !ReadExact(input, digest.data(), digest.size())) {
            error = "patch target manifest is truncated";
            return false;
        }
        const uint64_t sizeLE = LoadU64LE(reinterpret_cast<const uint8_t *>(&size));
        std::string logical;
        if (!CanonicalizeLogicalPath(rawPath, maxPathBytes, logical, error)) {
            return false;
        }
        if (!targetPaths.insert(logical).second) {
            error = "patch target manifest contains a duplicate path: " + logical;
            return false;
        }
        if (sizeLE > maxFileBytes) {
            error = "patch target file exceeds the configured file budget: " + logical;
            return false;
        }
        if (sizeLE > std::numeric_limits<uint64_t>::max() - targetBytes) {
            error = "patch target manifest size overflow";
            return false;
        }
        targetBytes += sizeLE;
        IncrementalResource resource;
        resource.path = std::move(logical);
        resource.size = sizeLE;
        resource.sha256 = digest;
        package.targetManifest.push_back(std::move(resource));
    }
    if (targetBytes != fullPackageBytes) {
        error = "patch full package size does not match the target manifest";
        return false;
    }
    if (!std::is_sorted(package.targetManifest.begin(), package.targetManifest.end(), [](const auto &left, const auto &right) {
            return left.path < right.path;
        })) {
        error = "patch target manifest is not sorted";
        return false;
    }
    if (ComputeManifestHash(package.targetManifest) != package.targetManifestHash) {
        error = "patch target manifest hash does not match the header";
        return false;
    }

    std::unordered_set<std::string> coveredTargets;
    coveredTargets.reserve(targetCount);
    package.operations.reserve(operationCount);
    for (uint32_t index = 0u; index < operationCount; ++index) {
        uint8_t rawType = 0u;
        uint16_t rawPathLength = 0u;
        if (!ReadExact(input, &rawType, sizeof(rawType)) ||
                !ReadExact(input, &rawPathLength, sizeof(rawPathLength))) {
            error = "patch operation table is truncated";
            return false;
        }
        const uint16_t pathLength = LoadU16LE(reinterpret_cast<const uint8_t *>(&rawPathLength));
        if (pathLength == 0u || pathLength > maxPathBytes || rawType > static_cast<uint8_t>(OperationType::Remove)) {
            error = "patch operation header is invalid";
            return false;
        }
        std::string rawPath(pathLength, '\0');
        uint16_t rawBasePathLength = 0u;
        uint64_t targetSizeRaw = 0u;
        Sha256Digest targetHash{};
        uint64_t baseSizeRaw = 0u;
        Sha256Digest baseHash{};
        uint32_t segmentCountRaw = 0u;
        if (!ReadExact(input, &rawPath[0], pathLength) ||
                !ReadExact(input, &rawBasePathLength, sizeof(rawBasePathLength))) {
            error = "patch operation table is truncated";
            return false;
        }
        const uint16_t basePathLength = LoadU16LE(reinterpret_cast<const uint8_t *>(&rawBasePathLength));
        std::string rawBasePath(basePathLength, '\0');
        if (basePathLength > maxPathBytes) {
            error = "patch base path length is invalid";
            return false;
        }
        if (basePathLength > 0u && !ReadExact(input, &rawBasePath[0], basePathLength)) {
            error = "patch operation table is truncated";
            return false;
        }
        if (!ReadExact(input, &targetSizeRaw, sizeof(targetSizeRaw)) ||
                !ReadExact(input, targetHash.data(), targetHash.size()) ||
                !ReadExact(input, &baseSizeRaw, sizeof(baseSizeRaw)) ||
                !ReadExact(input, baseHash.data(), baseHash.size()) ||
                !ReadExact(input, &segmentCountRaw, sizeof(segmentCountRaw))) {
            error = "patch operation table is truncated";
            return false;
        }
        const uint32_t segmentCount = LoadU32LE(reinterpret_cast<const uint8_t *>(&segmentCountRaw));
        const uint64_t targetSize = LoadU64LE(reinterpret_cast<const uint8_t *>(&targetSizeRaw));
        const uint64_t baseSize = LoadU64LE(reinterpret_cast<const uint8_t *>(&baseSizeRaw));
        std::string logical;
        if (!CanonicalizeLogicalPath(rawPath, maxPathBytes, logical, error)) {
            return false;
        }
        std::string baseLogical;
        if (basePathLength > 0u &&
                !CanonicalizeLogicalPath(rawBasePath, maxPathBytes, baseLogical, error)) {
            return false;
        }
        const uint64_t maxSegments = targetSize / IncrementalUpdateLimits::kHardMinBlockSize + 2u;
        if (segmentCount > kMaxSegmentCount ||
                static_cast<uint64_t>(segmentCount) > maxSegments) {
            error = "patch operation segment count is invalid: " + logical;
            return false;
        }

        Operation operation;
        operation.type = static_cast<OperationType>(rawType);
        operation.path = std::move(logical);
        operation.basePath = std::move(baseLogical);
        operation.targetSize = targetSize;
        operation.targetHash = targetHash;
        operation.baseSize = baseSize;
        operation.baseHash = baseHash;
        operation.segments.reserve(segmentCount);
        uint64_t segmentBytes = 0u;
        for (uint32_t segmentIndex = 0u; segmentIndex < segmentCount; ++segmentIndex) {
            uint8_t rawSegmentType = 0u;
            uint64_t sourceOffsetRaw = 0u;
            uint64_t lengthRaw = 0u;
            if (!ReadExact(input, &rawSegmentType, sizeof(rawSegmentType)) ||
                    !ReadExact(input, &sourceOffsetRaw, sizeof(sourceOffsetRaw)) ||
                    !ReadExact(input, &lengthRaw, sizeof(lengthRaw))) {
                error = "patch operation segment table is truncated";
                return false;
            }
            if (rawSegmentType > static_cast<uint8_t>(SegmentType::Literal)) {
                error = "patch operation contains an unknown segment type";
                return false;
            }
            Segment segment;
            segment.type = static_cast<SegmentType>(rawSegmentType);
            segment.sourceOffset = LoadU64LE(reinterpret_cast<const uint8_t *>(&sourceOffsetRaw));
            segment.length = LoadU64LE(reinterpret_cast<const uint8_t *>(&lengthRaw));
            if (segment.length > std::numeric_limits<uint64_t>::max() - segmentBytes) {
                error = "patch operation segment size overflow";
                return false;
            }
            segmentBytes += segment.length;
            if (segment.type == SegmentType::Literal) {
                if (segment.sourceOffset > payloadBytes ||
                        segment.length > payloadBytes - segment.sourceOffset) {
                    error = "patch literal segment points outside the payload";
                    return false;
                }
            } else {
                if (segment.sourceOffset > baseSize ||
                        segment.length > baseSize - segment.sourceOffset) {
                    error = "patch base segment points outside the base file";
                    return false;
                }
            }
            operation.segments.push_back(segment);
        }

        switch (operation.type) {
        case OperationType::Copy:
            if (segmentCount != 0u || targetSize != baseSize || targetHash != baseHash ||
                    operation.basePath.empty()) {
                error = "patch copy operation is inconsistent";
                return false;
            }
            break;
        case OperationType::Delta:
            if (operation.basePath.empty()) {
                error = "patch delta operation has no base path";
                return false;
            }
            if (segmentBytes != targetSize) {
                error = "patch file operation does not reconstruct the target size";
                return false;
            }
            break;
        case OperationType::Add:
            if (!operation.basePath.empty() || baseSize != 0u) {
                error = "patch add operation unexpectedly references a base file";
                return false;
            }
            if (segmentBytes != targetSize) {
                error = "patch file operation does not reconstruct the target size";
                return false;
            }
            break;
        case OperationType::Remove:
            if (segmentCount != 0u || targetSize != 0u) {
                error = "patch remove operation is inconsistent";
                return false;
            }
            break;
        }

        if (operation.type == OperationType::Remove) {
            if (targetPaths.find(operation.path) != targetPaths.end()) {
                error = "patch removes a path that is present in the target manifest";
                return false;
            }
        } else {
            if (targetPaths.find(operation.path) == targetPaths.end()) {
                error = "patch operation references a path outside the target manifest: " + operation.path;
                return false;
            }
            if (!coveredTargets.insert(operation.path).second) {
                error = "patch contains duplicate operations for a target path: " + operation.path;
                return false;
            }
        }
        package.operations.push_back(std::move(operation));
    }
    if (coveredTargets.size() != targetPaths.size()) {
        error = "patch does not cover every target resource";
        return false;
    }

    const std::streamoff payloadPosition = input.tellg();
    if (payloadPosition < 0) {
        error = "failed to locate patch payload";
        return false;
    }
    package.payloadOffset = static_cast<uint64_t>(payloadPosition);
    if (package.payloadOffset > bodySize ||
            payloadBytes != bodySize - package.payloadOffset) {
        error = "patch payload offset is inconsistent";
        return false;
    }

    input.clear();
    input.seekg(0, std::ios::beg);
    Sha256 packageHash;
    std::vector<char> hashBuffer(256u * 1024u);
    uint64_t hashed = 0u;
    while (hashed < bodySize) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(hashBuffer.size(), bodySize - hashed));
        if (!ReadExact(input, hashBuffer.data(), want)) {
            error = "failed to hash patch body";
            return false;
        }
        packageHash.Update(hashBuffer.data(), want);
        hashed += want;
    }
    Sha256Digest storedDigest{};
    if (!ReadExact(input, storedDigest.data(), storedDigest.size())) {
        error = "patch checksum is missing";
        return false;
    }
    package.packageHash = packageHash.Final();
    if (package.packageHash != storedDigest) {
        error = "patch checksum does not match its contents";
        return false;
    }
    return true;
}

enum class MaterializeStatus {
    Success,
    Skipped,
    Interrupted,
    Failed
};

bool FileMatches(const fs::path &path, const IncrementalResource &expected) {
    std::string error;
    uint64_t size = 0u;
    Sha256Digest digest{};
    if (!IncrementalUpdate::HashFile(path.string(), size, digest, error)) {
        return false;
    }
    return size == expected.size && digest == expected.sha256;
}

bool CopyRange(
        std::istream &input,
        std::ostream &output,
        uint64_t offset,
        uint64_t length,
        uint64_t &bytesCopied,
        Sha256 *hash,
        std::string &error) {
    input.clear();
    input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!input) {
        error = "failed to seek update source";
        return false;
    }
    std::vector<char> buffer(256u * 1024u);
    uint64_t remaining = length;
    bytesCopied = 0u;
    while (remaining > 0u) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), remaining));
        if (!ReadExact(input, buffer.data(), want)) {
            error = "failed to read update source";
            return false;
        }
        if (hash != nullptr) {
            hash->Update(buffer.data(), want);
        }
        if (!WriteExact(output, buffer.data(), want)) {
            error = "failed to write reconstructed resource";
            return false;
        }
        remaining -= want;
        bytesCopied += want;
    }
    return true;
}

MaterializeStatus MaterializeOperation(
        const ParsedPackage &package,
        const Operation &operation,
        const fs::path &baseRoot,
        const fs::path &targetRoot,
        const fs::path &patchPath,
        const IncrementalPatchApplyOptions &options,
        const std::string &transactionId,
        IncrementalPatchApplyReport &report,
        std::string &error) {
    const fs::path targetFile = targetRoot / fs::path(operation.path);
    IncrementalResource expected;
    expected.path = operation.path;
    expected.size = operation.targetSize;
    expected.sha256 = operation.targetHash;

    std::error_code ec;
    const fs::file_status existingStatus = fs::symlink_status(targetFile, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "failed to inspect target file: " + targetFile.string();
        return MaterializeStatus::Failed;
    }
    if (!ec && fs::is_regular_file(existingStatus) && FileMatches(targetFile, expected)) {
        return MaterializeStatus::Skipped;
    }
    ec.clear();
    if (fs::exists(existingStatus)) {
        if (!RemoveFileIfPresent(targetFile, error)) {
            return MaterializeStatus::Failed;
        }
    }
    fs::create_directories(targetFile.parent_path(), ec);
    if (ec) {
        error = "failed to create target directory for: " + operation.path;
        return MaterializeStatus::Failed;
    }

    if (operation.type == OperationType::Copy) {
        const fs::path baseFile = baseRoot / fs::path(operation.basePath);
        bool linked = false;
        if (options.linkUnchangedFiles) {
            ec.clear();
            fs::create_hard_link(baseFile, targetFile, ec);
            linked = !ec;
        }
        if (linked) {
            report.filesLinked++;
            if (!options.verifyBaseManifest && !FileMatches(targetFile, expected)) {
                error = "hard-linked resource does not match the target manifest: " + operation.path;
                return MaterializeStatus::Failed;
            }
            return MaterializeStatus::Success;
        }

        uint64_t copied = 0u;
        if (!CopyFileBytes(baseFile, targetFile, copied, error)) {
            return MaterializeStatus::Failed;
        }
        if (!FileMatches(targetFile, expected)) {
            error = "copied resource does not match the target manifest: " + operation.path;
            return MaterializeStatus::Failed;
        }
        report.filesCopied++;
        report.bytesWritten += copied;
        report.bytesReadFromBase += copied;
        return MaterializeStatus::Success;
    }

    const fs::path temporary = targetFile.parent_path() / (".aipk-part-" + transactionId);
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!output) {
            error = "failed to create temporary target file: " + temporary.string();
            return MaterializeStatus::Failed;
        }
        std::ifstream patchInput(patchPath, std::ios::binary);
        if (!patchInput) {
            error = "failed to reopen patch payload";
            return MaterializeStatus::Failed;
        }
        std::ifstream baseInput;
        const fs::path baseFile = baseRoot / fs::path(operation.basePath);
        for (const Segment &segment : operation.segments) {
            if (segment.type == SegmentType::BaseCopy && !baseInput.is_open()) {
                baseInput.open(baseFile, std::ios::binary);
                if (!baseInput) {
                    error = "failed to open base resource: " + operation.path;
                    return MaterializeStatus::Failed;
                }
            }
        }

        Sha256 writtenHash;
        uint64_t payloadBytesThisFile = 0u;
        for (const Segment &segment : operation.segments) {
            if (segment.type == SegmentType::BaseCopy) {
                uint64_t copied = 0u;
                if (!CopyRange(baseInput, output, segment.sourceOffset, segment.length, copied, &writtenHash, error)) {
                    return MaterializeStatus::Failed;
                }
                report.bytesReadFromBase += copied;
                report.bytesWritten += copied;
            } else {
                uint64_t copied = 0u;
                if (!CopyRange(
                            patchInput,
                            output,
                            package.payloadOffset + segment.sourceOffset,
                            segment.length,
                            copied,
                            &writtenHash,
                            error)) {
                    return MaterializeStatus::Failed;
                }
                payloadBytesThisFile += copied;
                report.bytesWritten += copied;
                if (options.interruptAfterPayloadBytes != UINT64_MAX &&
                        payloadBytesThisFile >= options.interruptAfterPayloadBytes) {
                    output.flush();
                    output.close();
                    error = "apply interrupted after a payload checkpoint";
                    return MaterializeStatus::Interrupted;
                }
            }
        }
        output.flush();
        if (!output) {
            error = "failed to flush reconstructed resource: " + operation.path;
            return MaterializeStatus::Failed;
        }

        const uint64_t writtenSize = fs::file_size(temporary, ec);
        if (ec || writtenSize != operation.targetSize) {
            error = "reconstructed resource has the wrong size: " + operation.path;
            return MaterializeStatus::Failed;
        }
        const Sha256Digest writtenDigest = writtenHash.Final();
        if (writtenDigest != operation.targetHash) {
            error = "reconstructed resource failed its content checksum: " + operation.path;
            return MaterializeStatus::Failed;
        }
    }

    ec.clear();
    fs::rename(temporary, targetFile, ec);
    if (ec) {
        fs::remove(targetFile, ec);
        ec.clear();
        fs::rename(temporary, targetFile, ec);
    }
    if (ec) {
        fs::remove(temporary, ec);
        error = "failed to publish reconstructed resource: " + operation.path;
        return MaterializeStatus::Failed;
    }
    report.filesReconstructed++;
    return MaterializeStatus::Success;
}

} // namespace

bool IncrementalUpdate::ApplyPatch(
        const std::string &patchPath,
        const std::string &baseDirectory,
        const std::string &targetDirectory,
        const IncrementalPatchApplyOptions &options,
        IncrementalPatchApplyReport &report) {
    report = IncrementalPatchApplyReport();
    try {
        if (patchPath.empty() || baseDirectory.empty() || targetDirectory.empty()) {
            report.error = "patch, base and target paths are required";
            return false;
        }
        const fs::path baseRoot(baseDirectory);
        const fs::path targetRoot(targetDirectory);
        if (IsWithinDirectory(targetRoot, baseRoot) || IsWithinDirectory(baseRoot, targetRoot)) {
            report.error = "base and target directories must not overlap";
            return false;
        }

        ParsedPackage package;
        if (!ReadPackage(fs::path(patchPath), options.limits, package, report.error)) {
            return false;
        }
        report.totalOperations = static_cast<uint32_t>(package.operations.size());
        report.baseManifestHash = Sha256ToHex(package.baseManifestHash);
        report.targetManifestHash = Sha256ToHex(package.targetManifestHash);

        if (!EnsureTargetDirectory(targetRoot, report.error)) {
            return false;
        }
        fs::path stateDirectory;
        if (options.stateDirectory.empty()) {
            const fs::path normalizedTarget = targetRoot.lexically_normal();
            stateDirectory = normalizedTarget.parent_path() /
                             (normalizedTarget.filename().string() + ".aipk-state");
        } else {
            stateDirectory = fs::path(options.stateDirectory);
        }
        if (IsWithinDirectory(stateDirectory, baseRoot) ||
                IsWithinDirectory(baseRoot, stateDirectory) ||
                IsWithinDirectory(stateDirectory, targetRoot) ||
                IsWithinDirectory(targetRoot, stateDirectory)) {
            report.error = "resume state directory must be outside the base and target trees";
            return false;
        }
        if (!options.transactionId.empty()) {
            const std::string &transaction = options.transactionId;
            const bool safe = transaction.size() <= 128u && transaction != "." && transaction != ".." &&
                              std::all_of(transaction.begin(), transaction.end(), [](char character) {
                                  return (character >= 'a' && character <= 'z') ||
                                         (character >= 'A' && character <= 'Z') ||
                                         (character >= '0' && character <= '9') ||
                                         character == '-' || character == '_' || character == '.';
                              });
            if (!safe) {
                report.error = "transaction id contains unsupported characters";
                return false;
            }
        }
        const std::string transactionId = options.transactionId.empty()
                                                  ? Sha256ToHex(package.packageHash).substr(0u, 16u)
                                                  : options.transactionId;
        const fs::path journalPath = JournalPath(stateDirectory, transactionId);
        JournalState journal;
        if (!LoadJournal(journalPath, journal, report.error)) {
            return false;
        }
        if (journal.exists) {
            if (journal.patchHash != Sha256ToHex(package.packageHash) ||
                    journal.baseHash != report.baseManifestHash ||
                    journal.targetHash != report.targetManifestHash) {
                report.error = "resume journal belongs to a different patch or target";
                return false;
            }
            for (uint32_t index : journal.completed) {
                if (index >= package.operations.size()) {
                    report.error = "resume journal references an unknown operation";
                    return false;
                }
            }
            report.resumed = true;
        }

        if (journal.complete) {
            std::vector<std::string> issues;
            if (VerifyDirectoryManifest(
                        targetRoot,
                        package.targetManifest,
                        options.limits,
                        issues,
                        report.error)) {
                if (issues.empty()) {
                    report.success = true;
                    report.alreadyApplied = true;
                    report.completedOperations = report.totalOperations;
                    return true;
                }
            }
            journal.complete = false;
            journal.completed.clear();
            if (!WriteJournalHeader(journalPath, package, report.error)) {
                return false;
            }
        } else if (!journal.exists) {
            if (!WriteJournalHeader(journalPath, package, report.error)) {
                return false;
            }
        }
        JournalWriter journalWriter(journalPath);
        if (!journalWriter.Open(report.error)) {
            return false;
        }

        std::vector<IncrementalResource> baseManifest;
        std::unordered_map<std::string, const IncrementalResource *> baseResources;
        if (options.verifyBaseManifest) {
            Sha256Digest baseManifestHash{};
            uint64_t baseBytes = 0u;
            std::string manifestError;
            if (!ReadManifest(baseRoot, options.limits, baseManifest, baseManifestHash, baseBytes, manifestError)) {
                report.error = "base manifest failed: " + manifestError;
                return false;
            }
            if (baseManifestHash != package.baseManifestHash) {
                report.error = "installed base does not match the base version required by the patch";
                return false;
            }
            report.baseVerified = true;
            baseResources.reserve(baseManifest.size());
            for (const IncrementalResource &resource : baseManifest) {
                baseResources.emplace(resource.path, &resource);
            }
        }

        std::unordered_map<std::string, const IncrementalResource *> targetByPath;
        targetByPath.reserve(package.targetManifest.size());
        for (const IncrementalResource &resource : package.targetManifest) {
            targetByPath.emplace(resource.path, &resource);
        }
        if (options.pruneExtraFiles) {
            uint64_t removed = 0u;
            if (!PruneTargetExtras(targetRoot, targetByPath, removed, report.error)) {
                return false;
            }
            report.filesRemoved += removed;
        }

        uint32_t newlyCompleted = 0u;
        report.completedOperations = static_cast<uint32_t>(journal.completed.size());
        for (uint32_t index = 0u; index < package.operations.size(); ++index) {
            if (newlyCompleted >= options.interruptAfterCompletedOperations) {
                report.interrupted = true;
                report.error = "apply interrupted after an operation checkpoint";
                journalWriter.Flush(report.error);
                return false;
            }
            const Operation &operation = package.operations[index];
            const bool recorded = journal.completed.find(index) != journal.completed.end();
            if (options.verifyBaseManifest && !operation.basePath.empty()) {
                const auto baseIterator = baseResources.find(operation.basePath);
                if (baseIterator == baseResources.end() ||
                        baseIterator->second->size != operation.baseSize ||
                        baseIterator->second->sha256 != operation.baseHash) {
                    report.error = "patch base reference does not match the installed base: " + operation.path;
                    return false;
                }
            }
            if (operation.type == OperationType::Remove) {
                const fs::path targetFile = targetRoot / fs::path(operation.path);
                std::error_code ec;
                if (!fs::exists(targetFile, ec)) {
                    if (!recorded) {
                        if (!journalWriter.Append("done " + std::to_string(index), report.error)) {
                            return false;
                        }
                        journal.completed.insert(index);
                        report.completedOperations++;
                    }
                    report.skippedOperations++;
                    newlyCompleted++;
                    continue;
                }
                if (!RemoveFileIfPresent(targetFile, report.error)) {
                    return false;
                }
                report.filesRemoved++;
                if (!journalWriter.Append("done " + std::to_string(index), report.error)) {
                    return false;
                }
                journal.completed.insert(index);
                report.completedOperations++;
                newlyCompleted++;
                continue;
            }

            const MaterializeStatus status = MaterializeOperation(
                    package,
                    operation,
                    baseRoot,
                    targetRoot,
                    fs::path(patchPath),
                    options,
                    transactionId,
                    report,
                    report.error);
            if (status == MaterializeStatus::Interrupted) {
                report.interrupted = true;
                journalWriter.Flush(report.error);
                return false;
            }
            if (status == MaterializeStatus::Failed) {
                return false;
            }
            if (status == MaterializeStatus::Skipped) {
                report.skippedOperations++;
            }
            if (!recorded) {
                if (!journalWriter.Append("done " + std::to_string(index), report.error)) {
                    return false;
                }
                journal.completed.insert(index);
                report.completedOperations++;
            }
            newlyCompleted++;
            if (options.progress && !options.progress(
                                           static_cast<uint32_t>(journal.completed.size()),
                                           report.totalOperations)) {
                report.interrupted = true;
                report.error = "apply stopped by the progress callback";
                journalWriter.Flush(report.error);
                return false;
            }
        }

        if (options.verifyTargetAfterApply) {
            std::vector<std::string> issues;
            if (!VerifyDirectoryStructure(
                        targetRoot,
                        package.targetManifest,
                        options.limits,
                        issues,
                        report.error)) {
                return false;
            }
            if (!issues.empty()) {
                std::ostringstream message;
                message << "target verification failed: " << issues.front();
                if (issues.size() > 1u) {
                    message << " (and " << (issues.size() - 1u) << " more)";
                }
                report.error = message.str();
                return false;
            }
        }

        if (!journalWriter.Append("complete", report.error)) {
            return false;
        }
        report.completedOperations = report.totalOperations;
        report.success = true;
        report.error.clear();
        return true;
    } catch (const std::exception &exception) {
        report.error = std::string("incremental patch apply failed: ") + exception.what();
        return false;
    } catch (...) {
        report.error = "incremental patch apply failed with an unknown error";
        return false;
    }
}

bool IncrementalUpdate::VerifyTargetDirectory(
        const std::string &patchPath,
        const std::string &targetDirectory,
        const IncrementalUpdateLimits &limits,
        std::vector<std::string> &issues,
        std::string &error) {
    issues.clear();
    try {
        ParsedPackage package;
        if (!ReadPackage(fs::path(patchPath), limits, package, error)) {
            return false;
        }
        return VerifyDirectoryManifest(
                fs::path(targetDirectory),
                package.targetManifest,
                limits,
                issues,
                error);
    } catch (const std::exception &exception) {
        error = std::string("incremental target verification failed: ") + exception.what();
        return false;
    } catch (...) {
        error = "incremental target verification failed with an unknown error";
        return false;
    }
}

} // namespace Assimp
