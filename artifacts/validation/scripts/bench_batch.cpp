#include <assimp/Importer.hpp>
#include <assimp/scene.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/resource.h>
#include <unistd.h>

namespace {

long rssKb() {
    FILE *file = fopen("/proc/self/status", "r");
    if (file == nullptr) return -1;
    char line[256];
    long value = -1;
    while (fgets(line, sizeof(line), file) != nullptr) {
        if (std::strncmp(line, "VmRSS:", 6) == 0) {
            value = std::atol(line + 6);
            break;
        }
    }
    fclose(file);
    return value;
}

std::string pathFor(const char *pathTemplate, int index) {
    if (std::strchr(pathTemplate, '%') == nullptr) return pathTemplate;
    char buffer[4096];
    std::snprintf(buffer, sizeof(buffer), pathTemplate, index);
    return buffer;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <path-template> <count> [flags]\n", argv[0]);
        return 2;
    }
    const char *pathTemplate = argv[1];
    const int count = std::atoi(argv[2]);
    const unsigned int flags = argc > 3 ? static_cast<unsigned int>(std::strtoul(argv[3], nullptr, 0)) : 0;

    Assimp::Importer importer;
    const auto start = std::chrono::steady_clock::now();
    unsigned int lastVertices = 0, lastFaces = 0, lastChannels = 0;
    int checkpointStep = count > 100 ? count / 10 : 1;

    for (int index = 1; index <= count; ++index) {
        const std::string path = pathFor(pathTemplate, index);
        const aiScene *scene = importer.ReadFile(path.c_str(), flags);
        if (scene == nullptr) {
            std::fprintf(stderr, "FAIL index=%d path=%s error=%s\n", index, path.c_str(), importer.GetErrorString());
            return 1;
        }

        lastVertices = lastFaces = lastChannels = 0;
        for (unsigned int meshIndex = 0; meshIndex < scene->mNumMeshes; ++meshIndex) {
            const aiMesh *mesh = scene->mMeshes[meshIndex];
            lastVertices += mesh->mNumVertices;
            lastFaces += mesh->mNumFaces;
        }
        for (unsigned int animationIndex = 0; animationIndex < scene->mNumAnimations; ++animationIndex) {
            lastChannels += scene->mAnimations[animationIndex]->mNumChannels;
        }

        const bool checkpoint = index <= 10 || index % checkpointStep == 0 || index == count;
        if (checkpoint) {
            const auto now = std::chrono::steady_clock::now();
            const double elapsedMs = std::chrono::duration<double, std::milli>(now - start).count();
            std::printf("checkpoint index=%d elapsed_ms=%.3f rss_kb=%ld vertices=%u faces=%u channels=%u\n",
                        index, elapsedMs, rssKb(), lastVertices, lastFaces, lastChannels);
            std::fflush(stdout);
        }
    }

    struct rusage usage {};
    getrusage(RUSAGE_SELF, &usage);
    const auto end = std::chrono::steady_clock::now();
    const double totalMs = std::chrono::duration<double, std::milli>(end - start).count();
    std::printf("FINAL count=%d total_ms=%.3f maxrss_kb=%ld last_vertices=%u last_faces=%u last_channels=%u\n",
                count, totalMs, usage.ru_maxrss, lastVertices, lastFaces, lastChannels);
    return 0;
}
