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

#include <assimp/ConcurrentAssetImport.h>

#include <assimp/Importer.hpp>
#include <assimp/IOStream.hpp>
#include <assimp/postprocess.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace Assimp {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

std::uint64_t HashBytes(const void *data, std::size_t size, std::uint64_t hash) {
    const auto *bytes = static_cast<const unsigned char *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t HashBytes(const void *data, std::size_t size) {
    return HashBytes(data, size, kFnvOffset);
}

std::uint64_t HashString(const std::string &value, std::uint64_t hash = kFnvOffset) {
    return HashBytes(value.data(), value.size(), hash);
}

std::uint64_t HashU64(std::uint64_t value, std::uint64_t hash = kFnvOffset) {
    return HashBytes(&value, sizeof(value), hash);
}

std::uint64_t HashU32(std::uint32_t value, std::uint64_t hash = kFnvOffset) {
    return HashBytes(&value, sizeof(value), hash);
}

std::string FormatDigest(std::uint64_t digest) {
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llx",
            static_cast<unsigned long long>(digest));
    return std::string(buffer);
}

bool ParseDigest(const std::string &text, std::uint64_t &digest) {
    if (text.empty()) {
        return false;
    }
    char *end = nullptr;
    const auto value = std::strtoull(text.c_str(), &end, 16);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    digest = static_cast<std::uint64_t>(value);
    return true;
}

std::string DirectoryOf(const std::string &path) {
    const std::size_t pos = path.find_last_of("\\/");
    return pos == std::string::npos ? std::string() : path.substr(0, pos + 1);
}

std::string BasenameOf(const std::string &path) {
    const std::size_t pos = path.find_last_of("\\/");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

bool IsAbsolutePath(const std::string &path) {
    if (path.empty()) {
        return false;
    }
    if (path[0] == '/' || path[0] == '\\') {
        return true;
    }
    return path.size() > 2 && path[1] == ':';
}

std::string JoinPath(const std::string &left, const std::string &right) {
    if (left.empty()) {
        return right;
    }
    if (right.empty()) {
        return left;
    }
    if (left.back() == '/' || left.back() == '\\') {
        return left + right;
    }
    return left + "/" + right;
}

std::string SanitizeIdentifier(const std::string &value) {
    std::string result;
    result.reserve(value.size());
    for (const char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            result.push_back(c);
        } else {
            result.push_back('_');
        }
    }
    return result.empty() ? std::string("asset") : result;
}

