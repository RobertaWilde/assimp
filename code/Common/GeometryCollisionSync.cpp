#include <assimp/GeometryCollisionSync.h>

#include <assimp/Exporter.hpp>
#include <assimp/Importer.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Assimp {
namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kFnvOffsetBasis = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr char kFieldSeparator = '\x1f';

std::uint64_t NowNanoseconds() {
    return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
}

std::string ToLowerAscii(std::string value) {
    for (char &character : value) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + ('a' - 'A'));
        }
    }
    return value;
}

bool IsFiniteReal(ai_real value) {
    return std::isfinite(static_cast<double>(value));
}

class HashSink {
public:
    void WriteBytes(const void *data, std::size_t size) {
        const auto *bytes = static_cast<const unsigned char *>(data);
        for (std::size_t index = 0; index < size; ++index) {
            mHash ^= static_cast<std::uint64_t>(bytes[index]);
            mHash *= kFnvPrime;
        }
    }

    void WriteU32(std::uint32_t value) {
        WriteBytes(&value, sizeof(value));
    }

    void WriteU64(std::uint64_t value) {
        WriteBytes(&value, sizeof(value));
    }

    void WriteReal(ai_real value) {
        if constexpr (sizeof(ai_real) == sizeof(std::uint32_t)) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            WriteU32(bits);
        } else {
            std::uint64_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            WriteU64(bits);
        }
    }

    void WriteString(const std::string &value) {
        WriteU64(value.size());
        WriteBytes(value.data(), value.size());
    }

    std::uint64_t Value() const {
        return mHash;
    }

private:
    std::uint64_t mHash = kFnvOffsetBasis;
};

const std::vector<std::string> &DefaultCollisionTokens() {
    static const std::vector<std::string> tokens = {
        "collision",
        "collider",
        "collisionmesh",
        "collision_mesh",
        "_col",
        "col_",
        "col.",
        "-col",
        "phys",
        "physics",
        "ucx_",
        "ubx_",
        "ucp_",
        "usp_",
        "碰撞"
    };
    return tokens;
}

std::string EscapeField(const std::string &value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (char character : value) {
        switch (character) {
        case '\\':
            result += "\\\\";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        case kFieldSeparator:
            result += "\\u001f";
            break;
        default:
            result.push_back(character);
            break;
        }
    }
    return result;
}

std::string UnescapeField(const std::string &value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] != '\\' || index + 1 >= value.size()) {
            result.push_back(value[index]);
            continue;
        }
        char escaped = value[++index];
        switch (escaped) {
        case '\\':
            result.push_back('\\');
            break;
        case 'n':
            result.push_back('\n');
            break;
        case 'r':
            result.push_back('\r');
            break;
        case 't':
            result.push_back('\t');
            break;
        case 'u':
            if (index + 5 < value.size() && value.substr(index + 1, 5) == "001f") {
                result.push_back(static_cast<char>(kFieldSeparator));
                index += 5;
            } else {
                result.push_back('\\');
                result.push_back('u');
            }
            break;
        default:
            result.push_back(escaped);
            break;
        }
    }
    return result;
}

std::vector<std::string> SplitFields(const std::string &line) {
    std::vector<std::string> fields;
    std::size_t begin = 0;
    while (true) {
        std::size_t separator = line.find(kFieldSeparator, begin);
        if (separator == std::string::npos) {
            fields.push_back(line.substr(begin));
            break;
        }
        fields.push_back(line.substr(begin, separator - begin));
        begin = separator + 1;
    }
    return fields;
}

std::uint64_t ParseU64(const std::string &value) {
    if (value.empty()) {
        return 0;
    }
    return static_cast<std::uint64_t>(std::strtoull(value.c_str(), nullptr, 10));
}

int ParseInt(const std::string &value) {
    if (value.empty()) {
        return 0;
    }
    return std::atoi(value.c_str());
}

const char *StateName(AssetImportState state) {
    switch (state) {
    case AssetImportState::Pending:
        return "pending";
    case AssetImportState::Running:
        return "running";
    case AssetImportState::Succeeded:
        return "succeeded";
    case AssetImportState::Failed:
        return "failed";
    }
    return "pending";
}

AssetImportState ParseState(const std::string &value) {
    if (value == "running") {
        return AssetImportState::Running;
    }
    if (value == "succeeded") {
        return AssetImportState::Succeeded;
    }
    if (value == "failed") {
        return AssetImportState::Failed;
    }
    return AssetImportState::Pending;
}

struct NodeInstance {
    const aiNode *node = nullptr;
    aiMatrix4x4 worldTransform;
    std::string path;
};

void CollectNodeInstances(
        const aiNode *node,
        const aiMatrix4x4 &parentTransform,
        const std::string &parentPath,
        std::size_t siblingIndex,
        std::vector<NodeInstance> &instances) {
    if (node == nullptr) {
        return;
    }

    aiMatrix4x4 worldTransform = parentTransform * node->mTransformation;
    std::string nodeName = node->mName.length > 0 ? node->mName.C_Str() : "node";
    std::string path = parentPath + "/" + nodeName + "[" + std::to_string(siblingIndex) + "]";
    instances.push_back({ node, worldTransform, path });

    for (unsigned int index = 0; index < node->mNumChildren; ++index) {
        CollectNodeInstances(node->mChildren[index], worldTransform, path, index, instances);
    }
}

double CoordinateTolerance(const GeometryCollisionOptions &options, double expected, double actual) {
    double scale = std::max(1.0, std::max(std::abs(expected), std::abs(actual)));
    return options.coordinateTolerance + options.relativeTolerance * scale;
}

