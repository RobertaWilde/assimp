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

#include <assimp/SafeBatchImport.h>

#include <assimp/DefaultIOSystem.h>
#include <assimp/IOStream.hpp>
#include <assimp/IOSystem.hpp>
#include <assimp/Importer.hpp>
#include <assimp/ai_assert.h>
#include <assimp/postprocess.h>

#ifndef ASSIMP_BUILD_NO_EXPORT
#include <assimp/Exporter.hpp>
#include <assimp/cexport.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define ASSIMP_SAFE_BATCH_POSIX 1
#else
#define ASSIMP_SAFE_BATCH_POSIX 0
#endif

namespace Assimp {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxWorkerMessageBytes = 4u * 1024u * 1024u;
constexpr uint32_t kWorkerMagic = 0x53424931u; // "SBI1"
constexpr uint32_t kWorkerVersion = 1u;

bool componentEquals(const fs::path &left, const fs::path &right) {
#ifdef _WIN32
    const std::wstring lhs = left.native();
    const std::wstring rhs = right.native();
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        if (std::towlower(lhs[index]) != std::towlower(rhs[index])) {
            return false;
        }
    }
    return true;
#else
    return left == right;
#endif
}

bool pathIsWithin(const fs::path &root, const fs::path &candidate) {
    fs::path::const_iterator rootIt = root.begin();
    fs::path::const_iterator candidateIt = candidate.begin();
    for (; rootIt != root.end(); ++rootIt, ++candidateIt) {
        if (candidateIt == candidate.end() || !componentEquals(*rootIt, *candidateIt)) {
            return false;
        }
    }
    return true;
}

fs::path canonicalPath(const fs::path &path) {
    std::error_code error;
    fs::path canonical = fs::weakly_canonical(path, error);
    if (!error && !canonical.empty()) {
        return canonical;
    }
    return path.lexically_normal();
}

bool canonicalPathChecked(const fs::path &path, fs::path &canonical) {
    std::error_code error;
    canonical = fs::weakly_canonical(path, error);
    return !error && !canonical.empty();
}

bool readMode(const char *mode) {
    if (mode == nullptr) {
        return true;
    }
    return std::strchr(mode, 'r') != nullptr || (std::strchr(mode, 'w') == nullptr && std::strchr(mode, 'a') == nullptr);
}

std::size_t totalSceneBytes(const aiMemoryInfo &info) {
    return static_cast<std::size_t>(info.total);
}

std::size_t remainingBudget(std::size_t limit, std::size_t used) {
    if (limit == 0) {
        return std::numeric_limits<std::size_t>::max();
    }
    return limit > used ? limit - used : 0;
}

class SafeBatchIOSystem final : public IOSystem {
public:
    SafeBatchIOSystem(IOSystem *wrapped, fs::path root, bool enforceRoots,
            std::size_t maxFileBytes, std::size_t maxTotalBytes) :
            mWrapped(wrapped),
            mRoot(std::move(root)),
            mCurrentDirectory(mRoot),
            mMaxFileBytes(maxFileBytes),
            mMaxTotalBytes(maxTotalBytes),
            mEnforceRoots(enforceRoots),
            mAccessDenied(false),
            mLimitExceeded(false),
            mTotalBytes(0) {
        ai_assert(mWrapped != nullptr);
    }

    bool Exists(const char *pFile) const override {
        if (mWrapped == nullptr || pFile == nullptr) {
            return false;
        }
        std::string resolved;
        if (!resolve(pFile, resolved)) {
            return false;
        }
        return mWrapped->Exists(resolved.c_str());
    }

    char getOsSeparator() const override {
        return mWrapped->getOsSeparator();
    }

    IOStream *Open(const char *pFile, const char *pMode = "rb") override {
        if (mWrapped == nullptr || pFile == nullptr || pMode == nullptr) {
            return nullptr;
        }

        std::string resolved;
        if (!resolve(pFile, resolved)) {
            return nullptr;
        }

        IOStream *stream = mWrapped->Open(resolved.c_str(), pMode);
        if (stream == nullptr || !readMode(pMode)) {
            return stream;
        }

        const std::size_t fileSize = stream->FileSize();
        bool accept = true;
        if (mMaxFileBytes != 0 && fileSize > mMaxFileBytes) {
            mLimitExceeded = true;
            accept = false;
        }
        if (accept && mMaxTotalBytes != 0 && (fileSize > mMaxTotalBytes || mTotalBytes > mMaxTotalBytes - fileSize)) {
            mLimitExceeded = true;
            accept = false;
        }
        if (!accept) {
            mWrapped->Close(stream);
            return nullptr;
        }

        mTotalBytes += fileSize;
        return stream;
    }