std::string LowerExtension(const std::string &path) {
    std::size_t pos = path.find_last_of('.');
    if (pos == std::string::npos) {
        return std::string();
    }
    std::string extension = path.substr(pos + 1);
    const std::size_t query = extension.find_first_of("?#");
    if (query != std::string::npos) {
        extension.resize(query);
    }
    std::transform(extension.begin(), extension.end(), extension.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension;
}

std::string SanitizeExtension(const std::string &extension) {
    std::string result;
    result.reserve(extension.size());
    for (const char c : extension) {
        if (std::isalnum(static_cast<unsigned char>(c)) && result.size() < 8) {
            result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    return result.empty() ? std::string("bin") : result;
}

std::size_t SaturatingAdd(std::size_t a, std::size_t b) {
    if (b > std::numeric_limits<std::size_t>::max() - a) {
        return std::numeric_limits<std::size_t>::max();
    }
    return a + b;
}

std::size_t SaturatingMul(std::size_t a, std::size_t b) {
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a) {
        return std::numeric_limits<std::size_t>::max();
    }
    return a * b;
}

std::size_t EstimateNodeBytes(const aiNode *node) {
    if (node == nullptr) {
        return 0;
    }
    std::size_t total = sizeof(aiNode);
    total = SaturatingAdd(total, node->mName.length);
    total = SaturatingAdd(total, SaturatingMul(node->mNumMeshes, sizeof(unsigned int)));
    total = SaturatingAdd(total, SaturatingMul(node->mNumChildren, sizeof(aiNode *)));
    if (node->mMetaData != nullptr) {
        total = SaturatingAdd(total, sizeof(aiMetadata));
        total = SaturatingAdd(total, SaturatingMul(node->mMetaData->mNumProperties, sizeof(aiString)));
    }
    for (unsigned int i = 0; i < node->mNumChildren; ++i) {
        total = SaturatingAdd(total, EstimateNodeBytes(node->mChildren[i]));
    }
    return total;
}

std::size_t TextureDataBytes(const aiTexture *texture) {
    if (texture == nullptr || texture->pcData == nullptr) {
        return 0;
    }
    if (texture->mHeight == 0) {
        return texture->mWidth;
    }
    return SaturatingMul(SaturatingMul(texture->mWidth, texture->mHeight), sizeof(aiTexel));
}

std::size_t EstimateSceneBytes(const aiScene *scene) {
    if (scene == nullptr) {
        return 0;
    }

    std::size_t total = sizeof(aiScene);
    total = SaturatingAdd(total, EstimateNodeBytes(scene->mRootNode));
    total = SaturatingAdd(total, SaturatingMul(scene->mNumMeshes, sizeof(aiMesh *)));
    total = SaturatingAdd(total, SaturatingMul(scene->mNumMaterials, sizeof(aiMaterial *)));
    total = SaturatingAdd(total, SaturatingMul(scene->mNumTextures, sizeof(aiTexture *)));
    total = SaturatingAdd(total, SaturatingMul(scene->mNumAnimations, sizeof(aiAnimation *)));

    for (unsigned int i = 0; i < scene->mNumMeshes; ++i) {
        const aiMesh *mesh = scene->mMeshes[i];
        if (mesh == nullptr) {
            continue;
        }
        total = SaturatingAdd(total, sizeof(aiMesh));
        total = SaturatingAdd(total, mesh->mName.length);
        total = SaturatingAdd(total, SaturatingMul(mesh->mNumVertices, sizeof(aiVector3D) * 4u));
        total = SaturatingAdd(total, SaturatingMul(mesh->mNumVertices, sizeof(aiColor4D) * 2u));
        total = SaturatingAdd(total, SaturatingMul(mesh->mNumFaces, sizeof(aiFace)));
        for (unsigned int f = 0; f < mesh->mNumFaces; ++f) {
            total = SaturatingAdd(total, SaturatingMul(mesh->mFaces[f].mNumIndices, sizeof(unsigned int)));
        }
        total = SaturatingAdd(total, SaturatingMul(mesh->mNumBones, sizeof(aiBone)));
        for (unsigned int b = 0; b < mesh->mNumBones; ++b) {
            const aiBone *bone = mesh->mBones[b];
            if (bone != nullptr) {
                total = SaturatingAdd(total, bone->mName.length);
                total = SaturatingAdd(total, SaturatingMul(bone->mNumWeights, sizeof(aiVertexWeight)));
            }
        }
    }

    for (unsigned int i = 0; i < scene->mNumMaterials; ++i) {
        const aiMaterial *material = scene->mMaterials[i];
        if (material == nullptr) {
            continue;
        }
        total = SaturatingAdd(total, sizeof(aiMaterial));
        total = SaturatingAdd(total, SaturatingMul(material->mNumProperties, sizeof(aiMaterialProperty)));
        for (unsigned int p = 0; p < material->mNumProperties; ++p) {
            const aiMaterialProperty *property = material->mProperties[p];
            if (property != nullptr) {
                total = SaturatingAdd(total, property->mDataLength);
            }
        }
    }

    for (unsigned int i = 0; i < scene->mNumTextures; ++i) {
        total = SaturatingAdd(total, sizeof(aiTexture));
        total = SaturatingAdd(total, TextureDataBytes(scene->mTextures[i]));
    }

    for (unsigned int i = 0; i < scene->mNumAnimations; ++i) {
        const aiAnimation *animation = scene->mAnimations[i];
        if (animation == nullptr) {
            continue;
        }
        total = SaturatingAdd(total, sizeof(aiAnimation));
        total = SaturatingAdd(total, animation->mName.length);
        total = SaturatingAdd(total, SaturatingMul(animation->mNumChannels, sizeof(aiNodeAnim *)));
        total = SaturatingAdd(total, SaturatingMul(animation->mNumMorphMeshChannels, sizeof(aiMeshMorphAnim *)));
    }

    return total;
}

class MemoryLedger {
public:
    explicit MemoryLedger(std::size_t inFlightLimit, std::size_t retainedLimit) :
            mInFlightLimit(inFlightLimit),
            mRetainedLimit(retainedLimit) {
    }

    void Acquire(std::size_t reserve) {
        std::unique_lock<std::mutex> lock(mMutex);
        mCondition.wait(lock, [&]() {
            if (mInFlightLimit == 0) {
                return true;
            }
            return mInFlight + reserve <= mInFlightLimit || mInFlight == 0;
        });
        mInFlight += reserve;
        TouchLocked();
    }

    void ReplaceInFlight(std::size_t reserved, std::size_t actual) {
        std::lock_guard<std::mutex> lock(mMutex);
        mInFlight -= std::min(reserved, mInFlight);
        mInFlight += actual;
        if (mPeakInFlight < mInFlight) {
            mPeakInFlight = mInFlight;
        }
        TouchLocked();
        mCondition.notify_all();
    }

    void ReleaseInFlight(std::size_t bytes) {
        std::lock_guard<std::mutex> lock(mMutex);
        mInFlight -= std::min(bytes, mInFlight);
        TouchLocked();
        mCondition.notify_all();
    }

    bool TryRetain(std::size_t bytes, bool &retained) {
        std::lock_guard<std::mutex> lock(mMutex);
        if (bytes != 0 && mRetainedLimit == 0) {
            retained = false;
            return true;
        }
        if (bytes > mRetainedLimit - std::min(mRetained, mRetainedLimit)) {
            retained = false;
            return true;
        }
        mRetained += bytes;
        if (mPeakRetained < mRetained) {
            mPeakRetained = mRetained;
        }
        TouchLocked();
        retained = true;
        return true;
    }

    std::size_t PeakInFlight() const {
        std::lock_guard<std::mutex> lock(mMutex);
        return mPeakInFlight;
    }

    std::size_t PeakRetained() const {
        std::lock_guard<std::mutex> lock(mMutex);
        return mPeakRetained;
    }

    std::size_t PeakResident() const {
        std::lock_guard<std::mutex> lock(mMutex);
        return mPeakResident;
    }

    void ResetPeaks() {
        std::lock_guard<std::mutex> lock(mMutex);
        mPeakInFlight = mInFlight;
        mPeakRetained = mRetained;
        mPeakResident = SaturatingAdd(mInFlight, mRetained);
    }

private:
    void TouchLocked() {
        const std::size_t resident = SaturatingAdd(mInFlight, mRetained);
        if (mPeakResident < resident) {
            mPeakResident = resident;
        }
    }

    std::size_t mInFlightLimit;
    std::size_t mRetainedLimit;
    mutable std::mutex mMutex;
    std::condition_variable mCondition;
    std::size_t mInFlight = 0;
    std::size_t mRetained = 0;
    std::size_t mPeakInFlight = 0;
    std::size_t mPeakRetained = 0;
    std::size_t mPeakResident = 0;
};

enum class CheckpointState : int {
    Pending = 0,
    Running = 1,
    Succeeded = 2,
    Failed = 3
};

struct CheckpointRecord {
    std::string assetId;
    std::string requestKey;
    CheckpointState state = CheckpointState::Pending;
    unsigned int attempts = 0;
    std::uint64_t textureDigest = 0;
    std::size_t sceneBytes = 0;
    std::string error;
};

std::string EscapeField(const std::string &value) {
    std::string result;
    result.reserve(value.size());
    for (const char c : value) {
        switch (c) {
        case '\\': result += "\\\\"; break;
        case '\t': result += "\\t"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        default: result.push_back(c); break;
        }
    }
    return result;
}

std::string UnescapeField(const std::string &value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '\\' || i + 1 >= value.size()) {
            result.push_back(value[i]);
            continue;
        }
        switch (value[++i]) {
        case '\\': result.push_back('\\'); break;
        case 't': result.push_back('\t'); break;
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        default:
            result.push_back('\\');
            result.push_back(value[i]);
            break;
        }
    }
    return result;
}

