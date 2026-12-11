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
  contributors may be used to endorse or promote products derived from
  this software without specific prior written permission.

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

#include <assimp/HotReloadManager.h>

#include <assimp/DefaultIOSystem.h>
#include <assimp/Importer.hpp>
#include <assimp/scene.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace fs = std::filesystem;

namespace Assimp {

namespace {

// ---------------------------------------------------------------------------
uint32_t ClampU32(uint32_t value, uint32_t hardLimit) {
    if (value == 0) {
        return 1;
    }
    return std::min(value, hardLimit);
}

uint64_t ClampU64(uint64_t value, uint64_t hardLimit) {
    if (value == 0) {
        return 1;
    }
    return std::min(value, hardLimit);
}

std::string SafeAiString(const aiString &value) {
    const size_t length = strnlen(value.data, AI_MAXLEN);
    return std::string(value.data, length);
}

void SetError(std::string *error, const std::string &message) {
    if (error != nullptr) {
        *error = message;
    }
}

std::string DescribeFsError(const std::string &operation, const fs::path &path, const std::error_code &ec) {
    std::ostringstream stream;
    stream << operation << " '" << path.string() << "'";
    if (ec) {
        stream << ": " << ec.message();
    }
    return stream.str();
}

bool NormalizeLogicalPath(const std::string &input, uint32_t maxPathBytes, std::string &out, std::string *error) {
    if (input.empty()) {
        SetError(error, "logical path must not be empty");
        return false;
    }
    if (input.size() > maxPathBytes) {
        SetError(error, "logical path exceeds the configured byte budget");
        return false;
    }
    if (input.find('\0') != std::string::npos) {
        SetError(error, "logical path contains an embedded NUL byte");
        return false;
    }

    std::string candidate = input;
    std::replace(candidate.begin(), candidate.end(), '\\', '/');
    if (candidate.front() == '/') {
        SetError(error, "absolute logical paths are not allowed");
        return false;
    }
    if (candidate.size() >= 2 &&
            std::isalpha(static_cast<unsigned char>(candidate[0])) != 0 &&
            candidate[1] == ':') {
        SetError(error, "drive-qualified logical paths are not allowed");
        return false;
    }

    std::string normalized;
    size_t start = 0;
    while (start <= candidate.size()) {
        const size_t separator = candidate.find('/', start);
        const size_t end = separator == std::string::npos ? candidate.size() : separator;
        const std::string segment = candidate.substr(start, end - start);
        if (!segment.empty() && segment != ".") {
            if (segment == "..") {
                SetError(error, "logical path must not escape the snapshot root");
                return false;
            }
            if (!normalized.empty()) {
                normalized.push_back('/');
            }
            normalized.append(segment);
        }
        if (separator == std::string::npos) {
            break;
        }
        start = separator + 1;
    }

    if (normalized.empty()) {
        SetError(error, "logical path does not name a resource");
        return false;
    }
    if (normalized.size() > maxPathBytes) {
        SetError(error, "normalized logical path exceeds the configured byte budget");
        return false;
    }

    out = std::move(normalized);
    return true;
}

std::string UniqueToken() {
    static std::atomic<uint64_t> counter{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto threadHash = std::hash<std::thread::id>{}(std::this_thread::get_id());
    const uint64_t sequence = counter.fetch_add(1, std::memory_order_relaxed);
    return std::to_string(now) + "-" + std::to_string(threadHash) + "-" + std::to_string(sequence);
}

std::string SanitizeVersionTag(const std::string &tag) {
    std::string sanitized;
    sanitized.reserve(std::min<size_t>(tag.size(), 64));
    for (const char character : tag) {
        if (sanitized.size() >= 64) {
            break;
        }
        const unsigned char value = static_cast<unsigned char>(character);
        if (std::isalnum(value) != 0 || character == '-' || character == '_' || character == '.') {
            sanitized.push_back(character);
        } else {
            sanitized.push_back('_');
        }
    }
    if (sanitized.empty()) {
        sanitized = "update";
    }
    return sanitized;
}

bool IsRegularFile(const fs::path &path) {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(path, ec);
    return !ec && fs::is_regular_file(status);
}

bool LinkOrCopy(const fs::path &source, const fs::path &destination, std::string *error) {
    if (!IsRegularFile(source)) {
        SetError(error, DescribeFsError("source resource is not a regular file", source, {}));
        return false;
    }

    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        SetError(error, DescribeFsError("failed to create directory", destination.parent_path(), ec));
        return false;
    }

    fs::create_hard_link(source, destination, ec);
    if (!ec) {
        return true;
    }

    ec.clear();
    fs::copy_file(source, destination, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        SetError(error, DescribeFsError("failed to copy resource", source, ec));
        return false;
    }
    return true;
}

void CleanDirectory(const fs::path &directory) {
    std::error_code ec;
    if (!fs::is_directory(directory, ec)) {
        return;
    }
    for (fs::directory_iterator iterator(directory, ec), end; !ec && iterator != end; iterator.increment(ec)) {
        std::error_code removeError;
        fs::remove_all(iterator->path(), removeError);
    }
}

bool ScanResources(const fs::path &root,
        const HotReloadLimits &limits,
        std::unordered_map<std::string, std::string> &resources,
        std::string *error) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        SetError(error, DescribeFsError("baseline directory is not a directory", root, ec));
        return false;
    }