    void Close(IOStream *pFile) override {
        mWrapped->Close(pFile);
    }

    bool ComparePaths(const char *one, const char *second) const override {
        if (one == nullptr || second == nullptr) {
            return false;
        }
        if (!mEnforceRoots) {
            return mWrapped->ComparePaths(one, second);
        }
        std::string first;
        std::string secondPath;
        if (!resolve(one, first) || !resolve(second, secondPath)) {
            return false;
        }
        return first == secondPath;
    }

    bool PushDirectory(const std::string &path) override {
        if (!mEnforceRoots) {
            return mWrapped->PushDirectory(path);
        }
        if (path.empty()) {
            return false;
        }
        std::string resolved;
        if (!resolve(path.c_str(), resolved)) {
            return false;
        }
        mDirectoryStack.push_back(mCurrentDirectory);
        mCurrentDirectory = fs::path(resolved);
        return true;
    }

    const std::string &CurrentDirectory() const override {
        if (!mEnforceRoots) {
            return mWrapped->CurrentDirectory();
        }
        mCurrentDirectoryText = mCurrentDirectory.string();
        return mCurrentDirectoryText;
    }

    std::size_t StackSize() const override {
        if (!mEnforceRoots) {
            return mWrapped->StackSize();
        }
        return mDirectoryStack.size();
    }

    bool PopDirectory() override {
        if (!mEnforceRoots) {
            return mWrapped->PopDirectory();
        }
        if (mDirectoryStack.empty()) {
            return false;
        }
        mCurrentDirectory = mDirectoryStack.back();
        mDirectoryStack.pop_back();
        return true;
    }

    bool CreateDirectory(const std::string &path) override {
        if (!mEnforceRoots) {
            return mWrapped->CreateDirectory(path);
        }
        std::string resolved;
        if (!resolve(path.c_str(), resolved)) {
            return false;
        }
        return mWrapped->CreateDirectory(resolved);
    }

    bool ChangeDirectory(const std::string &path) override {
        if (!mEnforceRoots) {
            return mWrapped->ChangeDirectory(path);
        }
        std::string resolved;
        if (!resolve(path.c_str(), resolved)) {
            return false;
        }
        mCurrentDirectory = fs::path(resolved);
        return true;
    }

    bool DeleteFile(const std::string &file) override {
        if (!mEnforceRoots) {
            return mWrapped->DeleteFile(file);
        }
        std::string resolved;
        if (!resolve(file.c_str(), resolved)) {
            return false;
        }
        return mWrapped->DeleteFile(resolved);
    }

    bool AccessDenied() const {
        return mAccessDenied;
    }

    bool LimitExceeded() const {
        return mLimitExceeded;
    }

    std::size_t TotalBytesRead() const {
        return mTotalBytes;
    }

private:
    bool resolve(const char *input, std::string &resolved) const {
        if (input == nullptr) {
            return false;
        }
        if (!mEnforceRoots) {
            resolved = input;
            return true;
        }

        fs::path path(input);
        if (path.is_relative()) {
            path = mCurrentDirectory / path;
        }
        if (!canonicalPathChecked(path, path)) {
            mAccessDenied = true;
            return false;
        }
        if (!pathIsWithin(mRoot, path)) {
            mAccessDenied = true;
            return false;
        }
        resolved = path.string();
        return true;
    }

    IOSystem *mWrapped;
    fs::path mRoot;
    fs::path mCurrentDirectory;
    std::vector<fs::path> mDirectoryStack;
    std::size_t mMaxFileBytes;
    std::size_t mMaxTotalBytes;
    bool mEnforceRoots;
    mutable bool mAccessDenied;
    mutable bool mLimitExceeded;
    mutable std::string mCurrentDirectoryText;
    std::size_t mTotalBytes;
};

struct WorkerJob {
    std::string playerId;
    std::string inputPath;
    unsigned int postProcessFlags = 0;
};

struct WorkerResponse {
    BatchImportStatus status = BatchImportStatus::Crashed;
    std::string error;
    std::vector<uint8_t> serializedScene;
    std::size_t inputBytes = 0;
    std::size_t sceneMemoryBytes = 0;
    std::size_t peakWorkerMemoryBytes = 0;
    int exitCode = 0;
    int signal = 0;
    bool processIsolated = false;
};

struct WorkerHeader {
    uint32_t magic = kWorkerMagic;
    uint32_t version = kWorkerVersion;
    uint32_t status = static_cast<uint32_t>(BatchImportStatus::Crashed);
    uint32_t reserved = 0;
    uint64_t sceneMemoryBytes = 0;
    uint64_t serializedBytes = 0;
    uint64_t messageBytes = 0;
    uint64_t inputBytes = 0;
};