class CheckpointStore {
public:
    explicit CheckpointStore(const std::string &directory) :
            mDirectory(directory) {
        if (mDirectory.empty()) {
            return;
        }

        std::error_code error;
        fs::create_directories(mDirectory, error);
        if (error) {
            mOpen = false;
            return;
        }

        mJournalPath = (fs::path(mDirectory) / "concurrent-import.journal").string();
        mJournal.open(mJournalPath, std::ios::out | std::ios::app | std::ios::binary);
        mOpen = mJournal.is_open();
    }

    bool IsEnabled() const {
        return !mDirectory.empty();
    }

    bool IsOpen() const {
        return mOpen;
    }

    std::map<std::string, CheckpointRecord> LoadLatest() const {
        std::map<std::string, CheckpointRecord> records;
        if (!IsEnabled()) {
            return records;
        }

        std::ifstream input(mJournalPath, std::ios::in | std::ios::binary);
        if (!input.is_open()) {
            return records;
        }

        std::string line;
        while (std::getline(input, line)) {
            if (line.empty()) {
                continue;
            }
            std::vector<std::string> fields;
            std::size_t start = 0;
            while (start <= line.size()) {
                const std::size_t end = line.find('\t', start);
                if (end == std::string::npos) {
                    fields.push_back(line.substr(start));
                    break;
                }
                fields.push_back(line.substr(start, end - start));
                start = end + 1;
            }
            if (fields.size() < 7) {
                continue;
            }

            CheckpointRecord record;
            record.assetId = UnescapeField(fields[0]);
            record.requestKey = UnescapeField(fields[1]);
            record.state = static_cast<CheckpointState>(std::atoi(fields[2].c_str()));
            record.attempts = static_cast<unsigned int>(std::strtoul(fields[3].c_str(), nullptr, 10));
            ParseDigest(fields[4], record.textureDigest);
            record.sceneBytes = static_cast<std::size_t>(std::strtoull(fields[5].c_str(), nullptr, 10));
            record.error = UnescapeField(fields[6]);
            records[record.assetId] = record;
        }
        return records;
    }

    bool Append(const CheckpointRecord &record) {
        if (!mOpen) {
            return false;
        }

        std::lock_guard<std::mutex> lock(mMutex);
        mJournal << EscapeField(record.assetId) << '\t'
                 << EscapeField(record.requestKey) << '\t'
                 << static_cast<int>(record.state) << '\t'
                 << record.attempts << '\t'
                 << FormatDigest(record.textureDigest) << '\t'
                 << record.sceneBytes << '\t'
                 << EscapeField(record.error) << '\n';
        mJournal.flush();
        return mJournal.good();
    }

private:
    std::string mDirectory;
    std::string mJournalPath;
    mutable std::mutex mMutex;
    std::ofstream mJournal;
    bool mOpen = false;
};

class ForwardingIOSystem final : public IOSystem {
public:
    explicit ForwardingIOSystem(std::shared_ptr<IOSystem> base) :
            mBase(std::move(base)),
            mInitialDepth(mBase == nullptr ? 0 : mBase->StackSize()) {
    }

    ~ForwardingIOSystem() override {
        if (mBase == nullptr) {
            return;
        }
        while (mBase->StackSize() > mInitialDepth) {
            mBase->PopDirectory();
        }
    }

    bool Exists(const char *path) const override {
        return mBase->Exists(path);
    }

    char getOsSeparator() const override {
        return mBase->getOsSeparator();
    }

    IOStream *Open(const char *path, const char *mode) override {
        return mBase->Open(path, mode);
    }

    void Close(IOStream *stream) override {
        mBase->Close(stream);
    }