    fs::recursive_directory_iterator iterator(root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && iterator != end; iterator.increment(ec)) {
        const fs::path &path = iterator->path();
        std::error_code statusError;
        const fs::file_status status = fs::symlink_status(path, statusError);
        if (statusError) {
            SetError(error, DescribeFsError("failed to inspect baseline resource", path, statusError));
            return false;
        }
        if (fs::is_symlink(status)) {
            iterator.disable_recursion_pending();
            continue;
        }
        if (!fs::is_regular_file(status)) {
            continue;
        }

        std::error_code relativeError;
        const fs::path relative = fs::relative(path, root, relativeError);
        if (relativeError) {
            SetError(error, DescribeFsError("failed to compute baseline relative path", path, relativeError));
            return false;
        }

        std::string logicalPath;
        if (!NormalizeLogicalPath(relative.generic_string(), limits.maxPathBytes, logicalPath, error)) {
            return false;
        }
        if (resources.size() >= limits.maxResources) {
            SetError(error, "baseline contains more resources than the configured limit");
            return false;
        }
        resources.emplace(logicalPath, logicalPath);
    }

    if (ec) {
        SetError(error, DescribeFsError("failed to scan baseline directory", root, ec));
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
const char *HotReloadPhaseToString(HotReloadPhase phase) AI_NO_EXCEPT {
    switch (phase) {
    case HotReloadPhase::Idle:
        return "Idle";
    case HotReloadPhase::Staging:
        return "Staging";
    case HotReloadPhase::Ready:
        return "Ready";
    case HotReloadPhase::Committing:
        return "Committing";
    case HotReloadPhase::Active:
        return "Active";
    case HotReloadPhase::Failed:
        return "Failed";
    case HotReloadPhase::Aborted:
        return "Aborted";
    case HotReloadPhase::RolledBack:
        return "RolledBack";
    }
    return "Unknown";
}

namespace {

// ---------------------------------------------------------------------------
struct VersionStorage {
    explicit VersionStorage(std::string directory, bool deleteOnRelease) :
            root(std::move(directory)),
            ownsDirectory(deleteOnRelease) {
    }

    ~VersionStorage() {
        if (!ownsDirectory || root.empty()) {
            return;
        }
        std::error_code ec;
        fs::remove_all(fs::path(root), ec);
    }

    VersionStorage(const VersionStorage &) = delete;
    VersionStorage &operator=(const VersionStorage &) = delete;

    std::string root;
    bool ownsDirectory = false;
};

} // namespace

// ---------------------------------------------------------------------------
struct HotReloadSnapshot::Impl {
    struct ResourceEntry {
        std::string relativePath;
        std::string physicalPath;
    };

    uint64_t generation = 0;
    std::string versionTag;
    std::shared_ptr<VersionStorage> storage;
    std::unordered_map<std::string, ResourceEntry> resources;
    uint32_t maxPathBytes = 4096;
    uint32_t maxResources = 262144;
    uint64_t maxResourceBytes = 2ull * 1024ull * 1024ull * 1024ull;
};

// ---------------------------------------------------------------------------
HotReloadSnapshot::HotReloadSnapshot(std::shared_ptr<const Impl> impl) :
        mImpl(std::move(impl)) {
}

HotReloadSnapshot::~HotReloadSnapshot() = default;

uint64_t HotReloadSnapshot::GetGeneration() const AI_NO_EXCEPT {
    return mImpl != nullptr ? mImpl->generation : 0;
}

const std::string &HotReloadSnapshot::GetVersionTag() const AI_NO_EXCEPT {
    static const std::string empty;
    return mImpl != nullptr ? mImpl->versionTag : empty;
}

size_t HotReloadSnapshot::GetResourceCount() const AI_NO_EXCEPT {
    return mImpl != nullptr ? mImpl->resources.size() : 0;
}

bool HotReloadSnapshot::Exists(const std::string &logicalPath) const {
    if (mImpl == nullptr) {
        return false;
    }
    if (mImpl->resources.find(logicalPath) != mImpl->resources.end()) {
        return true;
    }
    std::string normalized;
    if (!NormalizeLogicalPath(logicalPath, mImpl->maxPathBytes, normalized, nullptr)) {
        return false;
    }
    return mImpl->resources.find(normalized) != mImpl->resources.end();
}

std::string HotReloadSnapshot::Resolve(const std::string &logicalPath) const {
    if (mImpl == nullptr || mImpl->storage == nullptr) {
        return std::string();
    }
    const auto exact = mImpl->resources.find(logicalPath);
    if (exact != mImpl->resources.end()) {
        return exact->second.physicalPath;
    }
    std::string normalized;
    if (!NormalizeLogicalPath(logicalPath, mImpl->maxPathBytes, normalized, nullptr)) {
        return std::string();
    }
    const auto iterator = mImpl->resources.find(normalized);
    if (iterator == mImpl->resources.end()) {
        return std::string();
    }
    return iterator->second.physicalPath;
}

bool HotReloadSnapshot::Read(const std::string &logicalPath, std::vector<uint8_t> &out) const {
    out.clear();
    const std::string resolved = Resolve(logicalPath);
    if (resolved.empty()) {
        return false;
    }

    std::ifstream input(resolved, std::ios::binary);
    if (!input) {
        return false;
    }
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size < 0) {
        return false;
    }
    if (static_cast<uint64_t>(size) > mImpl->maxResourceBytes) {
        return false;
    }
    input.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (!out.empty()) {
        input.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
    }
    return input.good() || input.eof();
}

bool HotReloadSnapshot::ReadText(const std::string &logicalPath, std::string &out) const {
    std::vector<uint8_t> bytes;
    if (!Read(logicalPath, bytes)) {
        out.clear();
        return false;
    }
    if (bytes.empty()) {
        out.clear();
    } else {
        out.assign(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }
    return true;
}

// ---------------------------------------------------------------------------
namespace {

class HotReloadIOSystem final : public IOSystem {
public:
    explicit HotReloadIOSystem(HotReloadSnapshotPtr snapshot) :
            mSnapshot(std::move(snapshot)) {
    }

    bool Exists(const char *pFile) const override {
        if (pFile == nullptr) {
            return false;
        }
        const std::string resolved = mSnapshot->Resolve(pFile);
        return !resolved.empty() && mDefault.Exists(resolved.c_str());
    }

    char getOsSeparator() const override {
        return mDefault.getOsSeparator();
    }

    IOStream *Open(const char *pFile, const char *pMode = "rb") override {
        if (pFile == nullptr || pMode == nullptr) {
            return nullptr;
        }
        const std::string mode(pMode);
        if (mode.find_first_of("wa+") != std::string::npos) {
            return nullptr;
        }
        const std::string resolved = mSnapshot->Resolve(pFile);
        if (resolved.empty()) {
            return nullptr;
        }
        return mDefault.Open(resolved.c_str(), pMode);
    }

    void Close(IOStream *pFile) override {
        mDefault.Close(pFile);
    }

    bool ComparePaths(const char *one, const char *second) const override {
        if (one == nullptr || second == nullptr) {
            return false;
        }
        const std::string first = mSnapshot->Resolve(one);
        const std::string secondPath = mSnapshot->Resolve(second);
        return !first.empty() && first == secondPath;
    }

    bool CreateDirectory(const std::string &) override {
        return false;
    }

    bool ChangeDirectory(const std::string &) override {
        return false;
    }

    bool DeleteFile(const std::string &) override {
        return false;
    }

private:
    HotReloadSnapshotPtr mSnapshot;
    DefaultIOSystem mDefault;
};

} // namespace

std::unique_ptr<IOSystem> HotReloadSnapshot::CreateIOSystem() const {
    return std::unique_ptr<IOSystem>(new HotReloadIOSystem(shared_from_this()));
}

std::string HotReloadSnapshot::ResolveMaterialTexture(const aiMaterial &material, aiTextureType type, unsigned int index) const {
    aiString texturePath;
    if (material.GetTexture(type, index, &texturePath) != AI_SUCCESS) {
        return std::string();
    }
    const std::string raw = SafeAiString(texturePath);
    if (raw.empty()) {
        return std::string();
    }
    if (raw.front() == '*') {
        return raw;
    }
    return Resolve(raw);
}

HotReloadReferenceReport HotReloadSnapshot::ValidateSceneReferences(const aiScene &scene) const {
    HotReloadReferenceReport report;
    if (mImpl == nullptr) {
        return report;
    }

    const size_t issueLimit = mImpl->maxResources;
    auto addIssue = [&report, issueLimit](HotReloadReferenceIssue issue) {
        if (report.issues.size() < issueLimit) {
            report.issues.push_back(std::move(issue));
        }
    };

    const uint32_t materialCount = std::min<uint32_t>(scene.mNumMaterials, mImpl->maxResources);
    for (uint32_t materialIndex = 0; materialIndex < materialCount; ++materialIndex) {
        const aiMaterial *material = scene.mMaterials != nullptr ? scene.mMaterials[materialIndex] : nullptr;
        if (material == nullptr) {
            continue;
        }
        for (int type = static_cast<int>(aiTextureType_NONE); type <= static_cast<int>(aiTextureType_UNKNOWN); ++type) {
            const aiTextureType textureType = static_cast<aiTextureType>(type);
            const unsigned int textureCount = std::min<unsigned int>(
                    material->GetTextureCount(textureType), mImpl->maxResources);
            for (unsigned int slot = 0; slot < textureCount; ++slot) {
                aiString texturePath;
                if (material->GetTexture(textureType, slot, &texturePath) != AI_SUCCESS) {
                    continue;
                }
                ++report.materialTextureReferences;
                const std::string raw = SafeAiString(texturePath);
                if (raw.empty() || raw.front() == '*') {
                    continue;
                }
                if (!Exists(raw)) {
                    ++report.missingMaterialTextures;
                    HotReloadReferenceIssue issue;
                    issue.kind = HotReloadReferenceKind::MaterialTexture;
                    issue.logicalPath = raw;
                    issue.materialIndex = materialIndex;
                    issue.textureType = textureType;
                    issue.textureSlot = slot;
                    issue.message = "material texture reference is missing from the snapshot: " + raw;
                    addIssue(std::move(issue));
                }
            }
        }
    }

    std::unordered_set<std::string> nodeNames;
    std::vector<const aiNode *> nodes;
    if (scene.mRootNode != nullptr) {
        nodes.push_back(scene.mRootNode);
    }
    while (!nodes.empty() && nodeNames.size() < mImpl->maxResources) {
        const aiNode *node = nodes.back();
        nodes.pop_back();
        if (node == nullptr) {
            continue;
        }
        nodeNames.insert(SafeAiString(node->mName));
        for (uint32_t childIndex = 0; childIndex < node->mNumChildren && node->mChildren != nullptr; ++childIndex) {
            if (node->mChildren[childIndex] != nullptr) {
                nodes.push_back(node->mChildren[childIndex]);
            }
        }
    }

    std::unordered_set<std::string> meshNames;
    if (scene.mMeshes != nullptr) {
        const uint32_t meshCount = std::min<uint32_t>(scene.mNumMeshes, mImpl->maxResources);
        for (uint32_t meshIndex = 0; meshIndex < meshCount && meshNames.size() < mImpl->maxResources; ++meshIndex) {
            if (scene.mMeshes[meshIndex] != nullptr) {
                meshNames.insert(SafeAiString(scene.mMeshes[meshIndex]->mName));
            }
        }
    }

    if (scene.mAnimations == nullptr) {
        return report;
    }
    const uint32_t animationCount = std::min<uint32_t>(scene.mNumAnimations, mImpl->maxResources);
    for (uint32_t animationIndex = 0; animationIndex < animationCount; ++animationIndex) {
        const aiAnimation *animation = scene.mAnimations[animationIndex];
        if (animation == nullptr) {
            continue;
        }
        const uint32_t channelCount = std::min<uint32_t>(animation->mNumChannels, mImpl->maxResources);
        for (uint32_t channelIndex = 0; channelIndex < channelCount && animation->mChannels != nullptr; ++channelIndex) {
            const aiNodeAnim *channel = animation->mChannels[channelIndex];
            if (channel == nullptr) {
                continue;
            }
            ++report.animationNodeReferences;
            const std::string target = SafeAiString(channel->mNodeName);
            if (nodeNames.find(target) == nodeNames.end()) {
                ++report.missingAnimationNodes;
                HotReloadReferenceIssue issue;
                issue.kind = HotReloadReferenceKind::AnimationNode;
                issue.logicalPath = target;
                issue.message = "animation channel targets a node outside the snapshot scene: " + target;
                addIssue(std::move(issue));
            }
        }
        const uint32_t meshChannelCount = std::min<uint32_t>(animation->mNumMeshChannels, mImpl->maxResources);
        for (uint32_t meshChannelIndex = 0; meshChannelIndex < meshChannelCount && animation->mMeshChannels != nullptr; ++meshChannelIndex) {
            const aiMeshAnim *meshChannel = animation->mMeshChannels[meshChannelIndex];
            if (meshChannel == nullptr) {
                continue;
            }
            ++report.animationMeshReferences;
            const std::string target = SafeAiString(meshChannel->mName);
            if (meshNames.find(target) == meshNames.end()) {
                ++report.missingAnimationMeshes;
                HotReloadReferenceIssue issue;
                issue.kind = HotReloadReferenceKind::AnimationMesh;
                issue.logicalPath = target;
                issue.message = "mesh animation targets a mesh outside the snapshot scene: " + target;
                addIssue(std::move(issue));
            }
        }
    }

    return report;
}

// ---------------------------------------------------------------------------
struct HotReloadState {
    HotReloadOptions options;
    HotReloadLimits limits;
    fs::path storageRoot;
    fs::path stagingRoot;
    fs::path versionsRoot;

    mutable std::mutex commitMutex;
    mutable std::shared_mutex activeMutex;
    HotReloadSnapshotPtr active;
    std::deque<HotReloadSnapshotPtr> history;

    std::atomic<bool> initialized{false};
    std::atomic<HotReloadPhase> phase{HotReloadPhase::Idle};
    std::atomic<uint64_t> committedUpdates{0};
    std::atomic<uint64_t> failedUpdates{0};
    std::atomic<uint64_t> rolledBackUpdates{0};

    mutable std::mutex errorMutex;
    std::string lastError;

    void SetLastError(const std::string &message) {
        std::lock_guard<std::mutex> lock(errorMutex);
        lastError = message;
    }

    std::string GetLastError() const {
        std::lock_guard<std::mutex> lock(errorMutex);
        return lastError;
    }

    HotReloadSnapshotPtr AcquireSnapshot() const {
        std::shared_lock<std::shared_mutex> lock(activeMutex);
        return active;
    }

    HotReloadSnapshotPtr MakeSnapshot(uint64_t generation,
            std::string versionTag,
            std::shared_ptr<VersionStorage> storage,
            std::unordered_map<std::string, std::string> resources) const {
        auto impl = std::make_shared<HotReloadSnapshot::Impl>();
        impl->generation = generation;
        impl->versionTag = std::move(versionTag);
        impl->storage = std::move(storage);
        impl->resources.reserve(resources.size());
        for (auto &resource : resources) {
            HotReloadSnapshot::Impl::ResourceEntry entry;
            entry.relativePath = resource.second;
            if (impl->storage != nullptr) {
                entry.physicalPath = impl->storage->root + "/" + resource.second;
            }
            impl->resources.emplace(resource.first, std::move(entry));
        }
        impl->maxPathBytes = limits.maxPathBytes;
        impl->maxResources = limits.maxResources;
        impl->maxResourceBytes = limits.maxStagedBytes;
        return HotReloadSnapshotPtr(new HotReloadSnapshot(std::move(impl)));
    }

    bool Initialize(std::string *error) {
        std::lock_guard<std::mutex> commitLock(commitMutex);
        if (initialized.load(std::memory_order_acquire)) {
            return true;
        }
        if (options.storageDirectory.empty()) {
            const std::string message = "hot reload storage directory must not be empty";
            SetLastError(message);
            SetError(error, message);
            return false;
        }

        limits.maxResources = ClampU32(options.limits.maxResources, HotReloadLimits::kHardMaxResources);
        limits.maxStagedBytes = ClampU64(options.limits.maxStagedBytes, HotReloadLimits::kHardMaxStagedBytes);
        limits.maxPathBytes = ClampU32(options.limits.maxPathBytes, HotReloadLimits::kHardMaxPathBytes);
        limits.rollbackDepth = std::min(options.limits.rollbackDepth, HotReloadLimits::kHardMaxRollbackDepth);

        std::error_code ec;
        storageRoot = fs::absolute(fs::path(options.storageDirectory), ec);
        if (ec) {
            const std::string message = DescribeFsError("failed to resolve storage directory", options.storageDirectory, ec);
            SetLastError(message);
            SetError(error, message);
            return false;
        }
        stagingRoot = storageRoot / "staging";
        versionsRoot = storageRoot / "versions";

        fs::create_directories(stagingRoot, ec);
        if (ec) {
            const std::string message = DescribeFsError("failed to create staging directory", stagingRoot, ec);
            SetLastError(message);
            SetError(error, message);
            return false;
        }
        ec.clear();
        fs::create_directories(versionsRoot, ec);
        if (ec) {
            const std::string message = DescribeFsError("failed to create version directory", versionsRoot, ec);
            SetLastError(message);
            SetError(error, message);
            return false;
        }

        if (options.cleanupOrphanedVersionsOnStart) {
            CleanDirectory(stagingRoot);
            CleanDirectory(versionsRoot);
        }

        std::shared_ptr<VersionStorage> storage;
        std::unordered_map<std::string, std::string> resources;
        if (!options.baselineDirectory.empty()) {
            ec.clear();
            const fs::path baselineRoot = fs::absolute(fs::path(options.baselineDirectory), ec);
            if (ec) {
                const std::string message = DescribeFsError("failed to resolve baseline directory", options.baselineDirectory, ec);
                SetLastError(message);
                SetError(error, message);
                return false;
            }
            if (!ScanResources(baselineRoot, limits, resources, error)) {
                SetLastError(error != nullptr ? *error : "failed to scan baseline directory");
                return false;
            }
            storage = std::make_shared<VersionStorage>(baselineRoot.string(), false);
        }

        active = MakeSnapshot(0, "baseline", std::move(storage), std::move(resources));
        phase.store(HotReloadPhase::Active, std::memory_order_release);
        initialized.store(true, std::memory_order_release);
        SetLastError(std::string());
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }

    HotReloadSnapshotPtr CommitStagedUpdate(const std::string &versionTag,
            const fs::path &stagingPath,
            const std::unordered_set<std::string> &stagedPaths,
            std::string *error) {
        std::lock_guard<std::mutex> commitLock(commitMutex);
        phase.store(HotReloadPhase::Committing, std::memory_order_release);

        auto fail = [this, error](const std::string &message) -> HotReloadSnapshotPtr {
            failedUpdates.fetch_add(1, std::memory_order_relaxed);
            phase.store(HotReloadPhase::Failed, std::memory_order_release);
            SetLastError(message);
            SetError(error, message);
            return HotReloadSnapshotPtr();
        };

        if (!initialized.load(std::memory_order_acquire)) {
            return fail("hot reload manager is not initialized");
        }

        const HotReloadSnapshotPtr previous = AcquireSnapshot();
        if (previous == nullptr) {
            return fail("no active snapshot is available");
        }

        const uint64_t generation = previous->GetGeneration() + 1;
        fs::path finalDirectory;
        std::error_code ec;
        for (int attempt = 0; attempt < 16; ++attempt) {
            const std::string directoryName = std::to_string(generation) + "-" +
                    SanitizeVersionTag(versionTag) + "-" + UniqueToken();
            fs::path candidate = versionsRoot / directoryName;
            if (!fs::exists(candidate, ec)) {
                finalDirectory = std::move(candidate);
                break;
            }
        }
        if (finalDirectory.empty()) {
            return fail("failed to reserve a unique version directory");
        }

        ec.clear();
        fs::rename(stagingPath, finalDirectory, ec);
        if (ec) {
            return fail(DescribeFsError("failed to freeze staged update", stagingPath, ec));
        }

        auto storage = std::make_shared<VersionStorage>(finalDirectory.string(), true);
        std::unordered_map<std::string, std::string> resources;
        resources.reserve(previous->mImpl->resources.size() + stagedPaths.size());

        for (const auto &entry : previous->mImpl->resources) {
            if (stagedPaths.find(entry.first) != stagedPaths.end()) {
                continue;
            }
            if (previous->mImpl->storage == nullptr) {
                storage.reset();
                fs::remove_all(finalDirectory, ec);
                return fail("previous snapshot has resources but no storage root");
            }
            const fs::path source(entry.second.physicalPath);
            const fs::path destination = finalDirectory / fs::path(entry.second.relativePath);
            if (!LinkOrCopy(source, destination, error)) {
                storage.reset();
                fs::remove_all(finalDirectory, ec);
                return fail(error != nullptr ? *error : "failed to carry forward an unchanged resource");
            }
            resources.emplace(entry.first, entry.second.relativePath);
        }

        for (const std::string &logicalPath : stagedPaths) {
            resources.emplace(logicalPath, logicalPath);
        }

        if (resources.size() > limits.maxResources) {
            storage.reset();
            fs::remove_all(finalDirectory, ec);
            return fail("snapshot contains more resources than the configured limit");
        }

        HotReloadSnapshotPtr candidate;
        try {
            candidate = MakeSnapshot(generation, versionTag, storage, std::move(resources));
        } catch (const std::exception &exception) {
            storage.reset();
            fs::remove_all(finalDirectory, ec);
            return fail(std::string("failed to build candidate snapshot: ") + exception.what());
        } catch (...) {
            storage.reset();
            fs::remove_all(finalDirectory, ec);
            return fail("failed to build candidate snapshot");
        }
        if (options.validator) {
            std::string validationError;
            bool accepted = false;
            try {
                accepted = options.validator(*candidate, validationError);
            } catch (const std::exception &exception) {
                validationError = exception.what();
            } catch (...) {
                validationError = "validator threw an unknown exception";
            }
            if (!accepted) {
                if (validationError.empty()) {
                    validationError = "candidate snapshot was rejected by the validator";
                }
                storage.reset();
                fs::remove_all(finalDirectory, ec);
                return fail(validationError);
            }
        }

        HotReloadSnapshotPtr evicted;
        {
            std::unique_lock<std::shared_mutex> activeLock(activeMutex);
            if (limits.rollbackDepth > 0) {
                history.push_back(previous);
                while (history.size() > limits.rollbackDepth) {
                    evicted = history.front();
                    history.pop_front();
                }
            }
            active = candidate;
        }
        evicted.reset();

        committedUpdates.fetch_add(1, std::memory_order_relaxed);
        phase.store(HotReloadPhase::Active, std::memory_order_release);
        SetLastError(std::string());
        if (error != nullptr) {
            error->clear();
        }
        return candidate;
    }

    bool Rollback(std::string *error) {
        std::lock_guard<std::mutex> commitLock(commitMutex);
        if (history.empty()) {
            const std::string message = "no previous snapshot is retained for rollback";
            SetLastError(message);
            SetError(error, message);
            return false;
        }

        HotReloadSnapshotPtr target = history.back();
        history.pop_back();
        HotReloadSnapshotPtr replaced;
        {
            std::unique_lock<std::shared_mutex> activeLock(activeMutex);
            replaced = std::move(active);
            active = std::move(target);
        }
        replaced.reset();
        rolledBackUpdates.fetch_add(1, std::memory_order_relaxed);
        phase.store(HotReloadPhase::Active, std::memory_order_release);
        SetLastError(std::string());
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }

    size_t DropRollbackHistory() {
        std::lock_guard<std::mutex> commitLock(commitMutex);
        const size_t removed = history.size();
        history.clear();
        return removed;
    }

    bool CanRollback() const {
        std::lock_guard<std::mutex> commitLock(commitMutex);
        return !history.empty();
    }

    uint64_t CountVersionDirectories() const {
        std::error_code ec;
        uint64_t count = 0;
        if (!fs::is_directory(versionsRoot, ec)) {
            return 0;
        }
        for (fs::directory_iterator iterator(versionsRoot, ec), end; !ec && iterator != end; iterator.increment(ec)) {
            std::error_code statusError;
            if (fs::is_directory(iterator->path(), statusError)) {
                ++count;
            }
        }
        return count;
    }
};

// ---------------------------------------------------------------------------
struct HotReloadTransaction::Impl {
    std::shared_ptr<HotReloadState> state;
    std::string versionTag;
    fs::path stagingPath;
    mutable std::mutex mutex;
    std::unordered_set<std::string> stagedPaths;
    uint64_t stagedBytes = 0;
    uint32_t stagedResources = 0;
    std::atomic<HotReloadPhase> phase{HotReloadPhase::Staging};
    bool finished = false;
};

// ---------------------------------------------------------------------------
HotReloadTransaction::HotReloadTransaction(std::unique_ptr<Impl> impl) :
        mImpl(std::move(impl)) {
}

HotReloadTransaction::~HotReloadTransaction() {
    Abort();
}

bool HotReloadTransaction::Stage(const std::string &logicalPath,
        const void *data,
        size_t size,
        std::string *error) {
    if (mImpl == nullptr) {
        SetError(error, "transaction is not initialized");
        return false;
    }
    if (data == nullptr && size != 0) {
        SetError(error, "resource data is null");
        return false;
    }

    std::string normalized;
    if (!NormalizeLogicalPath(logicalPath, mImpl->state->limits.maxPathBytes, normalized, error)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mImpl->mutex);
    if (mImpl->finished) {
        SetError(error, "transaction is already finished");
        return false;
    }
    if (mImpl->stagedPaths.find(normalized) != mImpl->stagedPaths.end()) {
        SetError(error, "logical resource was staged more than once: " + normalized);
        return false;
    }
    if (mImpl->stagedResources >= mImpl->state->limits.maxResources) {
        SetError(error, "staged resource count exceeds the configured limit");
        return false;
    }
    if (size > mImpl->state->limits.maxStagedBytes - mImpl->stagedBytes) {
        SetError(error, "staged byte budget would be exceeded");
        return false;
    }

    const fs::path destination = mImpl->stagingPath / fs::path(normalized);
    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        SetError(error, DescribeFsError("failed to create staging directory", destination.parent_path(), ec));
        return false;
    }

    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) {
        SetError(error, DescribeFsError("failed to open staged resource for writing", destination, {}));
        return false;
    }
    if (size != 0) {
        output.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
    }
    output.close();
    if (!output) {
        SetError(error, DescribeFsError("failed to write staged resource", destination, {}));
        return false;
    }