void AddDifference(
        GeometryCollisionReport &report,
        GeometryMismatchKind kind,
        const std::string &stableId,
        const std::string &message,
        double expected = 0.0,
        double actual = 0.0,
        double tolerance = 0.0,
        bool collisionChannel = false) {
    GeometryCollisionDifference difference;
    difference.kind = kind;
    difference.stableId = stableId;
    difference.message = message;
    difference.expected = expected;
    difference.actual = actual;
    difference.tolerance = tolerance;
    difference.collisionChannel = collisionChannel;
    report.differences.push_back(std::move(difference));
}

bool SameBounds(const aiAABB &expected, const aiAABB &actual, const GeometryCollisionOptions &options) {
    for (int axis = 0; axis < 3; ++axis) {
        double expectedMin = static_cast<double>(expected.mMin[axis]);
        double actualMin = static_cast<double>(actual.mMin[axis]);
        double expectedMax = static_cast<double>(expected.mMax[axis]);
        double actualMax = static_cast<double>(actual.mMax[axis]);
        if (std::abs(expectedMin - actualMin) > CoordinateTolerance(options, expectedMin, actualMin)) {
            return false;
        }
        if (std::abs(expectedMax - actualMax) > CoordinateTolerance(options, expectedMax, actualMax)) {
            return false;
        }
    }
    return true;
}

struct ShapeCorner {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

struct ShapeTriangle {
    ShapeCorner corners[3];
};

ShapeTriangle ToShapeTriangle(const CanonicalMeshRecord &record, const CanonicalTriangle &triangle) {
    ShapeTriangle shape;
    const aiVector3D *sources[3] = {
        &record.vertices[triangle.a],
        &record.vertices[triangle.b],
        &record.vertices[triangle.c]
    };
    for (int corner = 0; corner < 3; ++corner) {
        shape.corners[corner].x = static_cast<double>(sources[corner]->x);
        shape.corners[corner].y = static_cast<double>(sources[corner]->y);
        shape.corners[corner].z = static_cast<double>(sources[corner]->z);
    }
    return shape;
}

struct TriangleMatchResult {
    bool matches = false;
    double maxAbsoluteError = 0.0;
    double maxRelativeError = 0.0;
};

TriangleMatchResult EvaluateTriangleMatch(
        const ShapeTriangle &expected,
        const ShapeTriangle &actual,
        const GeometryCollisionOptions &options) {
    TriangleMatchResult result;
    for (int corner = 0; corner < 3; ++corner) {
        const double expectedValues[3] = {
            expected.corners[corner].x,
            expected.corners[corner].y,
            expected.corners[corner].z
        };
        const double actualValues[3] = {
            actual.corners[corner].x,
            actual.corners[corner].y,
            actual.corners[corner].z
        };
        for (int axis = 0; axis < 3; ++axis) {
            double expectedValue = expectedValues[axis];
            double actualValue = actualValues[axis];
            double absoluteError = std::abs(expectedValue - actualValue);
            double scale = std::max(1.0, std::max(std::abs(expectedValue), std::abs(actualValue)));
            result.maxAbsoluteError = std::max(result.maxAbsoluteError, absoluteError);
            result.maxRelativeError = std::max(result.maxRelativeError, absoluteError / scale);
            if (absoluteError > CoordinateTolerance(options, expectedValue, actualValue)) {
                return result;
            }
        }
    }
    result.matches = true;
    return result;
}

void CompareMeshRecord(
        const CanonicalMeshRecord &expected,
        const CanonicalMeshRecord &actual,
        const GeometryCollisionOptions &options,
        GeometryCollisionReport &report) {
    const bool collisionChannel = expected.isCollision && actual.isCollision;

    if (expected.triangles.size() != actual.triangles.size()) {
        AddDifference(report, GeometryMismatchKind::TriangleCount, expected.stableId,
                "canonical triangle count differs",
                static_cast<double>(expected.triangles.size()),
                static_cast<double>(actual.triangles.size()), 0.0, collisionChannel);
    }

    if (expected.shapeHash != actual.shapeHash) {
        std::vector<ShapeTriangle> expectedShapes;
        std::vector<ShapeTriangle> actualShapes;
        expectedShapes.reserve(expected.triangles.size());
        actualShapes.reserve(actual.triangles.size());
        for (const CanonicalTriangle &triangle : expected.triangles) {
            expectedShapes.push_back(ToShapeTriangle(expected, triangle));
        }
        for (const CanonicalTriangle &triangle : actual.triangles) {
            actualShapes.push_back(ToShapeTriangle(actual, triangle));
        }

        std::vector<bool> usedActual(actualShapes.size(), false);
        bool coordinateMismatch = false;
        for (const ShapeTriangle &expectedTriangle : expectedShapes) {
            bool foundMatch = false;
            std::size_t bestIndex = actualShapes.size();
            TriangleMatchResult bestResult;
            double bestError = std::numeric_limits<double>::infinity();
            TriangleMatchResult nearestResult;
            double nearestError = std::numeric_limits<double>::infinity();

            for (std::size_t actualIndex = 0; actualIndex < actualShapes.size(); ++actualIndex) {
                if (usedActual[actualIndex]) {
                    continue;
                }
                TriangleMatchResult result =
                        EvaluateTriangleMatch(expectedTriangle, actualShapes[actualIndex], options);
                if (result.maxAbsoluteError < nearestError) {
                    nearestError = result.maxAbsoluteError;
                    nearestResult = result;
                }
                if (result.matches && result.maxAbsoluteError < bestError) {
                    bestError = result.maxAbsoluteError;
                    bestResult = result;
                    bestIndex = actualIndex;
                    foundMatch = true;
                }
            }

            if (foundMatch) {
                usedActual[bestIndex] = true;
                report.maxAbsoluteCoordinateError =
                        std::max(report.maxAbsoluteCoordinateError, bestResult.maxAbsoluteError);
                report.maxRelativeCoordinateError =
                        std::max(report.maxRelativeCoordinateError, bestResult.maxRelativeError);
            } else {
                coordinateMismatch = true;
                report.maxAbsoluteCoordinateError =
                        std::max(report.maxAbsoluteCoordinateError, nearestResult.maxAbsoluteError);
                report.maxRelativeCoordinateError =
                        std::max(report.maxRelativeCoordinateError, nearestResult.maxRelativeError);
            }
        }

        if (coordinateMismatch) {
            AddDifference(report, GeometryMismatchKind::Coordinate, expected.stableId,
                    "world-space triangle soup differs beyond tolerance", 0.0, 0.0, 0.0, collisionChannel);
        }
    }

    if (!SameBounds(expected.bounds, actual.bounds, options)) {
        AddDifference(report, GeometryMismatchKind::Bounds, expected.stableId,
                "world-space bounds differ beyond tolerance", 0.0, 0.0, 0.0, collisionChannel);
    }
}

AssetImportOutcome OutcomeFromRecord(const ImportCheckpointRecord &record) {
    AssetImportOutcome outcome;
    outcome.assetId = record.assetId;
    outcome.path = record.path;
    outcome.state = record.state == AssetImportState::Succeeded ? AssetImportState::Succeeded : AssetImportState::Failed;
    outcome.attempts = record.attempts;
    outcome.error = record.error;
    outcome.metrics.valid = record.state == AssetImportState::Succeeded;
    outcome.metrics.geometryHash = record.geometryHash;
    outcome.metrics.collisionHash = record.collisionHash;
    outcome.metrics.vertexCount = record.vertexCount;
    outcome.metrics.triangleCount = record.triangleCount;
    return outcome;
}

} // namespace