    bool ComparePaths(const char *one, const char *two) const override {
        return mBase->ComparePaths(one, two);
    }

    bool PushDirectory(const std::string &path) override {
        return mBase->PushDirectory(path);
    }

    const std::string &CurrentDirectory() const override {
        return mBase->CurrentDirectory();
    }

    size_t StackSize() const override {
        return mBase->StackSize();
    }

    bool PopDirectory() override {
        return mBase->PopDirectory();
    }

    bool CreateDirectory(const std::string &path) override {
        return mBase->CreateDirectory(path);
    }

    bool ChangeDirectory(const std::string &path) override {
        return mBase->ChangeDirectory(path);
    }

    bool DeleteFile(const std::string &file) override {
        return mBase->DeleteFile(file);
    }

private:
    std::shared_ptr<IOSystem> mBase;
    std::size_t mInitialDepth;
};

std::string ResolveExternalPath(const std::string &reference,
        const std::string &sourcePath,
        IOSystem *io,
        std::string &resolved) {
    if (reference.empty()) {
        return std::string("empty texture reference");
    }

    std::vector<std::string> candidates;
    if (IsAbsolutePath(reference)) {
        candidates.push_back(reference);
    } else {
        const std::string directory = DirectoryOf(sourcePath);
        if (!directory.empty()) {
            candidates.push_back(JoinPath(directory, reference));
            candidates.push_back(JoinPath(directory, BasenameOf(reference)));
        }
        candidates.push_back(reference);
    }

    for (const std::string &candidate : candidates) {
        bool exists = false;
        if (io != nullptr) {
            exists = io->Exists(candidate.c_str());
        } else {
            std::error_code error;
            exists = fs::is_regular_file(candidate, error);
        }
        if (exists) {
            resolved = candidate;
            return std::string();
        }
    }

    return std::string("texture file not found: ") + reference;
}

bool HashStream(IOStream *stream, std::uint64_t &digest, std::size_t &size) {
    if (stream == nullptr) {
        return false;
    }
    stream->Seek(0, aiOrigin_SET);
    digest = kFnvOffset;
    size = 0;
    char buffer[64 * 1024];
    for (;;) {
        const std::size_t read = stream->Read(buffer, 1, sizeof(buffer));
        if (read == 0) {
            break;
        }
        digest = HashBytes(buffer, read, digest);
        size = SaturatingAdd(size, read);
    }
    return true;
}

bool HashExternalTexture(const std::string &path, IOSystem *io,
        std::uint64_t &digest, std::size_t &size) {
    if (io != nullptr) {
        IOStream *stream = io->Open(path.c_str(), "rb");
        if (stream == nullptr) {
            return false;
        }
        const bool ok = HashStream(stream, digest, size);
        io->Close(stream);
        return ok;
    }

    std::ifstream input(path, std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        return false;
    }
    digest = kFnvOffset;
    size = 0;
    char buffer[64 * 1024];
    while (input.good()) {
        input.read(buffer, sizeof(buffer));
        const std::streamsize read = input.gcount();
        if (read <= 0) {
            break;
        }
        digest = HashBytes(buffer, static_cast<std::size_t>(read), digest);
        size = SaturatingAdd(size, static_cast<std::size_t>(read));
    }
    return true;
}

bool WriteExternalTexture(const std::string &path, IOSystem *io,
        const std::string &outputPath) {
    if (io != nullptr) {
        IOStream *stream = io->Open(path.c_str(), "rb");
        if (stream == nullptr) {
            return false;
        }
        std::ofstream output(outputPath, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!output.is_open()) {
            io->Close(stream);
            return false;
        }
        char buffer[64 * 1024];
        for (;;) {
            const std::size_t read = stream->Read(buffer, 1, sizeof(buffer));
            if (read == 0) {
                break;
            }
            output.write(buffer, static_cast<std::streamsize>(read));
        }
        io->Close(stream);
        output.flush();
        return output.good();
    }

    std::ifstream input(path, std::ios::in | std::ios::binary);
    std::ofstream output(outputPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!input.is_open() || !output.is_open()) {
        return false;
    }
    output << input.rdbuf();
    output.flush();
    return output.good();
}

std::atomic<std::uint64_t> gTempFileCounter{0};

bool FinalizeAtomicWrite(const fs::path &temporary, const fs::path &finalPath) {
    std::error_code error;
    fs::rename(temporary, finalPath, error);
    if (!error) {
        return true;
    }

    error.clear();
    if (fs::is_regular_file(finalPath, error)) {
        fs::remove(temporary, error);
        return true;
    }
    fs::remove(temporary, error);
    return false;
}

std::string AtomicWriteTexture(const std::string &root,
        const std::string &assetId,
        std::uint64_t digest,
        const std::string &extension,
        const unsigned char *data,
        std::size_t size) {
    const fs::path directory = fs::path(root) / SanitizeIdentifier(assetId);
    std::error_code error;
    fs::create_directories(directory, error);
    if (error) {
        return std::string();
    }

    const std::string name = FormatDigest(digest) +
            (extension.empty() ? std::string() : "." + extension);
    const fs::path finalPath = directory / name;
    if (fs::is_regular_file(finalPath, error)) {
        return finalPath.string();
    }

    const std::uint64_t counter = gTempFileCounter.fetch_add(1, std::memory_order_relaxed);
    const fs::path temporary = directory /
            (".tmp-" + FormatDigest(digest) + "-" + std::to_string(counter));
    {
        std::ofstream output(temporary, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!output.is_open()) {
            return std::string();
        }
        output.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
        output.flush();
        if (!output.good()) {
            output.close();
            fs::remove(temporary, error);
            return std::string();
        }
    }

    if (!FinalizeAtomicWrite(temporary, finalPath)) {
        return std::string();
    }
    return finalPath.string();
}