struct ImportedScene {
    BatchImportStatus status = BatchImportStatus::Rejected;
    std::string error;
    std::unique_ptr<aiScene> scene;
    std::size_t sceneMemoryBytes = 0;
    std::size_t inputBytes = 0;
    bool accessDenied = false;
    bool limitExceeded = false;
};

ImportedScene importScene(IOSystem *baseIO, const WorkerJob &job, const BatchImportOptions &options,
        const fs::path &root) {
    ImportedScene imported;
    std::unique_ptr<SafeBatchIOSystem> batchIO(new SafeBatchIOSystem(baseIO, root,
            options.enforcePlayerRoots, options.maxInputFileBytes, options.maxTotalInputBytesPerAsset));
    SafeBatchIOSystem *io = batchIO.get();

    Importer importer;
    importer.SetIOHandler(batchIO.release());

    unsigned int flags = job.postProcessFlags;
    if (options.validateScenes) {
        flags |= aiProcess_ValidateDataStructure;
    }

    const aiScene *scene = nullptr;
    try {
        scene = importer.ReadFile(job.inputPath.c_str(), flags);
    } catch (const std::bad_alloc &) {
        imported.status = BatchImportStatus::MemoryLimitExceeded;
        imported.error = "worker import exceeded its memory budget";
    } catch (const std::exception &error) {
        imported.status = BatchImportStatus::Rejected;
        imported.error = error.what();
    } catch (...) {
        imported.status = BatchImportStatus::Rejected;
        imported.error = "unknown error while importing asset";
    }

    imported.inputBytes = io->TotalBytesRead();
    imported.accessDenied = io->AccessDenied();
    imported.limitExceeded = io->LimitExceeded();

    if (imported.status == BatchImportStatus::MemoryLimitExceeded) {
        return imported;
    }

    if (scene == nullptr) {
        const std::exception_ptr exception = importer.GetException();
        if (exception) {
            try {
                std::rethrow_exception(exception);
            } catch (const std::bad_alloc &) {
                imported.status = BatchImportStatus::MemoryLimitExceeded;
                imported.error = "worker import exceeded its memory budget";
            } catch (const std::exception &error) {
                imported.status = BatchImportStatus::Rejected;
                imported.error = error.what();
            } catch (...) {
                imported.status = BatchImportStatus::Rejected;
                imported.error = "unknown error while importing asset";
            }
        } else {
            imported.status = BatchImportStatus::Rejected;
            imported.error = importer.GetErrorString();
            if (imported.error.empty()) {
                imported.error = "asset was rejected by the importer";
            }
        }

        if (imported.limitExceeded) {
            imported.status = BatchImportStatus::MemoryLimitExceeded;
            imported.error = "input dependency exceeded the per-asset file budget";
        } else if (imported.accessDenied) {
            imported.error += " (attempted to read outside the player root)";
        }
        return imported;
    }

    aiMemoryInfo memory;
    importer.GetMemoryRequirements(memory);
    imported.sceneMemoryBytes = totalSceneBytes(memory);
    imported.scene.reset(importer.GetOrphanedScene());
    imported.status = imported.scene ? BatchImportStatus::Imported : BatchImportStatus::Crashed;
    if (!imported.scene) {
        imported.error = "importer returned a null scene";
    }
    return imported;
}

#ifndef ASSIMP_BUILD_NO_EXPORT
bool serializeScene(const aiScene *scene, std::size_t maxBytes, std::vector<uint8_t> &output, std::string &error,
        BatchImportStatus &status) {
    Exporter exporter;
    const aiExportDataBlob *blob = exporter.ExportToBlob(scene, "assbin");
    if (blob == nullptr || blob->data == nullptr || blob->size == 0) {
        status = BatchImportStatus::Rejected;
        error = "worker could not serialize the imported scene";
        return false;
    }
    if (maxBytes != 0 && blob->size > maxBytes) {
        status = BatchImportStatus::MemoryLimitExceeded;
        error = "serialized scene exceeded the handoff budget";
        return false;
    }

    output.resize(blob->size);
    std::memcpy(output.data(), blob->data, blob->size);
    return true;
}
#endif

#if ASSIMP_SAFE_BATCH_POSIX

bool writeAll(int fd, const void *data, std::size_t size) {
    const uint8_t *bytes = static_cast<const uint8_t *>(data);
    std::size_t written = 0;
    while (written < size) {
        const ssize_t result = ::write(fd, bytes + written, size - written);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (result == 0) {
            return false;
        }
        written += static_cast<std::size_t>(result);
    }
    return true;
}