    mImpl->stagedPaths.insert(normalized);
    mImpl->stagedBytes += size;
    ++mImpl->stagedResources;
    mImpl->phase.store(HotReloadPhase::Ready, std::memory_order_release);
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

bool HotReloadTransaction::StageText(const std::string &logicalPath, const std::string &text, std::string *error) {
    return Stage(logicalPath, text.data(), text.size(), error);
}

bool HotReloadTransaction::StageFile(const std::string &logicalPath,
        const std::string &sourceFile,
        std::string *error) {
    if (mImpl == nullptr) {
        SetError(error, "transaction is not initialized");
        return false;
    }

    std::string normalized;
    if (!NormalizeLogicalPath(logicalPath, mImpl->state->limits.maxPathBytes, normalized, error)) {
        return false;
    }

    const fs::path source(sourceFile);
    if (!IsRegularFile(source)) {
        SetError(error, "source resource is not a regular file: " + sourceFile);
        return false;
    }
    std::error_code ec;
    const uintmax_t sourceSize = fs::file_size(source, ec);
    if (ec) {
        SetError(error, DescribeFsError("failed to read source resource size", source, ec));
        return false;
    }
    const uint64_t size = static_cast<uint64_t>(sourceSize);

    std::lock_guard<std::mutex> lock(mImpl->mutex);
    if (mImpl->finished) {
        SetError(error, "transaction is already finished");
        return false;
    }
    if (mImpl->stagedPaths.find(normalized) != mImpl->stagedPaths.end()) {
        SetError(error, "logical resource was staged more than once: " + normalized);
        return false;
    }
    if (mImpl->stagedResources >= mImpl->state->limits.maxResources) {
        SetError(error, "staged resource count exceeds the configured limit");
        return false;
    }
    if (size > mImpl->state->limits.maxStagedBytes - mImpl->stagedBytes) {
        SetError(error, "staged byte budget would be exceeded");
        return false;
    }

    const fs::path destination = mImpl->stagingPath / fs::path(normalized);
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        SetError(error, DescribeFsError("failed to create staging directory", destination.parent_path(), ec));
        return false;
    }
    fs::copy_file(source, destination, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        SetError(error, DescribeFsError("failed to stage source resource", source, ec));
        return false;
    }