bool CollectTextureBindings(const aiScene &scene,
        const std::string &sourcePath,
        IOSystem *io,
        bool extractTextures,
        const std::string &outputRoot,
        const std::string &assetId,
        std::vector<AssetTextureBinding> &bindings,
        std::size_t &textureBytes,
        std::string &error) {
    bindings.clear();
    textureBytes = 0;
    error.clear();

    for (unsigned int materialIndex = 0; materialIndex < scene.mNumMaterials; ++materialIndex) {
        const aiMaterial *material = scene.mMaterials[materialIndex];
        if (material == nullptr) {
            continue;
        }
        const aiString materialName = material->GetName();

        for (unsigned int typeValue = aiTextureType_DIFFUSE;
                typeValue <= AI_TEXTURE_TYPE_MAX; ++typeValue) {
            const aiTextureType type = static_cast<aiTextureType>(typeValue);
            const unsigned int count = material->GetTextureCount(type);
            for (unsigned int slot = 0; slot < count; ++slot) {
                aiString reference;
                if (material->GetTexture(type, slot, &reference) != AI_SUCCESS) {
                    continue;
                }

                AssetTextureBinding binding;
                binding.materialIndex = materialIndex;
                binding.materialName = std::string(materialName.C_Str());
                binding.type = type;
                binding.slot = slot;
                binding.reference = std::string(reference.C_Str());
                if (binding.reference.empty()) {
                    continue;
                }

                const aiTexture *embedded = nullptr;
                if (!binding.reference.empty() && binding.reference[0] == '*') {
                    embedded = scene.GetEmbeddedTexture(binding.reference.c_str());
                    binding.embeddedIndex = embedded == nullptr ? -1 : std::atoi(binding.reference.c_str() + 1);
                }

                if (embedded != nullptr) {
                    binding.byteSize = TextureDataBytes(embedded);
                    binding.contentDigest = HashBytes(embedded->pcData, binding.byteSize);
                    binding.valid = true;
                    if (extractTextures && !outputRoot.empty()) {
                        const std::string extension = SanitizeExtension(embedded->achFormatHint);
                        binding.exportedPath = AtomicWriteTexture(outputRoot, assetId,
                                binding.contentDigest, extension,
                                reinterpret_cast<const unsigned char *>(embedded->pcData),
                                binding.byteSize);
                        if (binding.exportedPath.empty()) {
                            binding.valid = false;
                            binding.error = "unable to write extracted embedded texture";
                        }
                    }
                } else if (embedded == nullptr && !binding.reference.empty() && binding.reference[0] == '*') {
                    binding.valid = false;
                    binding.error = "embedded texture index is out of range: " + binding.reference;
                } else {
                    const std::string resolveError = ResolveExternalPath(
                            binding.reference, sourcePath, io, binding.resolvedPath);
                    if (!resolveError.empty()) {
                        binding.valid = false;
                        binding.error = resolveError;
                    } else {
                        binding.valid = HashExternalTexture(binding.resolvedPath, io,
                                binding.contentDigest, binding.byteSize);
                        if (!binding.valid) {
                            binding.error = "unable to read texture: " + binding.resolvedPath;
                        } else if (extractTextures && !outputRoot.empty()) {
                            const std::string extension = SanitizeExtension(LowerExtension(binding.reference));
                            const std::string temporaryDir = (fs::path(outputRoot) /
                                    SanitizeIdentifier(assetId)).string();
                            std::error_code createError;
                            fs::create_directories(temporaryDir, createError);
                            if (createError) {
                                binding.valid = false;
                                binding.error = "unable to create texture output directory";
                            } else {
                                const fs::path finalPath = fs::path(temporaryDir) /
                                        (FormatDigest(binding.contentDigest) +
                                                (extension.empty() ? std::string() : "." + extension));
                                std::error_code existsError;
                                if (!fs::is_regular_file(finalPath, existsError)) {
                                    const std::uint64_t counter = gTempFileCounter.fetch_add(1,
                                            std::memory_order_relaxed);
                                    const fs::path temporary = fs::path(temporaryDir) /
                                            (".tmp-" + FormatDigest(binding.contentDigest) + "-" +
                                                    std::to_string(counter));
                                    const bool written = WriteExternalTexture(
                                            binding.resolvedPath, io, temporary.string());
                                    if (!written || !FinalizeAtomicWrite(temporary, finalPath)) {
                                        binding.valid = false;
                                        binding.error = "unable to write extracted external texture";
                                    }
                                }
                                if (binding.valid) {
                                    binding.exportedPath = finalPath.string();
                                }
                            }
                        }
                    }
                }

                if (binding.valid) {
                    textureBytes = SaturatingAdd(textureBytes, binding.byteSize);
                } else if (error.empty()) {
                    error = binding.error;
                }
                bindings.push_back(std::move(binding));
            }
        }
    }

    return error.empty();
}