std::size_t currentVirtualMemoryBytes() {
#if defined(__linux__)
    FILE *statusFile = std::fopen("/proc/self/status", "r");
    if (statusFile == nullptr) {
        return 0;
    }
    char line[256];
    std::size_t result = 0;
    while (std::fgets(line, sizeof(line), statusFile) != nullptr) {
        if (std::strncmp(line, "VmSize:", 7) == 0) {
            unsigned long long kilobytes = 0;
            if (std::sscanf(line + 7, "%llu", &kilobytes) == 1) {
                result = static_cast<std::size_t>(kilobytes) * 1024u;
            }
            break;
        }
    }
    std::fclose(statusFile);
    return result;
#else
    return 0;
#endif
}

bool applyWorkerLimits(const BatchImportOptions &options, std::string &error) {
    if (options.maxImportGrowthBytesPerAsset != 0) {
        struct rlimit currentLimit {};
        if (::getrlimit(RLIMIT_AS, &currentLimit) != 0) {
            error = "could not read address-space limit";
            return false;
        }

        const std::size_t currentBytes = currentVirtualMemoryBytes();
        std::size_t targetBytes = options.maxImportGrowthBytesPerAsset;
        if (currentBytes != 0 && currentBytes <= std::numeric_limits<std::size_t>::max() - options.maxImportGrowthBytesPerAsset) {
            targetBytes = currentBytes + options.maxImportGrowthBytesPerAsset;
        } else if (currentBytes != 0) {
            targetBytes = std::numeric_limits<std::size_t>::max();
        }

        struct rlimit limit {};
        limit.rlim_cur = static_cast<rlim_t>(targetBytes);
        limit.rlim_max = static_cast<rlim_t>(targetBytes);
        if (currentLimit.rlim_cur != RLIM_INFINITY && currentLimit.rlim_cur < limit.rlim_cur) {
            limit = currentLimit;
        }
        if (::setrlimit(RLIMIT_AS, &limit) != 0) {
            error = "could not enforce address-space limit";
            return false;
        }
    }

    if (options.timeoutMilliseconds != 0) {
        const unsigned long long seconds = (static_cast<unsigned long long>(options.timeoutMilliseconds) + 999u) / 1000u;
        struct rlimit limit {};
        limit.rlim_cur = static_cast<rlim_t>(std::max<unsigned long long>(seconds, 1u));
        limit.rlim_max = limit.rlim_cur;
        ::setrlimit(RLIMIT_CPU, &limit);
    }

    if (options.maxSerializedSceneBytes != 0) {
        struct rlimit limit {};
        const std::size_t limitBytes = options.maxSerializedSceneBytes > std::numeric_limits<std::size_t>::max() - (16u * 1024u * 1024u)
                ? std::numeric_limits<std::size_t>::max()
                : options.maxSerializedSceneBytes + (16u * 1024u * 1024u);
        limit.rlim_cur = static_cast<rlim_t>(limitBytes);
        limit.rlim_max = static_cast<rlim_t>(limitBytes);
        ::setrlimit(RLIMIT_FSIZE, &limit);
    }

    struct rlimit coreLimit {};
    coreLimit.rlim_cur = 0;
    coreLimit.rlim_max = 0;
    ::setrlimit(RLIMIT_CORE, &coreLimit);
    return true;
}

void writeWorkerResponse(int fd, WorkerResponse &response) {
    WorkerHeader header;
    header.status = static_cast<uint32_t>(response.status);
    header.sceneMemoryBytes = response.sceneMemoryBytes;
    header.serializedBytes = response.serializedScene.size();
    header.messageBytes = response.error.size();
    header.inputBytes = response.inputBytes;

    if (!writeAll(fd, &header, sizeof(header))) {
        _exit(2);
    }
    if (!response.error.empty() && !writeAll(fd, response.error.data(), response.error.size())) {
        _exit(2);
    }
    if (!response.serializedScene.empty() &&
            !writeAll(fd, response.serializedScene.data(), response.serializedScene.size())) {
        _exit(2);
    }
}