bool GeometryCollisionSync::IsCollisionName(
        const std::string &name,
        const GeometryCollisionOptions &options) {
    std::string lowered = ToLowerAscii(name);
    const std::vector<std::string> &tokens =
            options.collisionNameTokens.empty() ? DefaultCollisionTokens() : options.collisionNameTokens;
    for (const std::string &token : tokens) {
        if (!token.empty() && lowered.find(ToLowerAscii(token)) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string GeometryCollisionSync::FormatHash(std::uint64_t hash) {
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(hash));
    return buffer;
}

const char *GeometryCollisionSync::MismatchKindName(GeometryMismatchKind kind) {
    switch (kind) {
    case GeometryMismatchKind::None:
        return "none";
    case GeometryMismatchKind::InvalidScene:
        return "invalid_scene";
    case GeometryMismatchKind::MissingMeshInstance:
        return "missing_mesh_instance";
    case GeometryMismatchKind::ExtraMeshInstance:
        return "extra_mesh_instance";
    case GeometryMismatchKind::VertexCount:
        return "vertex_count";
    case GeometryMismatchKind::TriangleCount:
        return "triangle_count";
    case GeometryMismatchKind::Topology:
        return "topology";
    case GeometryMismatchKind::Coordinate:
        return "coordinate";
    case GeometryMismatchKind::Bounds:
        return "bounds";
    case GeometryMismatchKind::CollisionSet:
        return "collision_set";
    }
    return "unknown";
}

CanonicalGeometrySnapshot GeometryCollisionSync::BuildSnapshot(
        const aiScene *scene,
        const GeometryCollisionOptions &options) {
    CanonicalGeometrySnapshot snapshot;
    if (scene == nullptr) {
        snapshot.error = "scene is null";
        return snapshot;
    }
    if (scene->mRootNode == nullptr) {
        snapshot.error = "scene has no root node";
        return snapshot;
    }

    std::vector<NodeInstance> nodes;
    CollectNodeInstances(scene->mRootNode, aiMatrix4x4(), "", 0, nodes);
    if (nodes.empty()) {
        snapshot.error = "scene has no nodes";
        return snapshot;
    }

    for (const NodeInstance &instance : nodes) {
        const aiNode *node = instance.node;
        for (unsigned int referenceIndex = 0; referenceIndex < node->mNumMeshes; ++referenceIndex) {
            unsigned int meshIndex = node->mMeshes[referenceIndex];
            if (meshIndex >= scene->mNumMeshes || scene->mMeshes[meshIndex] == nullptr) {
                snapshot.error = "node references an invalid mesh index";
                return snapshot;
            }

            const aiMesh *mesh = scene->mMeshes[meshIndex];
            if (mesh->mNumVertices == 0 || mesh->mVertices == nullptr) {
                snapshot.error = "mesh has no vertices";
                return snapshot;
            }
            if (mesh->mNumFaces == 0 || mesh->mFaces == nullptr) {
                snapshot.error = "mesh has no faces";
                return snapshot;
            }
            if (static_cast<std::size_t>(snapshot.meshes.size()) >= options.maxMeshInstances) {
                snapshot.error = "mesh instance limit exceeded";
                return snapshot;
            }
            if (mesh->mNumVertices > options.maxVerticesPerInstance) {
                snapshot.error = "vertex limit exceeded";
                return snapshot;
            }

            CanonicalMeshRecord record;
            record.sourceMeshIndex = meshIndex;
            record.nodePath = instance.path;
            record.meshName = mesh->mName.length > 0 ? mesh->mName.C_Str() : "";
            record.stableId = instance.path + "#mesh" + std::to_string(meshIndex) + ":" + record.meshName;

            std::string collisionHaystack = record.meshName + " " +
                                            (node->mName.length > 0 ? node->mName.C_Str() : "node") + " " + instance.path;
            bool namedCollision = IsCollisionName(collisionHaystack, options);
            record.isCollision = namedCollision || options.useRenderMeshesAsCollision;
            record.role = namedCollision ? GeometryCollisionRole::CollisionProxy : (options.useRenderMeshesAsCollision ? GeometryCollisionRole::RenderAndCollision : GeometryCollisionRole::Render);

            record.vertices.reserve(mesh->mNumVertices);
            bool boundsInitialized = false;
            for (unsigned int vertexIndex = 0; vertexIndex < mesh->mNumVertices; ++vertexIndex) {
                aiVector3D source = mesh->mVertices[vertexIndex];
                aiVector3D position = options.bakeNodeTransforms ? instance.worldTransform * source : source;
                if (!IsFiniteReal(position.x) || !IsFiniteReal(position.y) || !IsFiniteReal(position.z)) {
                    snapshot.error = "mesh contains non-finite vertex coordinates";
                    return snapshot;
                }
                record.vertices.push_back(position);
                if (!boundsInitialized) {
                    record.bounds.mMin = position;
                    record.bounds.mMax = position;
                    boundsInitialized = true;
                } else {
                    record.bounds.mMin.x = std::min(record.bounds.mMin.x, position.x);
                    record.bounds.mMin.y = std::min(record.bounds.mMin.y, position.y);
                    record.bounds.mMin.z = std::min(record.bounds.mMin.z, position.z);
                    record.bounds.mMax.x = std::max(record.bounds.mMax.x, position.x);
                    record.bounds.mMax.y = std::max(record.bounds.mMax.y, position.y);
                    record.bounds.mMax.z = std::max(record.bounds.mMax.z, position.z);
                }
            }

            std::uint64_t canonicalTriangleCount = 0;
            for (unsigned int faceIndex = 0; faceIndex < mesh->mNumFaces; ++faceIndex) {
                const aiFace &face = mesh->mFaces[faceIndex];
                if (face.mNumIndices < 3 || face.mIndices == nullptr) {
                    snapshot.error = "face has fewer than three indices";
                    return snapshot;
                }
                for (unsigned int index = 0; index < face.mNumIndices; ++index) {
                    if (face.mIndices[index] >= mesh->mNumVertices) {
                        snapshot.error = "face index is outside the vertex array";
                        return snapshot;
                    }
                }

                std::vector<CanonicalTriangle> faceTriangles;
                if (options.triangulatePolygons) {
                    for (unsigned int index = 1; index + 1 < face.mNumIndices; ++index) {
                        faceTriangles.push_back({ face.mIndices[0], face.mIndices[index], face.mIndices[index + 1] });
                    }
                } else if (face.mNumIndices == 3) {
                    faceTriangles.push_back({ face.mIndices[0], face.mIndices[1], face.mIndices[2] });
                } else {
                    snapshot.error = "polygon triangulation is disabled";
                    return snapshot;
                }

                canonicalTriangleCount += static_cast<std::uint64_t>(faceTriangles.size());
                if (canonicalTriangleCount > options.maxTrianglesPerInstance ||
                        record.triangles.size() + faceTriangles.size() > options.maxTrianglesPerInstance) {
                    snapshot.error = "triangle limit exceeded";
                    return snapshot;
                }
                record.triangles.insert(record.triangles.end(), faceTriangles.begin(), faceTriangles.end());
            }

            HashSink geometryHash;
            geometryHash.WriteU64(record.vertices.size());
            for (const aiVector3D &vertex : record.vertices) {
                geometryHash.WriteReal(vertex.x);
                geometryHash.WriteReal(vertex.y);
                geometryHash.WriteReal(vertex.z);
            }
            geometryHash.WriteU64(record.triangles.size());
            for (const CanonicalTriangle &triangle : record.triangles) {
                geometryHash.WriteU32(triangle.a);
                geometryHash.WriteU32(triangle.b);
                geometryHash.WriteU32(triangle.c);
            }
            record.geometryHash = geometryHash.Value();

            HashSink topologyHash;
            topologyHash.WriteU64(record.triangles.size());
            for (const CanonicalTriangle &triangle : record.triangles) {
                topologyHash.WriteU32(triangle.a);
                topologyHash.WriteU32(triangle.b);
                topologyHash.WriteU32(triangle.c);
            }
            record.topologyHash = topologyHash.Value();

            std::vector<std::uint64_t> triangleShapeHashes;
            triangleShapeHashes.reserve(record.triangles.size());
            for (const CanonicalTriangle &triangle : record.triangles) {
                HashSink triangleHash;
                const aiVector3D &first = record.vertices[triangle.a];
                const aiVector3D &second = record.vertices[triangle.b];
                const aiVector3D &third = record.vertices[triangle.c];
                triangleHash.WriteReal(first.x);
                triangleHash.WriteReal(first.y);
                triangleHash.WriteReal(first.z);
                triangleHash.WriteReal(second.x);
                triangleHash.WriteReal(second.y);
                triangleHash.WriteReal(second.z);
                triangleHash.WriteReal(third.x);
                triangleHash.WriteReal(third.y);
                triangleHash.WriteReal(third.z);
                triangleShapeHashes.push_back(triangleHash.Value());
            }
            std::sort(triangleShapeHashes.begin(), triangleShapeHashes.end());
            HashSink shapeHash;
            shapeHash.WriteU64(triangleShapeHashes.size());
            for (std::uint64_t triangleHash : triangleShapeHashes) {
                shapeHash.WriteU64(triangleHash);
            }
            record.shapeHash = shapeHash.Value();

            snapshot.vertexCount += record.vertices.size();
            snapshot.triangleCount += record.triangles.size();
            if (record.isCollision) {
                snapshot.collisionInstances += 1;
                snapshot.collisionTriangleCount += record.triangles.size();
            }
            snapshot.meshes.push_back(std::move(record));
        }
    }

    if (snapshot.meshes.empty()) {
        snapshot.error = "scene contains no mesh instances";
        return snapshot;
    }

    std::sort(snapshot.meshes.begin(), snapshot.meshes.end(),
            [](const CanonicalMeshRecord &left, const CanonicalMeshRecord &right) {
                return left.stableId < right.stableId;
            });

    HashSink aggregateGeometry;
    HashSink aggregateCollision;
    aggregateGeometry.WriteU64(snapshot.meshes.size());
    aggregateCollision.WriteU64(snapshot.collisionInstances);
    for (const CanonicalMeshRecord &record : snapshot.meshes) {
        aggregateGeometry.WriteU64(record.geometryHash);
        if (record.isCollision) {
            aggregateCollision.WriteU64(record.geometryHash);
        }

        if (!snapshot.boundsValid) {
            snapshot.boundsMin = record.bounds.mMin;
            snapshot.boundsMax = record.bounds.mMax;
            snapshot.boundsValid = true;
        } else {
            snapshot.boundsMin.x = std::min(snapshot.boundsMin.x, record.bounds.mMin.x);
            snapshot.boundsMin.y = std::min(snapshot.boundsMin.y, record.bounds.mMin.y);
            snapshot.boundsMin.z = std::min(snapshot.boundsMin.z, record.bounds.mMin.z);
            snapshot.boundsMax.x = std::max(snapshot.boundsMax.x, record.bounds.mMax.x);
            snapshot.boundsMax.y = std::max(snapshot.boundsMax.y, record.bounds.mMax.y);
            snapshot.boundsMax.z = std::max(snapshot.boundsMax.z, record.bounds.mMax.z);
        }
    }

    snapshot.meshInstances = snapshot.meshes.size();
    snapshot.geometryHash = aggregateGeometry.Value();
    snapshot.collisionHash = aggregateCollision.Value();
    snapshot.valid = true;
    return snapshot;
}

GeometryCollisionReport GeometryCollisionSync::Compare(
        const aiScene *editorScene,
        const aiScene *runtimeScene,
        const GeometryCollisionOptions &options) {
    GeometryCollisionReport report;
    CanonicalGeometrySnapshot editor = BuildSnapshot(editorScene, options);
    CanonicalGeometrySnapshot runtime = BuildSnapshot(runtimeScene, options);
    report.editor = static_cast<GeometryCollisionMetrics>(editor);
    report.runtime = static_cast<GeometryCollisionMetrics>(runtime);

    if (!editor.valid) {
        AddDifference(report, GeometryMismatchKind::InvalidScene, "",
                "editor snapshot is invalid: " + editor.error);
        return report;
    }
    if (!runtime.valid) {
        AddDifference(report, GeometryMismatchKind::InvalidScene, "",
                "runtime snapshot is invalid: " + runtime.error);
        return report;
    }

    std::unordered_map<std::string, const CanonicalMeshRecord *> runtimeById;
    runtimeById.reserve(runtime.meshes.size() * 2);
    for (const CanonicalMeshRecord &record : runtime.meshes) {
        runtimeById.emplace(record.stableId, &record);
    }

    std::unordered_set<const CanonicalMeshRecord *> matchedRuntimePointers;
    std::vector<const CanonicalMeshRecord *> unmatchedEditor;

    for (const CanonicalMeshRecord &editorRecord : editor.meshes) {
        auto found = runtimeById.find(editorRecord.stableId);
        if (found == runtimeById.end()) {
            unmatchedEditor.push_back(&editorRecord);
            continue;
        }

        matchedRuntimePointers.insert(found->second);
        CompareMeshRecord(editorRecord, *found->second, options, report);
    }

    auto semanticKey = [](const CanonicalMeshRecord &record) {
        if (record.meshName.empty()) {
            return std::string("path:") + record.nodePath;
        }
        return "role:" + std::to_string(static_cast<int>(record.role)) +
               ":name:" + ToLowerAscii(record.meshName);
    };

    std::unordered_map<std::string, std::vector<const CanonicalMeshRecord *>> runtimeBySemanticKey;
    runtimeBySemanticKey.reserve(runtime.meshes.size() * 2);
    for (const CanonicalMeshRecord &runtimeRecord : runtime.meshes) {
        if (matchedRuntimePointers.find(&runtimeRecord) == matchedRuntimePointers.end()) {
            runtimeBySemanticKey.emplace(semanticKey(runtimeRecord),
                                        std::vector<const CanonicalMeshRecord *>())
                    .first->second.push_back(&runtimeRecord);
        }
    }

    for (const CanonicalMeshRecord *editorRecord : unmatchedEditor) {
        auto group = runtimeBySemanticKey.find(semanticKey(*editorRecord));
        if (group == runtimeBySemanticKey.end() || group->second.empty()) {
            AddDifference(report, GeometryMismatchKind::MissingMeshInstance, editorRecord->stableId,
                    "runtime is missing the editor mesh instance",
                    0.0, 0.0, 0.0, editorRecord->isCollision);
            continue;
        }

        auto selected = group->second.begin();
        for (auto candidate = group->second.begin(); candidate != group->second.end(); ++candidate) {
            if ((*candidate)->geometryHash == editorRecord->geometryHash) {
                selected = candidate;
                break;
            }
        }

        const CanonicalMeshRecord *runtimeRecord = *selected;
        group->second.erase(selected);
        matchedRuntimePointers.insert(runtimeRecord);
        CompareMeshRecord(*editorRecord, *runtimeRecord, options, report);
    }

    for (const CanonicalMeshRecord &runtimeRecord : runtime.meshes) {
        if (matchedRuntimePointers.find(&runtimeRecord) == matchedRuntimePointers.end()) {
            AddDifference(report, GeometryMismatchKind::ExtraMeshInstance, runtimeRecord.stableId,
                    "runtime contains a mesh instance absent from the editor",
                    0.0, 0.0, 0.0, runtimeRecord.isCollision);
        }
    }

    report.geometryConsistent = report.differences.empty();
    report.collisionConsistent = std::none_of(
            report.differences.begin(), report.differences.end(),
            [](const GeometryCollisionDifference &difference) {
                return difference.collisionChannel;
            });
    report.consistent = report.geometryConsistent && report.collisionConsistent;
    return report;
}

GeometryCollisionReport GeometryCollisionSync::CompareFiles(
        const std::string &editorPath,
        const std::string &runtimePath,
        unsigned int postProcessFlags,
        const GeometryCollisionOptions &options) {
    Assimp::Importer editorImporter;
    Assimp::Importer runtimeImporter;
    const aiScene *editorScene = editorImporter.ReadFile(editorPath.c_str(), postProcessFlags);
    const aiScene *runtimeScene = runtimeImporter.ReadFile(runtimePath.c_str(), postProcessFlags);

    GeometryCollisionReport report = Compare(editorScene, runtimeScene, options);
    if (editorScene == nullptr) {
        report.differences.insert(report.differences.begin(), GeometryCollisionDifference{
                                                                      GeometryMismatchKind::InvalidScene, "", "editor import failed: " + std::string(editorImporter.GetErrorString()) });
        report.geometryConsistent = false;
        report.collisionConsistent = false;
        report.consistent = false;
    }
    if (runtimeScene == nullptr) {
        report.differences.insert(report.differences.begin(), GeometryCollisionDifference{
                                                                      GeometryMismatchKind::InvalidScene, "", "runtime import failed: " + std::string(runtimeImporter.GetErrorString()) });
        report.geometryConsistent = false;
        report.collisionConsistent = false;
        report.consistent = false;
    }
    return report;
}

GeometryCollisionReport GeometryCollisionSync::VerifyExportRoundTrip(
        const aiScene *editorScene,
        const std::string &exportedPath,
        const std::string &formatId,
        unsigned int runtimePostProcessFlags,
        const GeometryCollisionOptions &options) {
    Assimp::Exporter exporter;
    if (exporter.Export(editorScene, formatId.c_str(), exportedPath.c_str(), 0) != AI_SUCCESS) {
        GeometryCollisionReport report;
        AddDifference(report, GeometryMismatchKind::InvalidScene, "",
                "export failed: " + std::string(exporter.GetErrorString()));
        return report;
    }

    Assimp::Importer runtimeImporter;
    const aiScene *runtimeScene = runtimeImporter.ReadFile(exportedPath.c_str(), runtimePostProcessFlags);
    GeometryCollisionReport report = Compare(editorScene, runtimeScene, options);
    if (runtimeScene == nullptr) {
        AddDifference(report, GeometryMismatchKind::InvalidScene, "",
                "runtime re-import failed: " + std::string(runtimeImporter.GetErrorString()));
        report.geometryConsistent = false;
        report.collisionConsistent = false;
        report.consistent = false;
    }
    return report;
}

struct ImportCheckpointStore::Impl {
    std::string directory;
    std::string journalPath;
    mutable std::mutex mutex;
    std::ofstream journal;
    std::uint64_t nextSequence = 1;
};

ImportCheckpointStore::ImportCheckpointStore(std::string checkpointDirectory) : mImpl(std::make_unique<Impl>()) {
    mImpl->directory = std::move(checkpointDirectory);
    mImpl->journalPath = (fs::path(mImpl->directory) / "import-checkpoint.journal").string();

    std::error_code errorCode;
    fs::create_directories(mImpl->directory, errorCode);
    if (errorCode) {
        throw std::runtime_error("cannot create checkpoint directory: " + errorCode.message());
    }

    mImpl->journal.open(mImpl->journalPath, std::ios::out | std::ios::app);
    if (!mImpl->journal.is_open()) {
        throw std::runtime_error("cannot open checkpoint journal: " + mImpl->journalPath);
    }

    const std::vector<ImportCheckpointRecord> records = LoadRecords();
    std::uint64_t maximumSequence = 0;
    for (const ImportCheckpointRecord &record : records) {
        maximumSequence = std::max(maximumSequence, record.sequence);
    }
    mImpl->nextSequence = maximumSequence + 1;
}

ImportCheckpointStore::~ImportCheckpointStore() = default;

bool ImportCheckpointStore::IsOpen() const {
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    return mImpl->journal.is_open();
}

std::string ImportCheckpointStore::JournalPath() const {
    return mImpl->journalPath;
}

std::vector<ImportCheckpointRecord> ImportCheckpointStore::LoadRecords() const {
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    std::ifstream input(mImpl->journalPath, std::ios::in);
    std::vector<ImportCheckpointRecord> records;
    if (!input.is_open()) {
        return records;
    }

    std::string line;
    while (std::getline(input, line)) {
        if (line.empty()) {
            continue;
        }
        std::vector<std::string> fields = SplitFields(line);
        if (fields.size() < 11) {
            continue;
        }

        ImportCheckpointRecord record;
        record.sequence = ParseU64(fields[0]);
        record.assetId = UnescapeField(fields[1]);
        record.path = UnescapeField(fields[2]);
        record.state = ParseState(fields[3]);
        record.attempts = ParseInt(fields[4]);
        record.geometryHash = ParseU64(fields[5]);
        record.collisionHash = ParseU64(fields[6]);
        record.vertexCount = ParseU64(fields[7]);
        record.triangleCount = ParseU64(fields[8]);
        record.timestampNs = ParseU64(fields[9]);
        record.error = UnescapeField(fields[10]);
        records.push_back(std::move(record));
    }
    return records;
}

void ImportCheckpointStore::Append(const ImportCheckpointRecord &record) {
    std::lock_guard<std::mutex> lock(mImpl->mutex);
    ImportCheckpointRecord numbered = record;
    if (numbered.sequence == 0) {
        numbered.sequence = mImpl->nextSequence++;
    } else {
        mImpl->nextSequence = std::max(mImpl->nextSequence, numbered.sequence + 1);
    }
    if (numbered.timestampNs == 0) {
        numbered.timestampNs = NowNanoseconds();
    }

    std::string line;
    line += std::to_string(numbered.sequence);
    line.push_back(kFieldSeparator);
    line += EscapeField(numbered.assetId);
    line.push_back(kFieldSeparator);
    line += EscapeField(numbered.path);
    line.push_back(kFieldSeparator);
    line += StateName(numbered.state);
    line.push_back(kFieldSeparator);
    line += std::to_string(numbered.attempts);
    line.push_back(kFieldSeparator);
    line += std::to_string(numbered.geometryHash);
    line.push_back(kFieldSeparator);
    line += std::to_string(numbered.collisionHash);
    line.push_back(kFieldSeparator);
    line += std::to_string(numbered.vertexCount);
    line.push_back(kFieldSeparator);
    line += std::to_string(numbered.triangleCount);
    line.push_back(kFieldSeparator);
    line += std::to_string(numbered.timestampNs);
    line.push_back(kFieldSeparator);
    line += EscapeField(numbered.error);

    mImpl->journal << line << '\n'
                   << std::flush;
}

std::vector<std::string> ImportCheckpointStore::RecoverInterrupted() {
    std::vector<ImportCheckpointRecord> records = LoadRecords();
    std::unordered_map<std::string, ImportCheckpointRecord> latest;
    latest.reserve(records.size() * 2);
    for (ImportCheckpointRecord &record : records) {
        latest[record.assetId] = std::move(record);
    }

    std::vector<std::string> recovered;
    for (auto &entry : latest) {
        ImportCheckpointRecord &record = entry.second;
        if (record.state != AssetImportState::Running) {
            continue;
        }

        ImportCheckpointRecord pending = record;
        pending.state = AssetImportState::Pending;
        pending.sequence = 0;
        pending.error = "interrupted import recovered from checkpoint journal";
        Append(pending);
        recovered.push_back(record.assetId);
    }
    std::sort(recovered.begin(), recovered.end());
    return recovered;
}

struct ResumableAssetImportCoordinator::Impl {
    AssetBatchOptions options;
    ImportCheckpointStore checkpoint;
    std::atomic<bool> canceled{ false };

    explicit Impl(AssetBatchOptions batchOptions) : options(std::move(batchOptions)),
                                                    checkpoint(options.checkpointDirectory) {}

    AssetImportOutcome ImportAsset(const AssetImportRequest &request, bool retainScene) {
        AssetImportOutcome outcome;
        outcome.assetId = request.assetId.empty() ? request.path : request.assetId;
        outcome.path = request.path;
        std::uint64_t startedAt = NowNanoseconds();

        try {
            Assimp::Importer importer;
            const aiScene *scene = importer.ReadFile(request.path.c_str(), request.postProcessFlags);
            if (scene == nullptr) {
                outcome.state = AssetImportState::Failed;
                outcome.error = importer.GetErrorString() != nullptr ? importer.GetErrorString() : "import failed";
                outcome.elapsedNanoseconds = NowNanoseconds() - startedAt;
                return outcome;
            }

            CanonicalGeometrySnapshot snapshot = GeometryCollisionSync::BuildSnapshot(scene, request.geometryOptions);
            if (!snapshot.valid) {
                outcome.state = AssetImportState::Failed;
                outcome.error = snapshot.error;
                outcome.elapsedNanoseconds = NowNanoseconds() - startedAt;
                return outcome;
            }

            outcome.metrics = static_cast<GeometryCollisionMetrics>(snapshot);
            if (retainScene) {
                outcome.scene.reset(importer.GetOrphanedScene());
            }
            outcome.state = AssetImportState::Succeeded;
        } catch (const std::exception &exception) {
            outcome.state = AssetImportState::Failed;
            outcome.error = exception.what();
        } catch (...) {
            outcome.state = AssetImportState::Failed;
            outcome.error = "unknown import exception";
        }

        outcome.elapsedNanoseconds = NowNanoseconds() - startedAt;
        return outcome;
    }
};

ResumableAssetImportCoordinator::ResumableAssetImportCoordinator(AssetBatchOptions options) : mImpl(std::make_unique<Impl>(std::move(options))) {}

ResumableAssetImportCoordinator::~ResumableAssetImportCoordinator() = default;

AssetImportOutcome ResumableAssetImportCoordinator::ImportOne(const AssetImportRequest &request) const {
    return mImpl->ImportAsset(request, true);
}

std::vector<ImportCheckpointRecord> ResumableAssetImportCoordinator::CheckpointRecords() const {
    return mImpl->checkpoint.LoadRecords();
}

std::vector<std::string> ResumableAssetImportCoordinator::RecoverInterrupted() {
    return mImpl->checkpoint.RecoverInterrupted();
}

void ResumableAssetImportCoordinator::Cancel() {
    mImpl->canceled.store(true, std::memory_order_release);
}

bool ResumableAssetImportCoordinator::IsCanceled() const {
    return mImpl->canceled.load(std::memory_order_acquire);
}

const AssetBatchOptions &ResumableAssetImportCoordinator::GetOptions() const {
    return mImpl->options;
}

AssetBatchReport ResumableAssetImportCoordinator::Run(const std::vector<AssetImportRequest> &requests) {
    AssetBatchReport report;
    report.requested = requests.size();
    std::uint64_t startedAt = NowNanoseconds();
    mImpl->canceled.store(false, std::memory_order_release);

    if (requests.empty()) {
        report.status = AssetBatchStatus::Completed;
        report.elapsedNanoseconds = NowNanoseconds() - startedAt;
        return report;
    }

    std::vector<AssetImportOutcome> outcomes(requests.size());
    for (std::size_t index = 0; index < requests.size(); ++index) {
        outcomes[index].assetId = requests[index].assetId.empty() ? requests[index].path : requests[index].assetId;
        outcomes[index].path = requests[index].path;
        outcomes[index].state = AssetImportState::Pending;
    }

    std::vector<std::string> recoveredIds = mImpl->checkpoint.RecoverInterrupted();
    report.recovered = recoveredIds.size();
    std::unordered_set<std::string> recoveredSet;
    recoveredSet.reserve(recoveredIds.size() * 2 + 1);
    for (const std::string &assetId : recoveredIds) {
        recoveredSet.insert(assetId);
    }

    std::unordered_map<std::string, ImportCheckpointRecord> latest;
    std::vector<ImportCheckpointRecord> records = mImpl->checkpoint.LoadRecords();
    latest.reserve(records.size() * 2 + 1);
    for (ImportCheckpointRecord &record : records) {
        latest[record.assetId] = std::move(record);
    }

    unsigned int workerCount = mImpl->options.workerThreads;
    if (workerCount == 0) {
        unsigned int hardwareThreads = std::thread::hardware_concurrency();
        workerCount = hardwareThreads > 0 ? hardwareThreads : 4;
    }
    workerCount = std::max(1u, std::min(workerCount, static_cast<unsigned int>(requests.size())));

    std::atomic<std::size_t> nextIndex{ 0 };
    auto processIndex = [&](std::size_t index) {
        const AssetImportRequest &request = requests[index];
        AssetImportOutcome &outcome = outcomes[index];
        const std::string &assetId = outcome.assetId;
        auto previous = latest.find(assetId);

        if (mImpl->options.resumeSucceeded && previous != latest.end() &&
                previous->second.state == AssetImportState::Succeeded) {
            AssetImportOutcome resumed = OutcomeFromRecord(previous->second);
            resumed.assetId = assetId;
            resumed.path = request.path;
            resumed.skippedSucceeded = true;
            resumed.recovered = recoveredSet.find(assetId) != recoveredSet.end();
            outcome = std::move(resumed);
            if (mImpl->options.onOutcome) {
                try {
                    mImpl->options.onOutcome(outcome);
                } catch (...) {
                }
            }
            return;
        }

        int previousAttempts = previous == latest.end() ? 0 : previous->second.attempts;
        ImportCheckpointRecord runningRecord;
        runningRecord.assetId = assetId;
        runningRecord.path = request.path;
        runningRecord.state = AssetImportState::Running;
        runningRecord.attempts = previousAttempts + 1;
        mImpl->checkpoint.Append(runningRecord);
        outcome.attempts = runningRecord.attempts;

        AssetImportOutcome imported = mImpl->ImportAsset(request, mImpl->options.retainScenes);
        outcome.state = imported.state;
        outcome.error = std::move(imported.error);
        outcome.elapsedNanoseconds = imported.elapsedNanoseconds;
        outcome.metrics = std::move(imported.metrics);
        if (mImpl->options.retainScenes) {
            outcome.scene = std::move(imported.scene);
        }
        outcome.recovered = recoveredSet.find(assetId) != recoveredSet.end();

        ImportCheckpointRecord terminalRecord;
        terminalRecord.assetId = assetId;
        terminalRecord.path = request.path;
        terminalRecord.state = outcome.state;
        terminalRecord.attempts = outcome.attempts;
        terminalRecord.geometryHash = outcome.metrics.geometryHash;
        terminalRecord.collisionHash = outcome.metrics.collisionHash;
        terminalRecord.vertexCount = outcome.metrics.vertexCount;
        terminalRecord.triangleCount = outcome.metrics.triangleCount;
        terminalRecord.error = outcome.error;
        mImpl->checkpoint.Append(terminalRecord);

        if (mImpl->options.onOutcome) {
            try {
                mImpl->options.onOutcome(outcome);
            } catch (...) {
            }
        }
    };

    auto workerLoop = [&]() {
        while (!mImpl->canceled.load(std::memory_order_acquire)) {
            std::size_t index = nextIndex.fetch_add(1, std::memory_order_relaxed);
            if (index >= requests.size()) {
                break;
            }
            processIndex(index);
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (unsigned int index = 0; index < workerCount; ++index) {
        workers.emplace_back(workerLoop);
    }
    for (std::thread &worker : workers) {
        worker.join();
    }

    for (const AssetImportOutcome &outcome : outcomes) {
        if (outcome.state == AssetImportState::Succeeded) {
            report.succeeded += 1;
        } else if (outcome.state == AssetImportState::Failed) {
            report.failed += 1;
        } else {
            report.pending += 1;
        }
        if (outcome.skippedSucceeded) {
            report.skippedSucceeded += 1;
        }
    }

    report.outcomes = std::move(outcomes);
    report.elapsedNanoseconds = NowNanoseconds() - startedAt;
    if (mImpl->canceled.load(std::memory_order_acquire)) {
        report.status = AssetBatchStatus::Canceled;
    } else if (report.failed > 0) {
        report.status = AssetBatchStatus::HasFailures;
        report.error = "one or more assets failed";
    } else {
        report.status = AssetBatchStatus::Completed;
    }
    return report;
}

} // namespace Assimp