std::string RequestKey(const ConcurrentAssetRequest &request,
        const ConcurrentAssetOptions &options) {
    std::uint64_t hash = HashString(request.path);
    hash = HashU32(request.postProcessFlags, hash);
    hash = HashString(request.expectedTextureDigest, hash);
    hash = HashU32(options.embedTextures ? 1u : 0u, hash);
    hash = HashU32(options.verifyTextureBindings ? 1u : 0u, hash);
    hash = HashU32(options.extractTextures ? 1u : 0u, hash);
    hash = HashU32(options.retainScenes ? 1u : 0u, hash);
    hash = HashString(options.textureOutputDirectory, hash);
    hash = HashU64(static_cast<std::uint64_t>(options.maxAssetBytes), hash);
    return FormatDigest(hash);
}

void ImportOneAsset(const ConcurrentAssetRequest &request,
        const ConcurrentAssetOptions &options,
        ConcurrentAssetResult &result) {
    const auto start = std::chrono::steady_clock::now();

    Importer importer;
    if (options.sharedIOSystem) {
        importer.SetIOHandler(new ForwardingIOSystem(options.sharedIOSystem));
    }

    unsigned int flags = request.postProcessFlags;
    if (options.embedTextures) {
        flags |= aiProcess_EmbedTextures;
    }

    const aiScene *scene = importer.ReadFile(request.path.c_str(), flags);
    if (scene == nullptr) {
        result.status = ConcurrentAssetStatus::Rejected;
        result.error = importer.GetErrorString();
        if (result.error.empty()) {
            result.error = "importer returned no scene";
        }
        const auto end = std::chrono::steady_clock::now();
        result.elapsedNanoseconds = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        return;
    }

    std::unique_ptr<aiScene> owned(importer.GetOrphanedScene());
    if (!owned) {
        result.status = ConcurrentAssetStatus::Rejected;
        result.error = "importer returned an orphaned null scene";
        const auto end = std::chrono::steady_clock::now();
        result.elapsedNanoseconds = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        return;
    }

    result.sceneBytes = EstimateSceneBytes(owned.get());
    if (options.maxAssetBytes != 0 && result.sceneBytes > options.maxAssetBytes) {
        result.status = ConcurrentAssetStatus::MemoryLimited;
        result.error = "scene exceeds maxAssetBytes";
        const auto end = std::chrono::steady_clock::now();
        result.elapsedNanoseconds = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
        return;
    }

    if (options.verifyTextureBindings) {
        std::string bindingError;
        CollectTextureBindings(*owned, request.path, importer.GetIOHandler(),
                options.extractTextures, options.textureOutputDirectory,
                result.assetId, result.textures, result.textureBytes, bindingError);
        if (!bindingError.empty()) {
            result.status = ConcurrentAssetStatus::Rejected;
            result.textureMismatch = true;
            result.error = bindingError;
            const auto end = std::chrono::steady_clock::now();
            result.elapsedNanoseconds = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
            return;
        }
        result.textureDigest = ConcurrentAssetImporter::ComputeTextureDigest(result.textures);
    }

    if (!request.expectedTextureDigest.empty()) {
        std::uint64_t expected = 0;
        if (!ParseDigest(request.expectedTextureDigest, expected) ||
                expected != result.textureDigest) {
            result.status = ConcurrentAssetStatus::Rejected;
            result.textureMismatch = true;
            result.error = "texture digest does not match the requested digest";
            const auto end = std::chrono::steady_clock::now();
            result.elapsedNanoseconds = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
            return;
        }
    }

    result.status = ConcurrentAssetStatus::Imported;
    const auto end = std::chrono::steady_clock::now();
    result.elapsedNanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
    result.scene = std::move(owned);
}

} // namespace

struct ConcurrentAssetImporter::Impl {
    explicit Impl(ConcurrentAssetOptions value) :
            options(std::move(value)),
            checkpoint(options.checkpointDirectory),
            ledger(options.maxInFlightBytes, options.maxRetainedBytes) {
        if (options.workerThreads == 0) {
            const unsigned int hardware = std::thread::hardware_concurrency();
            options.workerThreads = hardware == 0 ? 4u : hardware;
        }
        options.workerThreads = std::max(1u, std::min(options.workerThreads, 64u));
    }

    std::size_t ReserveBytes(const ConcurrentAssetRequest &request) const {
        std::size_t reserve = request.estimatedBytes;
        if (reserve == 0) {
            reserve = options.maxAssetBytes;
        }
        reserve = std::max<std::size_t>(1, reserve);
        if (options.maxAssetBytes != 0) {
            reserve = std::min(reserve, options.maxAssetBytes);
        }
        if (options.maxInFlightBytes != 0) {
            reserve = std::min(reserve, options.maxInFlightBytes);
        }
        return reserve;
    }

    ConcurrentAssetOptions options;
    CheckpointStore checkpoint;
    MemoryLedger ledger;
    std::atomic<bool> canceled{false};
    std::mutex runMutex;
};

ConcurrentAssetImporter::ConcurrentAssetImporter(ConcurrentAssetOptions options) :
        mImpl(new Impl(std::move(options))) {
}

ConcurrentAssetImporter::~ConcurrentAssetImporter() = default;

void ConcurrentAssetImporter::Cancel() {
    mImpl->canceled.store(true, std::memory_order_release);
}

bool ConcurrentAssetImporter::IsCanceled() const {
    return mImpl->canceled.load(std::memory_order_acquire);
}