int runWorker(int resultFd, IOSystem *baseIO, const WorkerJob &job, const BatchImportOptions &options,
        const fs::path &root) {
    std::string limitError;
    if (!applyWorkerLimits(options, limitError)) {
        WorkerResponse response;
        response.status = BatchImportStatus::IsolationUnavailable;
        response.error = limitError;
        writeWorkerResponse(resultFd, response);
        _exit(0);
    }

    WorkerResponse response;
    try {
        ImportedScene imported = importScene(baseIO, job, options, root);
        response.status = imported.status;
        response.error = imported.error;
        response.inputBytes = imported.inputBytes;
        response.sceneMemoryBytes = imported.sceneMemoryBytes;

        if (imported.status == BatchImportStatus::Imported && imported.scene) {
#ifndef ASSIMP_BUILD_NO_EXPORT
            BatchImportStatus serializeStatus = BatchImportStatus::Rejected;
            if (!serializeScene(imported.scene.get(), options.maxSerializedSceneBytes,
                        response.serializedScene, response.error, serializeStatus)) {
                response.status = serializeStatus;
            }
#else
            response.status = BatchImportStatus::IsolationUnavailable;
            response.error = "process isolation requires the assbin exporter";
#endif
        }
    } catch (const std::bad_alloc &) {
        response.status = BatchImportStatus::MemoryLimitExceeded;
        response.error = "worker exceeded its memory budget";
    } catch (const std::exception &error) {
        response.status = BatchImportStatus::Crashed;
        response.error = error.what();
    } catch (...) {
        response.status = BatchImportStatus::Crashed;
        response.error = "unknown worker failure";
    }

    writeWorkerResponse(resultFd, response);
    _exit(0);
}

bool readAll(int fd, void *data, std::size_t size) {
    uint8_t *bytes = static_cast<uint8_t *>(data);
    std::size_t readBytes = 0;
    while (readBytes < size) {
        const ssize_t result = ::read(fd, bytes + readBytes, size - readBytes);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (result == 0) {
            return false;
        }
        readBytes += static_cast<std::size_t>(result);
    }
    return true;
}

bool readWorkerResponse(int fd, const BatchImportOptions &options, WorkerResponse &response) {
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        return false;
    }

    WorkerHeader header;
    if (!readAll(fd, &header, sizeof(header))) {
        return false;
    }
    if (header.magic != kWorkerMagic || header.version != kWorkerVersion) {
        return false;
    }
    if (header.messageBytes > kMaxWorkerMessageBytes ||
            header.serializedBytes > static_cast<uint64_t>(std::numeric_limits<std::size_t>::max()) ||
            (options.maxSerializedSceneBytes != 0 && header.serializedBytes > options.maxSerializedSceneBytes)) {
        response.status = BatchImportStatus::MemoryLimitExceeded;
        response.error = "worker result exceeded the configured handoff budget";
        return true;
    }

    if (header.status > static_cast<uint32_t>(BatchImportStatus::IsolationUnavailable)) {
        response.status = BatchImportStatus::Crashed;
        response.error = "worker returned an invalid result status";
        return true;
    }
    response.status = static_cast<BatchImportStatus>(header.status);
    response.sceneMemoryBytes = static_cast<std::size_t>(header.sceneMemoryBytes);
    response.inputBytes = static_cast<std::size_t>(header.inputBytes);
    response.error.resize(static_cast<std::size_t>(header.messageBytes));
    if (!response.error.empty() && !readAll(fd, response.error.data(), response.error.size())) {
        return false;
    }
    response.serializedScene.resize(static_cast<std::size_t>(header.serializedBytes));
    if (!response.serializedScene.empty() &&
            !readAll(fd, response.serializedScene.data(), response.serializedScene.size())) {
        return false;
    }
    return true;
}