    mImpl->stagedPaths.insert(normalized);
    mImpl->stagedBytes += size;
    ++mImpl->stagedResources;
    mImpl->phase.store(HotReloadPhase::Ready, std::memory_order_release);
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

bool HotReloadTransaction::StageDirectory(const std::string &sourceDirectory,
        const std::string &logicalPrefix,
        std::string *error) {
    if (mImpl == nullptr) {
        SetError(error, "transaction is not initialized");
        return false;
    }

    std::string normalizedPrefix;
    if (!logicalPrefix.empty() &&
            !NormalizeLogicalPath(logicalPrefix, mImpl->state->limits.maxPathBytes, normalizedPrefix, error)) {
        return false;
    }

    const fs::path sourceRoot(sourceDirectory);
    std::error_code ec;
    if (!fs::is_directory(sourceRoot, ec)) {
        SetError(error, DescribeFsError("update source is not a directory", sourceRoot, ec));
        return false;
    }

    fs::recursive_directory_iterator iterator(sourceRoot, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && iterator != end; iterator.increment(ec)) {
        const fs::path &path = iterator->path();
        std::error_code statusError;
        const fs::file_status status = fs::symlink_status(path, statusError);
        if (statusError) {
            SetError(error, DescribeFsError("failed to inspect update resource", path, statusError));
            return false;
        }
        if (fs::is_symlink(status)) {
            iterator.disable_recursion_pending();
            continue;
        }
        if (!fs::is_regular_file(status)) {
            continue;
        }

        std::error_code relativeError;
        const fs::path relative = fs::relative(path, sourceRoot, relativeError);
        if (relativeError) {
            SetError(error, DescribeFsError("failed to compute update relative path", path, relativeError));
            return false;
        }
        std::string logicalPath = relative.generic_string();
        if (!normalizedPrefix.empty()) {
            logicalPath = normalizedPrefix + "/" + logicalPath;
        }
        if (!StageFile(logicalPath, path.string(), error)) {
            return false;
        }
    }
    if (ec) {
        SetError(error, DescribeFsError("failed to scan update directory", sourceRoot, ec));
        return false;
    }
    return true;
}

bool HotReloadTransaction::Commit(std::string *error) {
    if (mImpl == nullptr) {
        SetError(error, "transaction is not initialized");
        return false;
    }

    std::unique_lock<std::mutex> lock(mImpl->mutex);
    if (mImpl->finished) {
        SetError(error, "transaction is already finished");
        return false;
    }

    mImpl->phase.store(HotReloadPhase::Committing, std::memory_order_release);
    std::string commitError;
    HotReloadSnapshotPtr snapshot;
    try {
        snapshot = mImpl->state->CommitStagedUpdate(
                mImpl->versionTag, mImpl->stagingPath, mImpl->stagedPaths, &commitError);
    } catch (const std::exception &exception) {
        commitError = std::string("commit failed with exception: ") + exception.what();
    } catch (...) {
        commitError = "commit failed with an unknown exception";
    }
    if (snapshot == nullptr) {
        mImpl->phase.store(HotReloadPhase::Failed, std::memory_order_release);
        mImpl->finished = true;
        std::error_code ec;
        fs::remove_all(mImpl->stagingPath, ec);
        SetError(error, commitError);
        return false;
    }

    mImpl->phase.store(HotReloadPhase::Active, std::memory_order_release);
    mImpl->finished = true;
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void HotReloadTransaction::Abort() AI_NO_EXCEPT {
    if (mImpl == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    if (mImpl->finished) {
        return;
    }
    mImpl->finished = true;
    mImpl->phase.store(HotReloadPhase::Aborted, std::memory_order_release);
    std::error_code ec;
    fs::remove_all(mImpl->stagingPath, ec);
}

HotReloadPhase HotReloadTransaction::GetPhase() const AI_NO_EXCEPT {
    return mImpl != nullptr ? mImpl->phase.load(std::memory_order_acquire) : HotReloadPhase::Idle;
}

uint64_t HotReloadTransaction::GetStagedBytes() const {
    if (mImpl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    return mImpl->stagedBytes;
}

uint32_t HotReloadTransaction::GetStagedResourceCount() const {
    if (mImpl == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    return mImpl->stagedResources;
}

std::string HotReloadTransaction::GetVersionTag() const {
    return mImpl != nullptr ? mImpl->versionTag : std::string();
}

// ---------------------------------------------------------------------------
struct HotReloadScene::Impl {
    HotReloadSnapshotPtr snapshot;
    std::unique_ptr<Importer> importer;
    const aiScene *scene = nullptr;
};

HotReloadScene::HotReloadScene(std::unique_ptr<Impl> impl) :
        mImpl(std::move(impl)) {
}

HotReloadScene::~HotReloadScene() = default;

const aiScene *HotReloadScene::GetScene() const AI_NO_EXCEPT {
    return mImpl != nullptr ? mImpl->scene : nullptr;
}

HotReloadSnapshotPtr HotReloadScene::GetSnapshot() const AI_NO_EXCEPT {
    return mImpl != nullptr ? mImpl->snapshot : HotReloadSnapshotPtr();
}

std::string HotReloadScene::ResolveMaterialTexture(const aiMaterial &material, aiTextureType type, unsigned int index) const {
    return mImpl != nullptr && mImpl->snapshot != nullptr
            ? mImpl->snapshot->ResolveMaterialTexture(material, type, index)
            : std::string();
}

// ---------------------------------------------------------------------------
struct HotReloadManager::Impl {
    std::shared_ptr<HotReloadState> state;
};

HotReloadManager::HotReloadManager(HotReloadOptions options) {
    mImpl = std::make_shared<Impl>();
    mImpl->state = std::make_shared<HotReloadState>();
    mImpl->state->options = std::move(options);
}

HotReloadManager::~HotReloadManager() = default;

bool HotReloadManager::Initialize(std::string *error) {
    return mImpl->state->Initialize(error);
}

bool HotReloadManager::IsInitialized() const AI_NO_EXCEPT {
    return mImpl != nullptr && mImpl->state->initialized.load(std::memory_order_acquire);
}

HotReloadSnapshotPtr HotReloadManager::AcquireSnapshot() const {
    return mImpl != nullptr ? mImpl->state->AcquireSnapshot() : HotReloadSnapshotPtr();
}

std::unique_ptr<HotReloadTransaction> HotReloadManager::BeginUpdate(const std::string &versionTag, std::string *error) {
    if (!IsInitialized()) {
        SetError(error, "hot reload manager is not initialized");
        return std::unique_ptr<HotReloadTransaction>();
    }

    std::error_code ec;
    fs::path stagingPath;
    for (int attempt = 0; attempt < 16; ++attempt) {
        fs::path candidate = mImpl->state->stagingRoot / ("update-" + UniqueToken());
        ec.clear();
        if (fs::create_directory(candidate, ec)) {
            stagingPath = std::move(candidate);
            break;
        }
    }
    if (stagingPath.empty()) {
        SetError(error, "failed to create an isolated staging directory");
        return std::unique_ptr<HotReloadTransaction>();
    }

    auto impl = std::make_unique<HotReloadTransaction::Impl>();
    impl->state = mImpl->state;
    impl->versionTag = versionTag;
    impl->stagingPath = std::move(stagingPath);
    mImpl->state->phase.store(HotReloadPhase::Staging, std::memory_order_release);
    if (error != nullptr) {
        error->clear();
    }
    return std::unique_ptr<HotReloadTransaction>(new HotReloadTransaction(std::move(impl)));
}

bool HotReloadManager::ApplyUpdateFromDirectory(const std::string &sourceDirectory,
        const std::string &versionTag,
        std::string *error) {
    std::unique_ptr<HotReloadTransaction> transaction = BeginUpdate(versionTag, error);
    if (transaction == nullptr) {
        mImpl->state->failedUpdates.fetch_add(1, std::memory_order_relaxed);
        mImpl->state->phase.store(HotReloadPhase::Failed, std::memory_order_release);
        return false;
    }
    if (!transaction->StageDirectory(sourceDirectory, std::string(), error)) {
        transaction->Abort();
        mImpl->state->failedUpdates.fetch_add(1, std::memory_order_relaxed);
        mImpl->state->phase.store(HotReloadPhase::Failed, std::memory_order_release);
        if (error != nullptr) {
            mImpl->state->SetLastError(*error);
        }
        return false;
    }
    return transaction->Commit(error);
}

bool HotReloadManager::Rollback(std::string *error) {
    return mImpl->state->Rollback(error);
}

size_t HotReloadManager::DropRollbackHistory() {
    return mImpl->state->DropRollbackHistory();
}

bool HotReloadManager::CanRollback() const {
    return mImpl != nullptr && mImpl->state->CanRollback();
}

std::unique_ptr<HotReloadScene> HotReloadManager::LoadScene(const std::string &logicalPath,
        unsigned int flags,
        std::string *error) {
    HotReloadSnapshotPtr snapshot = AcquireSnapshot();
    if (snapshot == nullptr) {
        SetError(error, "no active snapshot is available");
        return std::unique_ptr<HotReloadScene>();
    }
    if (!snapshot->Exists(logicalPath)) {
        SetError(error, "asset is not present in the active snapshot: " + logicalPath);
        return std::unique_ptr<HotReloadScene>();
    }

    auto importer = std::make_unique<Importer>();
    importer->SetIOHandler(snapshot->CreateIOSystem().release());
    const aiScene *scene = importer->ReadFile(logicalPath.c_str(), flags);
    if (scene == nullptr) {
        SetError(error, importer->GetErrorString());
        return std::unique_ptr<HotReloadScene>();
    }

    auto impl = std::make_unique<HotReloadScene::Impl>();
    impl->snapshot = std::move(snapshot);
    impl->importer = std::move(importer);
    impl->scene = scene;
    if (error != nullptr) {
        error->clear();
    }
    return std::unique_ptr<HotReloadScene>(new HotReloadScene(std::move(impl)));
}

HotReloadStatus HotReloadManager::GetStatus() const {
    HotReloadStatus status;
    if (mImpl == nullptr) {
        return status;
    }

    std::lock_guard<std::mutex> commitLock(mImpl->state->commitMutex);
    HotReloadSnapshotPtr snapshot;
    {
        std::shared_lock<std::shared_mutex> activeLock(mImpl->state->activeMutex);
        snapshot = mImpl->state->active;
    }
    if (snapshot != nullptr) {
        status.activeGeneration = snapshot->GetGeneration();
        status.activeVersionTag = snapshot->GetVersionTag();
    }
    status.phase = mImpl->state->phase.load(std::memory_order_acquire);
    status.committedUpdates = mImpl->state->committedUpdates.load(std::memory_order_relaxed);
    status.failedUpdates = mImpl->state->failedUpdates.load(std::memory_order_relaxed);
    status.rolledBackUpdates = mImpl->state->rolledBackUpdates.load(std::memory_order_relaxed);
    status.retainedSnapshots = static_cast<uint64_t>(mImpl->state->history.size()) + (snapshot != nullptr ? 1u : 0u);
    status.versionDirectories = mImpl->state->CountVersionDirectories();
    status.rollbackAvailable = !mImpl->state->history.empty();
    status.lastError = mImpl->state->GetLastError();
    return status;
}

uint64_t HotReloadManager::GetActiveGeneration() const {
    const HotReloadSnapshotPtr snapshot = AcquireSnapshot();
    return snapshot != nullptr ? snapshot->GetGeneration() : 0;
}

std::string HotReloadManager::GetActiveVersionTag() const {
    const HotReloadSnapshotPtr snapshot = AcquireSnapshot();
    return snapshot != nullptr ? snapshot->GetVersionTag() : std::string();
}

std::string HotReloadManager::GetStorageDirectory() const {
    return mImpl != nullptr ? mImpl->state->storageRoot.string() : std::string();
}

} // namespace Assimp