const ConcurrentAssetOptions &ConcurrentAssetImporter::GetOptions() const {
    return mImpl->options;
}

std::string ConcurrentAssetImporter::FormatDigest(std::uint64_t digest) {
    return ::Assimp::FormatDigest(digest);
}

std::uint64_t ConcurrentAssetImporter::ComputeTextureDigest(
        const std::vector<AssetTextureBinding> &bindings) {
    std::vector<const AssetTextureBinding *> sorted;
    sorted.reserve(bindings.size());
    for (const AssetTextureBinding &binding : bindings) {
        sorted.push_back(&binding);
    }
    std::sort(sorted.begin(), sorted.end(),
            [](const AssetTextureBinding *a, const AssetTextureBinding *b) {
                if (a->materialIndex != b->materialIndex) {
                    return a->materialIndex < b->materialIndex;
                }
                if (a->type != b->type) {
                    return a->type < b->type;
                }
                if (a->slot != b->slot) {
                    return a->slot < b->slot;
                }
                return a->reference < b->reference;
            });

    std::uint64_t hash = HashString("assimp-texture-bindings-v1");
    for (const AssetTextureBinding *binding : sorted) {
        hash = HashU32(binding->materialIndex, hash);
        hash = HashString(binding->materialName, hash);
        hash = HashU32(static_cast<std::uint32_t>(binding->type), hash);
        hash = HashU32(binding->slot, hash);
        hash = HashString(binding->reference, hash);
        hash = HashString(binding->resolvedPath, hash);
        hash = HashU64(binding->contentDigest, hash);
        hash = HashU32(binding->valid ? 1u : 0u, hash);
    }
    return hash;
}