WorkerResponse runWorkerProcess(IOSystem *baseIO, const WorkerJob &job, const BatchImportOptions &options,
        const fs::path &root) {
    WorkerResponse response;

    char templateName[] = "/tmp/assimp-safe-batch-XXXXXX";
    const int resultFd = ::mkstemp(templateName);
    if (resultFd < 0) {
        response.status = BatchImportStatus::IsolationUnavailable;
        response.error = "could not create an isolated result buffer";
        return response;
    }
    ::unlink(templateName);
    ::fchmod(resultFd, S_IRUSR | S_IWUSR);

    const pid_t child = ::fork();
    if (child < 0) {
        ::close(resultFd);
        response.status = BatchImportStatus::IsolationUnavailable;
        response.error = "could not start an isolated import worker";
        return response;
    }
    if (child == 0) {
        runWorker(resultFd, baseIO, job, options, root);
        _exit(0);
    }
    response.processIsolated = true;

    int status = 0;
    struct rusage usage {};
    bool timedOut = false;
    bool reaped = false;
    const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(options.timeoutMilliseconds == 0 ? 1u : options.timeoutMilliseconds);

    for (;;) {
        const pid_t result = ::wait4(child, &status, WNOHANG, &usage);
        if (result == child) {
            reaped = true;
            break;
        }
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (options.timeoutMilliseconds != 0 && std::chrono::steady_clock::now() >= deadline) {
            timedOut = true;
            ::kill(child, SIGKILL);
            ::wait4(child, &status, 0, &usage);
            reaped = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    if (usage.ru_maxrss > 0) {
#if defined(__APPLE__)
        response.peakWorkerMemoryBytes = static_cast<std::size_t>(usage.ru_maxrss);
#else
        response.peakWorkerMemoryBytes = static_cast<std::size_t>(usage.ru_maxrss) * 1024u;
#endif
    }

    if (timedOut) {
        response.status = BatchImportStatus::TimedOut;
        response.error = "worker exceeded the import time budget";
        ::close(resultFd);
        return response;
    }

    if (reaped && WIFSIGNALED(status)) {
        response.signal = WTERMSIG(status);
        if (response.signal == SIGXFSZ) {
            response.status = BatchImportStatus::MemoryLimitExceeded;
            response.error = "worker output exceeded the serialized scene budget";
        } else {
            response.status = BatchImportStatus::Crashed;
            response.error = "worker terminated by signal " + std::to_string(response.signal);
        }
        ::close(resultFd);
        return response;
    }

    if (reaped && WIFEXITED(status)) {
        response.exitCode = WEXITSTATUS(status);
    }

    if (!reaped) {
        response.status = BatchImportStatus::Crashed;
        response.error = "lost track of the isolated worker";
        ::close(resultFd);
        return response;
    }

    WorkerResponse decoded;
    decoded.processIsolated = true;
    decoded.peakWorkerMemoryBytes = response.peakWorkerMemoryBytes;
    if (!readWorkerResponse(resultFd, options, decoded)) {
        decoded.status = BatchImportStatus::Crashed;
        decoded.error = "worker exited without a valid result; a malformed asset may have crashed it";
        decoded.exitCode = response.exitCode;
        decoded.signal = response.signal;
        ::close(resultFd);
        return decoded;
    }

    decoded.exitCode = response.exitCode;
    decoded.signal = response.signal;
    ::close(resultFd);
    return decoded;
}

#endif // ASSIMP_SAFE_BATCH_POSIX

std::unique_ptr<aiScene> deserializeScene(const std::vector<uint8_t> &serialized, bool validate,
        std::size_t &sceneMemoryBytes, std::string &error) {
    if (serialized.empty()) {
        error = "worker returned an empty scene";
        return nullptr;
    }

    try {
        Importer importer;
        const unsigned int flags = validate ? aiProcess_ValidateDataStructure : 0u;
        const aiScene *scene = importer.ReadFileFromMemory(serialized.data(), serialized.size(), flags, "assbin");
        if (scene == nullptr) {
            error = importer.GetErrorString();
            if (error.empty()) {
                error = "worker scene handoff could not be decoded";
            }
            return nullptr;
        }
        aiMemoryInfo memory;
        importer.GetMemoryRequirements(memory);
        sceneMemoryBytes = totalSceneBytes(memory);
        return std::unique_ptr<aiScene>(importer.GetOrphanedScene());
    } catch (const std::bad_alloc &) {
        error = "scene handoff exceeded the retained-memory budget";
    } catch (const std::exception &exception) {
        error = exception.what();
    } catch (...) {
        error = "unknown error while decoding worker scene";
    }
    return nullptr;
}

bool resolveAssetPath(const BatchImportPlayer &player, const BatchImportAsset &asset,
        const BatchImportOptions &options, fs::path &resolved, BatchImportStatus &status, std::string &error) {
    if (!options.enforcePlayerRoots) {
        resolved = fs::path(asset.path);
        return true;
    }

    status = BatchImportStatus::InvalidRequest;
    std::error_code pathError;
    fs::path root;
    if (!canonicalPathChecked(fs::path(player.rootPath), root)) {
        error = "player root could not be resolved";
        return false;
    }
    if (player.rootPath.empty() || !fs::is_directory(root, pathError)) {
        error = "player root does not exist or is not a directory";
        return false;
    }

    fs::path path(asset.path);
    if (path.is_relative()) {
        path = root / path;
    }
    if (!canonicalPathChecked(path, path)) {
        error = "asset path could not be resolved";
        return false;
    }
    if (!pathIsWithin(root, path)) {
        error = "asset path escapes the player root";
        return false;
    }
    status = BatchImportStatus::Rejected;
    if (!fs::is_regular_file(path, pathError)) {
        error = "asset does not exist or is not a regular file";
        return false;
    }
    const std::uintmax_t size = fs::file_size(path, pathError);
    if (pathError) {
        error = "could not determine asset size";
        return false;
    }
    if (options.maxInputFileBytes != 0 && size > options.maxInputFileBytes) {
        status = BatchImportStatus::MemoryLimitExceeded;
        error = "asset exceeds the per-file size budget";
        return false;
    }
    resolved = path;
    return true;
}

void recordFailure(BatchImportReport &report, BatchImportResult result) {
    switch (result.status) {
    case BatchImportStatus::Imported:
        report.imported++;
        break;
    case BatchImportStatus::Rejected:
        report.rejected++;
        break;
    case BatchImportStatus::InvalidRequest:
        report.invalidRequests++;
        break;
    case BatchImportStatus::MemoryLimitExceeded:
        report.memoryLimited++;
        break;
    case BatchImportStatus::TimedOut:
        report.timedOut++;
        break;
    case BatchImportStatus::Crashed:
        report.crashed++;
        break;
    case BatchImportStatus::IsolationUnavailable:
        report.isolationUnavailable++;
        break;
    }
    report.results.push_back(std::move(result));
}

} // namespace

struct SafeBatchImporter::Impl {
    Impl(IOSystem *customIO, const BatchImportOptions &importOptions) :
            defaultIO(),
            io(customIO != nullptr ? customIO : &defaultIO),
            options(importOptions) {
        // empty
    }

    DefaultIOSystem defaultIO;
    IOSystem *io;
    BatchImportOptions options;
    mutable std::mutex importMutex;
};

SafeBatchImporter::SafeBatchImporter() :
        SafeBatchImporter(nullptr, BatchImportOptions()) {
    // empty
}

SafeBatchImporter::SafeBatchImporter(const BatchImportOptions &options) :
        SafeBatchImporter(nullptr, options) {
    // empty
}

SafeBatchImporter::SafeBatchImporter(IOSystem *io, const BatchImportOptions &options) :
        mImpl(new Impl(io, options)) {
    // empty
}

SafeBatchImporter::~SafeBatchImporter() = default;

const BatchImportOptions &SafeBatchImporter::GetOptions() const {
    return mImpl->options;
}

bool SafeBatchImporter::ProcessIsolationSupported() {
#if ASSIMP_SAFE_BATCH_POSIX && !defined(ASSIMP_BUILD_NO_EXPORT)
    return true;
#else
    return false;
#endif
}

BatchImportReport SafeBatchImporter::Import(const std::vector<BatchImportPlayer> &players,
        const std::vector<BatchImportAsset> &assets) const {
    std::lock_guard<std::mutex> lock(mImpl->importMutex);
    BatchImportReport report;
    report.results.reserve(assets.size());

    struct PlayerInfo {
        BatchImportPlayer player;
        fs::path root;
        std::size_t retainedBytes = 0;
    };

    std::map<std::string, PlayerInfo> playerMap;
    for (const BatchImportPlayer &player : players) {
        if (player.id.empty()) {
            continue;
        }
        PlayerInfo info;
        info.player = player;
        info.root = canonicalPath(fs::path(player.rootPath.empty() ? "." : player.rootPath));
        if (info.player.retainedMemoryBytes == 0) {
            info.player.retainedMemoryBytes = mImpl->options.defaultPlayerRetainedBytes;
        }
        playerMap.emplace(player.id, std::move(info));
    }

    const bool processIsolation = mImpl->options.useProcessIsolation && ProcessIsolationSupported();
    const bool inProcessAllowed = mImpl->options.allowInProcessFallback || !mImpl->options.useProcessIsolation;
#if !ASSIMP_SAFE_BATCH_POSIX
    (void)processIsolation;
#endif

    for (std::size_t index = 0; index < assets.size(); ++index) {
        const BatchImportAsset &asset = assets[index];
        BatchImportResult result;
        result.assetIndex = index;
        result.playerId = asset.playerId;
        result.path = asset.path;

        auto playerIt = playerMap.find(asset.playerId);
        if (playerIt == playerMap.end()) {
            result.status = BatchImportStatus::InvalidRequest;
            result.error = "asset references an unknown player";
            recordFailure(report, std::move(result));
            continue;
        }
        PlayerInfo &player = playerIt->second;

        fs::path resolvedPath;
        std::string pathError;
        BatchImportStatus pathStatus = BatchImportStatus::InvalidRequest;
        if (!resolveAssetPath(player.player, asset, mImpl->options, resolvedPath, pathStatus, pathError)) {
            result.status = pathStatus;
            result.error = pathError;
            recordFailure(report, std::move(result));
            continue;
        }

        WorkerJob job;
        job.playerId = asset.playerId;
        job.inputPath = resolvedPath.string();
        job.postProcessFlags = asset.postProcessFlags;

        if (mImpl->options.useProcessIsolation && !ProcessIsolationSupported() && !inProcessAllowed) {
            result.status = BatchImportStatus::IsolationUnavailable;
            result.error = "process isolation is unavailable in this build";
            recordFailure(report, std::move(result));
            continue;
        }

        BatchImportStatus status = BatchImportStatus::Crashed;
        std::string error;
        std::unique_ptr<aiScene> scene;
        std::size_t inputBytes = 0;
        std::size_t sceneMemoryBytes = 0;
        std::size_t serializedBytes = 0;
        std::size_t peakWorkerMemoryBytes = 0;
        bool usedWorkerProcess = false;
        int exitCode = 0;
        int signal = 0;

#if ASSIMP_SAFE_BATCH_POSIX
        if (processIsolation) {
            WorkerResponse response = runWorkerProcess(mImpl->io, job, mImpl->options, player.root);
            status = response.status;
            error = std::move(response.error);
            inputBytes = response.inputBytes;
            sceneMemoryBytes = response.sceneMemoryBytes;
            serializedBytes = response.serializedScene.size();
            peakWorkerMemoryBytes = response.peakWorkerMemoryBytes;
            usedWorkerProcess = response.processIsolated;
            exitCode = response.exitCode;
            signal = response.signal;

            if (status == BatchImportStatus::Imported) {
                const std::size_t playerRemaining = remainingBudget(player.player.retainedMemoryBytes, player.retainedBytes);
                const std::size_t totalRemaining = remainingBudget(
                        mImpl->options.maxRetainedSceneBytesTotal, report.retainedSceneBytes);
                const std::size_t remaining = std::min(playerRemaining, totalRemaining);
                if (sceneMemoryBytes > remaining || serializedBytes > remaining) {
                    status = BatchImportStatus::MemoryLimitExceeded;
                    error = "scene would exceed the retained-scene budget";
                } else {
                    std::size_t decodedBytes = 0;
                    scene = deserializeScene(response.serializedScene, mImpl->options.validateScenes, decodedBytes, error);
                    if (!scene) {
                        status = BatchImportStatus::Crashed;
                    } else {
                        sceneMemoryBytes = decodedBytes;
                    }
                }
            }
        } else {
#endif
            ImportedScene imported = importScene(mImpl->io, job, mImpl->options, player.root);
            status = imported.status;
            error = std::move(imported.error);
            inputBytes = imported.inputBytes;
            sceneMemoryBytes = imported.sceneMemoryBytes;
            scene = std::move(imported.scene);
            usedWorkerProcess = false;
#if ASSIMP_SAFE_BATCH_POSIX
        }
#endif

        if (status == BatchImportStatus::Imported && scene) {
            const std::size_t playerRemaining = remainingBudget(player.player.retainedMemoryBytes, player.retainedBytes);
            const std::size_t totalRemaining = remainingBudget(
                    mImpl->options.maxRetainedSceneBytesTotal, report.retainedSceneBytes);
            if (sceneMemoryBytes > std::min(playerRemaining, totalRemaining)) {
                status = BatchImportStatus::MemoryLimitExceeded;
                error = "scene would exceed the retained-scene budget";
                scene.reset();
            } else {
                player.retainedBytes += sceneMemoryBytes;
                report.retainedSceneBytes += sceneMemoryBytes;
            }
        }

        result.status = status;
        result.error = std::move(error);
        result.inputBytes = inputBytes;
        result.serializedBytes = serializedBytes;
        result.sceneMemoryBytes = sceneMemoryBytes;
        result.peakWorkerMemoryBytes = peakWorkerMemoryBytes;
        result.exitCode = exitCode;
        result.signal = signal;
        result.processIsolated = usedWorkerProcess;
        result.scene = std::move(scene);
        report.peakWorkerMemoryBytes = std::max(report.peakWorkerMemoryBytes, peakWorkerMemoryBytes);
        report.usedProcessIsolation = report.usedProcessIsolation || usedWorkerProcess;
        recordFailure(report, std::move(result));
    }

    report.completed = true;
    return report;
}

BatchImportResult SafeBatchImporter::ImportOne(const BatchImportPlayer &player,
        const BatchImportAsset &asset) const {
    BatchImportReport report = Import({ player }, { asset });
    if (report.results.empty()) {
        BatchImportResult result;
        result.status = BatchImportStatus::InvalidRequest;
        result.error = "asset request was not processed";
        return result;
    }
    return std::move(report.results.front());
}

} // namespace Assimp