ConcurrentAssetReport ConcurrentAssetImporter::Run(
        const std::vector<ConcurrentAssetRequest> &requests) {
    std::lock_guard<std::mutex> runLock(mImpl->runMutex);
    const auto runStart = std::chrono::steady_clock::now();
    mImpl->canceled.store(false, std::memory_order_release);
    mImpl->ledger.ResetPeaks();

    ConcurrentAssetReport report;
    report.results.resize(requests.size());

    std::vector<std::string> requestKeys(requests.size());
    std::vector<char> finished(requests.size(), 0);
    std::vector<char> started(requests.size(), 0);
    std::unordered_set<std::string> seenIds;

    for (std::size_t i = 0; i < requests.size(); ++i) {
        const ConcurrentAssetRequest &request = requests[i];
        ConcurrentAssetResult &result = report.results[i];
        result.assetId = request.assetId.empty() ? request.path : request.assetId;
        result.path = request.path;
        if (request.path.empty() || result.assetId.empty() || !seenIds.insert(result.assetId).second) {
            result.status = ConcurrentAssetStatus::InvalidRequest;
            result.error = request.path.empty() ? "empty asset path" : "duplicate asset id";
            finished[i] = 1;
        } else {
            requestKeys[i] = RequestKey(request, mImpl->options);
        }
    }

    if (mImpl->options.extractTextures && mImpl->options.textureOutputDirectory.empty()) {
        for (std::size_t i = 0; i < requests.size(); ++i) {
            ConcurrentAssetResult &result = report.results[i];
            if (finished[i]) {
                ++report.invalidRequests;
                continue;
            }
            result.status = ConcurrentAssetStatus::InvalidRequest;
            result.error = "textureOutputDirectory is required when extractTextures is enabled";
            ++report.invalidRequests;
        }
        report.completed = true;
        const auto runEnd = std::chrono::steady_clock::now();
        report.elapsedNanoseconds = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(runEnd - runStart).count());
        return report;
    }

    std::map<std::string, CheckpointRecord> checkpointRecords;
    if (mImpl->checkpoint.IsEnabled()) {
        checkpointRecords = mImpl->checkpoint.LoadLatest();
        for (const auto &entry : checkpointRecords) {
            if (entry.second.state == CheckpointState::Running &&
                    seenIds.find(entry.first) != seenIds.end()) {
                report.recovered = SaturatingAdd(report.recovered, 1);
            }
        }
    }

    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (finished[i] || !mImpl->options.resume || checkpointRecords.empty()) {
            continue;
        }
        const auto it = checkpointRecords.find(report.results[i].assetId);
        if (it == checkpointRecords.end() || it->second.state != CheckpointState::Succeeded ||
                it->second.requestKey != requestKeys[i]) {
            continue;
        }
        if (!requests[i].expectedTextureDigest.empty()) {
            std::uint64_t expected = 0;
            if (!ParseDigest(requests[i].expectedTextureDigest, expected) ||
                    expected != it->second.textureDigest) {
                continue;
            }
        }
        ConcurrentAssetResult &result = report.results[i];
        result.status = ConcurrentAssetStatus::Skipped;
        result.resumed = true;
        result.attempts = it->second.attempts;
        result.textureDigest = it->second.textureDigest;
        result.sceneBytes = it->second.sceneBytes;
        finished[i] = 1;
        ++report.skipped;
        ++report.resumed;
    }

    std::vector<std::size_t> pending;
    pending.reserve(requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (!finished[i]) {
            pending.push_back(i);
        }
    }

    std::atomic<std::size_t> next{0};
    const unsigned int workerCount = static_cast<unsigned int>(
            std::min<std::size_t>(mImpl->options.workerThreads, pending.size()));

    auto worker = [&]() {
        for (;;) {
            if (mImpl->canceled.load(std::memory_order_acquire) ||
                    (mImpl->options.shouldCancel && mImpl->options.shouldCancel())) {
                mImpl->canceled.store(true, std::memory_order_release);
                break;
            }

            const std::size_t pendingIndex = next.fetch_add(1, std::memory_order_relaxed);
            if (pendingIndex >= pending.size()) {
                break;
            }
            const std::size_t requestIndex = pending[pendingIndex];
            const ConcurrentAssetRequest &request = requests[requestIndex];
            ConcurrentAssetResult &result = report.results[requestIndex];
            started[requestIndex] = 1;

            const std::size_t reserve = mImpl->ReserveBytes(request);
            mImpl->ledger.Acquire(reserve);

            unsigned int attempts = result.attempts + 1;
            const auto recordIt = checkpointRecords.find(result.assetId);
            if (recordIt != checkpointRecords.end()) {
                attempts = recordIt->second.attempts + 1;
            }
            result.attempts = attempts;

            CheckpointRecord running;
            running.assetId = result.assetId;
            running.requestKey = requestKeys[requestIndex];
            running.state = CheckpointState::Running;
            running.attempts = attempts;
            mImpl->checkpoint.Append(running);

            std::size_t actualBytes = result.sceneBytes;
            try {
                ImportOneAsset(request, mImpl->options, result);
            } catch (const std::exception &error) {
                result.status = ConcurrentAssetStatus::Rejected;
                result.error = error.what();
                result.scene.reset();
            } catch (...) {
                result.status = ConcurrentAssetStatus::Rejected;
                result.error = "unexpected exception while importing asset";
                result.scene.reset();
            }
            actualBytes = result.sceneBytes;
            mImpl->ledger.ReplaceInFlight(reserve, actualBytes);

            if (result.status == ConcurrentAssetStatus::Imported) {
                bool retained = false;
                if (mImpl->options.retainScenes) {
                    mImpl->ledger.TryRetain(actualBytes, retained);
                }
                if (retained && result.scene) {
                    result.sceneRetained = true;
                } else {
                    result.scene.reset();
                    result.sceneRetained = false;
                }
            }
            mImpl->ledger.ReleaseInFlight(actualBytes);

            CheckpointRecord terminal;
            terminal.assetId = result.assetId;
            terminal.requestKey = requestKeys[requestIndex];
            terminal.state = result.Succeeded() ? CheckpointState::Succeeded : CheckpointState::Failed;
            terminal.attempts = attempts;
            terminal.textureDigest = result.textureDigest;
            terminal.sceneBytes = result.sceneBytes;
            terminal.error = result.error;
            mImpl->checkpoint.Append(terminal);

            if (mImpl->options.onResult) {
                try {
                    mImpl->options.onResult(result);
                } catch (...) {
                    // A callback must never take down an import worker.
                }
            }
        }
    };

    if (workerCount > 0) {
        std::vector<std::thread> workers;
        workers.reserve(workerCount);
        for (unsigned int i = 0; i < workerCount; ++i) {
            workers.emplace_back(worker);
        }
        for (std::thread &thread : workers) {
            thread.join();
        }
    }

    const bool canceled = mImpl->canceled.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < requests.size(); ++i) {
        ConcurrentAssetResult &result = report.results[i];
        if (!finished[i] && !started[i]) {
            result.status = canceled ? ConcurrentAssetStatus::Canceled : ConcurrentAssetStatus::InvalidRequest;
            if (!canceled) {
                result.error = "request was not processed";
            }
        }
        switch (result.status) {
        case ConcurrentAssetStatus::Imported: ++report.imported; break;
        case ConcurrentAssetStatus::Skipped: break;
        case ConcurrentAssetStatus::Rejected: ++report.rejected; break;
        case ConcurrentAssetStatus::Canceled: ++report.canceledCount; break;
        case ConcurrentAssetStatus::MemoryLimited: ++report.memoryLimited; break;
        case ConcurrentAssetStatus::InvalidRequest: ++report.invalidRequests; break;
        }
        if (result.textureMismatch) {
            ++report.textureMismatches;
        }
    }

    report.peakInFlightBytes = mImpl->ledger.PeakInFlight();
    report.peakRetainedBytes = mImpl->ledger.PeakRetained();
    report.peakResidentBytes = mImpl->ledger.PeakResident();
    report.canceled = canceled;
    report.completed = !canceled;

    const auto runEnd = std::chrono::steady_clock::now();
    report.elapsedNanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(runEnd - runStart).count());
    const double seconds = static_cast<double>(report.elapsedNanoseconds) / 1e9;
    report.assetsPerSecond = seconds > 0.0
            ? static_cast<double>(requests.size()) / seconds
            : 0.0;
    return report;
}

ConcurrentAssetResult ConcurrentAssetImporter::ImportOne(
        const ConcurrentAssetRequest &request) {
    ConcurrentAssetReport report = Run(std::vector<ConcurrentAssetRequest>{request});
    if (report.results.empty()) {
        ConcurrentAssetResult result;
        result.assetId = request.assetId;
        result.path = request.path;
        result.status = ConcurrentAssetStatus::InvalidRequest;
        result.error = "no result produced";
        return result;
    }
    return std::move(report.results.front());
}

} // namespace Assimp
