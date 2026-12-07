#include <assimp/AssetDependencyGraph.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <exception>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#if defined(_WIN32)
#    include <windows.h>
#else
#    include <dirent.h>
#endif

namespace Assimp {

namespace {

std::string ToLowerAscii(std::string value) {
    for (char &character : value) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return value;
}

bool HasWindowsDrivePrefix(const std::string &path) {
    return path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':';
}

bool IsPathSeparator(char character) {
    return character == '/' || character == '\\';
}

std::string NormalizePath(std::string_view path) {
    std::string drive;
    std::size_t position = 0;
    if (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':') {
        drive = path.substr(0, 2);
        position = 2;
    }

    const bool rooted = position < path.size() && IsPathSeparator(path[position]);
    std::vector<std::string_view> parts;
    while (position < path.size()) {
        std::size_t separator = position;
        while (separator < path.size() && !IsPathSeparator(path[separator])) {
            ++separator;
        }
        const std::string_view part = path.substr(position, separator - position);
        position = separator + 1;

        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!rooted) {
                parts.push_back(std::string_view("..", 2));
            }
            continue;
        }
        parts.push_back(part);
    }

    std::string result = drive;
    if (rooted) {
        result.push_back('/');
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0 && (!result.empty() && result.back() != '/')) {
            result.push_back('/');
        }
        result.append(parts[i].data(), parts[i].size());
    }
    if (result.empty()) {
        return ".";
    }
    return result;
}

bool IsAbsolutePath(std::string_view path) {
    return !path.empty() && (path[0] == '/' ||
        (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':'));
}

std::string JoinPath(std::string_view base, std::string_view relative) {
    if (relative.empty()) {
        return NormalizePath(base);
    }
    if (IsAbsolutePath(relative)) {
        return NormalizePath(relative);
    }
    if (base.empty()) {
        return NormalizePath(relative);
    }
    std::string combined;
    combined.reserve(base.size() + relative.size() + 1);
    combined.append(base.data(), base.size());
    combined.push_back('/');
    combined.append(relative.data(), relative.size());
    return NormalizePath(combined);
}

std::string ApplyBaseDirectory(std::string_view baseDirectory, std::string_view path) {
    if (baseDirectory.empty()) {
        return NormalizePath(path);
    }
    if (IsAbsolutePath(path)) {
        return NormalizePath(path);
    }
    return JoinPath(baseDirectory, path);
}

std::string DirectoryName(std::string_view path) {
    const std::string normalized = NormalizePath(path);
    const std::size_t separator = normalized.find_last_of('/');
    if (separator == std::string::npos) {
        return ".";
    }
    if (separator == 0) {
        return "/";
    }
    return normalized.substr(0, separator);
}

std::string FileName(std::string_view path) {
    const std::string normalized = NormalizePath(path);
    const std::size_t separator = normalized.find_last_of('/');
    if (separator == std::string::npos) {
        return normalized;
    }
    return normalized.substr(separator + 1);
}

#if defined(_WIN32)
std::vector<std::string> ListDirectoryNative(const std::string &directory) {
    std::vector<std::string> entries;
    const int wideLength = MultiByteToWideChar(CP_UTF8, 0, directory.c_str(), -1, nullptr, 0);
    if (wideLength <= 1) {
        return entries;
    }
    std::wstring wideDirectory(static_cast<std::size_t>(wideLength - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, directory.c_str(), -1, wideDirectory.data(), wideLength);
    const std::wstring searchPattern = wideDirectory + L"\\*";

    WIN32_FIND_DATAW findData;
    HANDLE findHandle = FindFirstFileW(searchPattern.c_str(), &findData);
    if (findHandle == INVALID_HANDLE_VALUE) {
        return entries;
    }

    do {
        if (wcscmp(findData.cFileName, L".") == 0 || wcscmp(findData.cFileName, L"..") == 0) {
            continue;
        }
        const int utf8Length = WideCharToMultiByte(CP_UTF8, 0, findData.cFileName, -1, nullptr, 0, nullptr, nullptr);
        if (utf8Length > 1) {
            std::string name(static_cast<std::size_t>(utf8Length - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, findData.cFileName, -1, name.data(), utf8Length, nullptr, nullptr);
            entries.push_back(std::move(name));
        }
    } while (FindNextFileW(findHandle, &findData) != 0);

    FindClose(findHandle);
    return entries;
}
#else
std::vector<std::string> ListDirectoryNative(const std::string &directory) {
    std::vector<std::string> entries;
    DIR *directoryHandle = opendir(directory.c_str());
    if (directoryHandle == nullptr) {
        return entries;
    }
    while (dirent *entry = readdir(directoryHandle)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        entries.push_back(name);
    }
    closedir(directoryHandle);
    return entries;
}
#endif

struct CaseScanCache {
    const AssetDirectoryLister *lister = nullptr;
    std::unordered_map<std::string, std::vector<std::string>> entriesByDirectory;

    const std::vector<std::string> &Entries(const std::string &directory) {
        auto found = entriesByDirectory.find(directory);
        if (found != entriesByDirectory.end()) {
            return found->second;
        }
        std::vector<std::string> entries = lister && *lister ? (*lister)(directory) : ListDirectoryNative(directory);
        auto result = entriesByDirectory.emplace(directory, std::move(entries));
        return result.first->second;
    }
};

std::string FindCaseVariant(const std::string &requestedPath, CaseScanCache &cache) {
    const std::string normalized = NormalizePath(requestedPath);

    std::string currentDirectory;
    std::string remaining = normalized;
    if (HasWindowsDrivePrefix(normalized)) {
        currentDirectory = normalized.substr(0, 2) + "/";
        remaining = normalized.substr(3);
    } else if (!normalized.empty() && normalized[0] == '/') {
        currentDirectory = "/";
        remaining = normalized.substr(1);
    } else {
        currentDirectory = ".";
    }

    std::stringstream componentStream(remaining);
    std::string component;
    while (std::getline(componentStream, component, '/')) {
        if (component.empty() || component == ".") {
            continue;
        }
        if (component == "..") {
            currentDirectory = NormalizePath(JoinPath(currentDirectory, component));
            continue;
        }

        const std::vector<std::string> &entries = cache.Entries(currentDirectory);
        const std::string wantedComponent = ToLowerAscii(component);
        std::string exactMatch;
        std::vector<std::string> caseInsensitiveMatches;
        for (const std::string &entry : entries) {
            if (entry == component) {
                exactMatch = entry;
                break;
            }
            if (ToLowerAscii(entry) == wantedComponent) {
                caseInsensitiveMatches.push_back(entry);
            }
        }

        std::string resolvedComponent;
        if (!exactMatch.empty()) {
            resolvedComponent = exactMatch;
        } else if (caseInsensitiveMatches.size() == 1) {
            resolvedComponent = caseInsensitiveMatches.front();
        } else {
            return {};
        }
        currentDirectory = JoinPath(currentDirectory, resolvedComponent);
    }
    return NormalizePath(currentDirectory);
}

struct PathProbe {
    std::string requested;
    std::string resolved;
    bool exists = false;
    bool openable = false;
    bool caseCorrected = false;
    std::string openError;
};

class PathProbeCache {
public:
    PathProbeCache(IOSystem &io, const AssetDependencyResolveOptions &options)
        : m_io(io), m_options(options) {
        m_caseCache.lister = &options.listDirectory;
    }

    PathProbe Probe(const std::string &requestedPath) {
        const std::string key = NormalizePath(requestedPath);
        auto cached = m_probes.find(key);
        if (cached != m_probes.end()) {
            return cached->second;
        }

        PathProbe probe;
        probe.requested = requestedPath;
        probe.resolved = key;

        if (m_io.Exists(requestedPath.c_str())) {
            probe.exists = true;
        } else if (m_options.useCaseInsensitivePathFallback) {
            const std::string variant = FindCaseVariant(requestedPath, m_caseCache);
            if (!variant.empty() && m_io.Exists(variant.c_str())) {
                probe.exists = true;
                probe.resolved = variant;
                probe.caseCorrected = true;
            }
        }

        if (probe.exists) {
            if (m_options.probeOpenability) {
                IOStream *stream = m_io.Open(probe.resolved.c_str(), "rb");
                if (stream == nullptr) {
                    probe.openError = "Unable to open dependency file";
                } else {
                    probe.openable = true;
                    m_io.Close(stream);
                }
            } else {
                probe.openable = true;
            }
        }

        m_probes.emplace(key, probe);
        return probe;
    }

private:
    IOSystem &m_io;
    const AssetDependencyResolveOptions &m_options;
    CaseScanCache m_caseCache;
    std::unordered_map<std::string, PathProbe> m_probes;
};

AssetImpactLevel MaxImpact(AssetImpactLevel left, AssetImpactLevel right) {
    return static_cast<std::uint8_t>(left) >= static_cast<std::uint8_t>(right) ? left : right;
}

void AddUniqueIndex(std::vector<std::size_t> &indices, std::size_t index) {
    if (std::find(indices.begin(), indices.end(), index) == indices.end()) {
        indices.push_back(index);
    }
}

} // namespace

std::size_t AssetDependencyGraph::AddNode(AssetDependencyNode node) {
    node.index = m_nodes.size();
    if (!node.id.empty()) {
        if (m_nodeIds.find(node.id) != m_nodeIds.end()) {
            throw std::invalid_argument("Duplicate asset dependency node id: " + node.id);
        }
        m_nodeIds.emplace(node.id, node.index);
    }
    m_nodes.push_back(std::move(node));
    return node.index;
}

std::size_t AssetDependencyGraph::AddAsset(std::string id, std::string path,
    AssetNodeKind kind, bool importable) {
    if (id.empty()) {
        id = "asset_" + std::to_string(m_nodes.size() + 1);
    }
    AssetDependencyNode node;
    node.id = std::move(id);
    node.path = std::move(path);
    node.displayName = FileName(node.path);
    node.kind = kind;
    node.importable = importable;
    return AddNode(std::move(node));
}

std::size_t AssetDependencyGraph::AddDependency(std::size_t source, const std::string &reference,
    AssetDependencyRequirement requirement, const std::string &targetId, AssetNodeKind targetKind) {
    if (source >= m_nodes.size()) {
        throw std::out_of_range("Asset dependency source node is out of range");
    }

    std::size_t target = 0;
    if (!targetId.empty()) {
        auto existing = m_nodeIds.find(targetId);
        if (existing != m_nodeIds.end()) {
            target = existing->second;
        } else {
            AssetDependencyNode targetNode;
            targetNode.id = targetId;
            targetNode.path = JoinPath(DirectoryName(m_nodes[source].path), reference);
            targetNode.displayName = FileName(reference);
            targetNode.kind = targetKind;
            target = AddNode(std::move(targetNode));
        }
    } else {
        AssetDependencyNode targetNode;
        targetNode.id = "dependency_" + std::to_string(m_edges.size() + 1) + "_" + FileName(reference);
        targetNode.path = JoinPath(DirectoryName(m_nodes[source].path), reference);
        targetNode.displayName = FileName(reference);
        targetNode.kind = targetKind;
        target = AddNode(std::move(targetNode));
    }

    return AddEdge(source, target, requirement, reference);
}

std::size_t AssetDependencyGraph::AddEdge(std::size_t source, std::size_t target,
    AssetDependencyRequirement requirement, const std::string &reference) {
    if (source >= m_nodes.size() || target >= m_nodes.size()) {
        throw std::out_of_range("Asset dependency edge endpoint is out of range");
    }

    AssetDependencyEdge edge;
    edge.index = m_edges.size();
    edge.source = source;
    edge.target = target;
    edge.reference = reference;
    edge.requirement = requirement;
    m_edges.push_back(edge);

    const std::size_t edgeIndex = m_edges.size() - 1;
    m_nodes[source].outgoingEdges.push_back(edgeIndex);
    m_nodes[target].incomingEdges.push_back(edgeIndex);
    return edgeIndex;
}

std::size_t AssetDependencyGraph::FindNode(const std::string &id) const {
    auto found = m_nodeIds.find(id);
    return found == m_nodeIds.end() ? static_cast<std::size_t>(-1) : found->second;
}

std::size_t AssetDependencyGraph::FindNodeByPath(const std::string &path) const {
    const std::string normalized = NormalizePath(path);
    for (const AssetDependencyNode &node : m_nodes) {
        if (NormalizePath(node.path) == normalized || NormalizePath(node.resolvedPath) == normalized) {
            return node.index;
        }
    }
    return static_cast<std::size_t>(-1);
}

const AssetDependencyReport &AssetDependencyGraph::Resolve(IOSystem &io,
    const AssetDependencyResolveOptions &options) {
    const auto startedAt = std::chrono::steady_clock::now();

    for (AssetDependencyNode &node : m_nodes) {
        node.state = AssetLoadState::Pending;
        node.issue = AssetDependencyIssueKind::None;
        node.impact = AssetImpactLevel::None;
        node.message.clear();
        node.resolvedPath.clear();
        node.caseCorrected = false;
        node.impactingEdgeIndices.clear();
    }
    for (AssetDependencyEdge &edge : m_edges) {
        edge.state = AssetLoadState::Pending;
        edge.issue = AssetDependencyIssueKind::None;
        edge.impact = AssetImpactLevel::None;
        edge.message.clear();
        edge.resolvedPath.clear();
        edge.caseCorrected = false;
    }

    m_report = AssetDependencyReport();
    m_report.nodeCount = m_nodes.size();
    m_report.edgeCount = m_edges.size();
    for (const AssetDependencyEdge &edge : m_edges) {
        if (edge.requirement == AssetDependencyRequirement::Required) {
            ++m_report.requiredEdgeCount;
        } else {
            ++m_report.optionalEdgeCount;
        }
    }

    PathProbeCache probes(io, options);

    std::vector<PathProbe> nodeProbes(m_nodes.size());
    for (std::size_t i = 0; i < m_nodes.size(); ++i) {
        const std::string candidate = ApplyBaseDirectory(options.baseDirectory, m_nodes[i].path);
        nodeProbes[i] = probes.Probe(candidate);
        m_nodes[i].resolvedPath = nodeProbes[i].resolved;
    }

    std::vector<PathProbe> edgeProbes(m_edges.size());
    for (std::size_t i = 0; i < m_edges.size(); ++i) {
        const AssetDependencyEdge &edge = m_edges[i];
        std::string candidate;
        if (!edge.reference.empty()) {
            const std::string &sourcePath = m_nodes[edge.source].resolvedPath;
            candidate = JoinPath(DirectoryName(sourcePath), edge.reference);
        } else {
            candidate = m_nodes[edge.target].resolvedPath;
        }
        edgeProbes[i] = probes.Probe(candidate);
        m_edges[i].resolvedPath = edgeProbes[i].resolved;
    }

    for (std::size_t i = 0; i < m_nodes.size(); ++i) {
        AssetDependencyNode &node = m_nodes[i];
        const PathProbe &probe = nodeProbes[i];
        node.caseCorrected = probe.caseCorrected;

        if (!probe.exists) {
            node.state = AssetLoadState::Missing;
            node.issue = AssetDependencyIssueKind::Missing;
            node.message = "Missing dependency path: " + probe.requested;
            continue;
        }
        if (!probe.openable) {
            node.state = AssetLoadState::Corrupt;
            node.issue = AssetDependencyIssueKind::Corrupt;
            node.message = probe.openError;
            continue;
        }

        if (options.validator) {
            try {
                const AssetDependencyValidation validation = options.validator(node, io);
                if (!validation.valid) {
                    node.state = AssetLoadState::Corrupt;
                    node.issue = AssetDependencyIssueKind::Corrupt;
                    node.message = validation.error.empty() ? "Dependency content validation failed" : validation.error;
                    continue;
                }
            } catch (const std::exception &exception) {
                node.state = AssetLoadState::Corrupt;
                node.issue = AssetDependencyIssueKind::Corrupt;
                node.message = std::string("Dependency validator failed: ") + exception.what();
                continue;
            }
        }

        node.state = AssetLoadState::Available;
        if (probe.caseCorrected) {
            node.issue = AssetDependencyIssueKind::CaseCorrected;
            node.message = "Resolved path with different case: " + probe.resolved;
        }
    }

    for (std::size_t i = 0; i < m_edges.size(); ++i) {
        AssetDependencyEdge &edge = m_edges[i];
        const PathProbe &probe = edgeProbes[i];
        edge.caseCorrected = probe.caseCorrected;

        if (!probe.exists) {
            edge.state = AssetLoadState::Missing;
            edge.issue = AssetDependencyIssueKind::Missing;
            edge.message = "Missing dependency path: " + probe.requested;
            continue;
        }
        if (!probe.openable) {
            edge.state = AssetLoadState::Corrupt;
            edge.issue = AssetDependencyIssueKind::Corrupt;
            edge.message = probe.openError;
            continue;
        }

        const AssetDependencyNode &target = m_nodes[edge.target];
        if (target.state == AssetLoadState::Missing) {
            edge.state = AssetLoadState::Missing;
            edge.issue = AssetDependencyIssueKind::Missing;
            edge.message = target.message;
            continue;
        }
        if (target.state == AssetLoadState::Corrupt) {
            edge.state = AssetLoadState::Corrupt;
            edge.issue = AssetDependencyIssueKind::Corrupt;
            edge.message = target.message;
            continue;
        }

        edge.state = AssetLoadState::Available;
        if (probe.caseCorrected) {
            edge.issue = AssetDependencyIssueKind::CaseCorrected;
            edge.message = "Resolved path with different case: " + probe.resolved;
        }
    }

    const std::size_t nodeCount = m_nodes.size();
    std::vector<int> finishState(nodeCount, 0);
    std::vector<std::size_t> finishOrder;
    finishOrder.reserve(nodeCount);
    std::vector<std::pair<std::size_t, std::size_t>> dfsStack;

    for (std::size_t start = 0; start < nodeCount; ++start) {
        if (finishState[start] != 0) {
            continue;
        }
        dfsStack.clear();
        finishState[start] = 1;
        dfsStack.emplace_back(start, 0);

        while (!dfsStack.empty()) {
            const std::size_t node = dfsStack.back().first;
            std::size_t &nextEdge = dfsStack.back().second;
            if (nextEdge < m_nodes[node].outgoingEdges.size()) {
                const std::size_t edgeIndex = m_nodes[node].outgoingEdges[nextEdge++];
                const std::size_t target = m_edges[edgeIndex].target;
                if (finishState[target] == 0) {
                    finishState[target] = 1;
                    dfsStack.emplace_back(target, 0);
                }
            } else {
                finishState[node] = 2;
                finishOrder.push_back(node);
                dfsStack.pop_back();
            }
        }
    }

    std::vector<int> component(nodeCount, -1);
    std::vector<std::size_t> componentSize;
    std::vector<std::size_t> reverseStack;
    for (auto orderIt = finishOrder.rbegin(); orderIt != finishOrder.rend(); ++orderIt) {
        const std::size_t start = *orderIt;
        if (component[start] != -1) {
            continue;
        }
        const int componentId = static_cast<int>(componentSize.size());
        std::size_t size = 0;
        reverseStack.clear();
        component[start] = componentId;
        reverseStack.push_back(start);

        while (!reverseStack.empty()) {
            const std::size_t node = reverseStack.back();
            reverseStack.pop_back();
            ++size;
            for (std::size_t edgeIndex : m_nodes[node].incomingEdges) {
                const std::size_t source = m_edges[edgeIndex].source;
                if (component[source] == -1) {
                    component[source] = componentId;
                    reverseStack.push_back(source);
                }
            }
        }
        componentSize.push_back(size);
    }

    std::vector<char> cyclicComponent(componentSize.size(), false);
    std::vector<char> requiredCycleComponent(componentSize.size(), false);
    for (std::size_t componentId = 0; componentId < componentSize.size(); ++componentId) {
        if (componentSize[componentId] > 1) {
            cyclicComponent[componentId] = true;
        }
    }
    for (const AssetDependencyEdge &edge : m_edges) {
        if (edge.source == edge.target) {
            cyclicComponent[static_cast<std::size_t>(component[edge.source])] = true;
        }
    }
    for (const AssetDependencyEdge &edge : m_edges) {
        if (component[edge.source] == component[edge.target] &&
            edge.requirement == AssetDependencyRequirement::Required) {
            requiredCycleComponent[static_cast<std::size_t>(component[edge.source])] = true;
        }
    }

    std::vector<char> cyclicNode(nodeCount, false);
    for (std::size_t i = 0; i < nodeCount; ++i) {
        if (cyclicComponent[static_cast<std::size_t>(component[i])]) {
            cyclicNode[i] = true;
            m_report.cyclicNodeIndices.push_back(i);
        }
    }
    m_report.cycleNodeCount = m_report.cyclicNodeIndices.size();

    for (AssetDependencyEdge &edge : m_edges) {
        if (cyclicNode[edge.source] && cyclicNode[edge.target] &&
            component[edge.source] == component[edge.target]) {
            edge.state = AssetLoadState::Cycle;
            edge.issue = AssetDependencyIssueKind::Cycle;
            edge.impact = AssetImpactLevel::Cycle;
            edge.message = "Cyclic dependency detected in strongly connected component";
            ++m_report.cycleEdgeCount;
        }
    }

    std::vector<char> cycleAffected(nodeCount, false);
    std::queue<std::size_t> cycleQueue;
    for (std::size_t node : m_report.cyclicNodeIndices) {
        cycleAffected[node] = true;
        cycleQueue.push(node);
    }
    while (!cycleQueue.empty()) {
        const std::size_t node = cycleQueue.front();
        cycleQueue.pop();
        for (std::size_t edgeIndex : m_nodes[node].incomingEdges) {
            AssetDependencyEdge &edge = m_edges[edgeIndex];
            edge.impact = MaxImpact(edge.impact, AssetImpactLevel::Cycle);
            const std::size_t source = edge.source;
            if (!cycleAffected[source]) {
                cycleAffected[source] = true;
                cycleQueue.push(source);
            }
        }
    }

    std::vector<char> blocked(nodeCount, false);
    std::vector<char> degraded(nodeCount, false);
    std::queue<std::size_t> blockedQueue;
    std::queue<std::size_t> degradedQueue;

    for (std::size_t i = 0; i < nodeCount; ++i) {
        if (m_nodes[i].state == AssetLoadState::Missing || m_nodes[i].state == AssetLoadState::Corrupt) {
            blocked[i] = true;
            blockedQueue.push(i);
        }
    }

    if (options.blockRequiredCycles) {
        for (std::size_t node = 0; node < nodeCount; ++node) {
            const std::size_t componentId = static_cast<std::size_t>(component[node]);
            if (requiredCycleComponent[componentId] && !blocked[node]) {
                blocked[node] = true;
                blockedQueue.push(node);
            }
        }
    }

    while (!blockedQueue.empty()) {
        const std::size_t target = blockedQueue.front();
        blockedQueue.pop();

        for (std::size_t edgeIndex : m_nodes[target].incomingEdges) {
            AssetDependencyEdge &edge = m_edges[edgeIndex];
            const std::size_t source = edge.source;

            if (edge.requirement == AssetDependencyRequirement::Required) {
                edge.impact = MaxImpact(edge.impact, AssetImpactLevel::RequiredFailure);
                if (edge.state != AssetLoadState::Missing && edge.state != AssetLoadState::Corrupt &&
                    edge.state != AssetLoadState::Cycle) {
                    edge.state = AssetLoadState::Blocked;
                    if (edge.issue == AssetDependencyIssueKind::None ||
                        edge.issue == AssetDependencyIssueKind::CaseCorrected) {
                        edge.issue = AssetDependencyIssueKind::Blocked;
                    }
                    if (edge.message.empty()) {
                        edge.message = "Required dependency is unavailable or blocked";
                    }
                }
                if (!blocked[source]) {
                    blocked[source] = true;
                    blockedQueue.push(source);
                }
            } else {
                edge.impact = MaxImpact(edge.impact, AssetImpactLevel::OptionalDegradation);
                if (edge.state != AssetLoadState::Missing && edge.state != AssetLoadState::Corrupt) {
                    edge.state = AssetLoadState::Degraded;
                }
                if (!degraded[source]) {
                    degraded[source] = true;
                    degradedQueue.push(source);
                }
            }
        }
    }

    while (!degradedQueue.empty()) {
        const std::size_t affected = degradedQueue.front();
        degradedQueue.pop();
        for (std::size_t edgeIndex : m_nodes[affected].incomingEdges) {
            AssetDependencyEdge &edge = m_edges[edgeIndex];
            edge.impact = MaxImpact(edge.impact, AssetImpactLevel::OptionalDegradation);
            if (edge.state == AssetLoadState::Available || edge.state == AssetLoadState::Pending) {
                edge.state = AssetLoadState::Degraded;
            }
            const std::size_t source = edge.source;
            if (!degraded[source]) {
                degraded[source] = true;
                degradedQueue.push(source);
            }
        }
    }

    for (AssetDependencyEdge &edge : m_edges) {
        if (edge.impact == AssetImpactLevel::None &&
            (edge.state == AssetLoadState::Missing || edge.state == AssetLoadState::Corrupt)) {
            edge.impact = edge.requirement == AssetDependencyRequirement::Required
                ? AssetImpactLevel::RequiredFailure
                : AssetImpactLevel::OptionalDegradation;
        }
        if (edge.impact != AssetImpactLevel::None) {
            AddUniqueIndex(m_nodes[edge.source].impactingEdgeIndices, edge.index);
        }
    }

    for (std::size_t i = 0; i < nodeCount; ++i) {
        AssetDependencyNode &node = m_nodes[i];

        if (node.state == AssetLoadState::Missing || node.state == AssetLoadState::Corrupt) {
            node.impact = AssetImpactLevel::RequiredFailure;
        } else if (blocked[i]) {
            node.state = AssetLoadState::Blocked;
            node.issue = node.issue == AssetDependencyIssueKind::None
                ? AssetDependencyIssueKind::Blocked
                : node.issue;
            node.impact = AssetImpactLevel::RequiredFailure;
            if (node.message.empty()) {
                node.message = "Blocked by an unavailable required dependency";
            }
        } else if (cycleAffected[i]) {
            if (node.state == AssetLoadState::Available || node.state == AssetLoadState::Pending) {
                node.state = AssetLoadState::Cycle;
                node.issue = AssetDependencyIssueKind::Cycle;
                node.message = "Dependency cycle reaches this asset";
            }
            node.impact = MaxImpact(node.impact, AssetImpactLevel::Cycle);
        } else if (degraded[i]) {
            node.state = AssetLoadState::Degraded;
            node.impact = AssetImpactLevel::OptionalDegradation;
            if (node.message.empty()) {
                node.message = "Loaded with an optional dependency degraded";
            }
        }

        if (node.state == AssetLoadState::Available || node.state == AssetLoadState::Ready) {
            ++m_report.availableNodeCount;
        } else if (node.state == AssetLoadState::Missing) {
            ++m_report.missingNodeCount;
        } else if (node.state == AssetLoadState::Corrupt) {
            ++m_report.corruptNodeCount;
        } else if (node.state == AssetLoadState::Blocked) {
            ++m_report.blockedNodeCount;
        } else if (node.state == AssetLoadState::Degraded) {
            ++m_report.degradedNodeCount;
        }
    }

    for (const AssetDependencyEdge &edge : m_edges) {
        if (edge.state == AssetLoadState::Degraded) {
            ++m_report.degradedEdgeCount;
        }
        if (edge.requirement == AssetDependencyRequirement::Required &&
            (edge.state == AssetLoadState::Missing || edge.state == AssetLoadState::Corrupt ||
                edge.state == AssetLoadState::Blocked)) {
            m_report.hasBlockingFailures = true;
        }
    }
    for (const AssetDependencyNode &node : m_nodes) {
        if (node.importable &&
            (node.state == AssetLoadState::Missing || node.state == AssetLoadState::Corrupt ||
                node.state == AssetLoadState::Blocked)) {
            m_report.hasBlockingFailures = true;
        }
    }

    std::vector<std::size_t> remainingDependencies(nodeCount, 0);
    std::queue<std::size_t> orderQueue;
    for (std::size_t i = 0; i < nodeCount; ++i) {
        remainingDependencies[i] = m_nodes[i].outgoingEdges.size();
        if (remainingDependencies[i] == 0) {
            orderQueue.push(i);
        }
    }
    while (!orderQueue.empty()) {
        const std::size_t node = orderQueue.front();
        orderQueue.pop();
        m_report.loadOrder.push_back(node);
        for (std::size_t edgeIndex : m_nodes[node].incomingEdges) {
            const std::size_t source = m_edges[edgeIndex].source;
            if (remainingDependencies[source] > 0) {
                --remainingDependencies[source];
                if (remainingDependencies[source] == 0) {
                    orderQueue.push(source);
                }
            }
        }
    }
    for (std::size_t i = 0; i < nodeCount; ++i) {
        if (remainingDependencies[i] > 0) {
            m_report.loadOrder.push_back(i);
        }
    }

    for (std::size_t edgeIndex = 0; edgeIndex < m_edges.size(); ++edgeIndex) {
        const AssetDependencyEdge &edge = m_edges[edgeIndex];
        const bool recordIssue = edge.issue != AssetDependencyIssueKind::None ||
            edge.state == AssetLoadState::Missing || edge.state == AssetLoadState::Corrupt ||
            edge.state == AssetLoadState::Cycle || edge.state == AssetLoadState::Blocked ||
            edge.state == AssetLoadState::Degraded || edge.impact != AssetImpactLevel::None ||
            edge.caseCorrected;
        if (!recordIssue) {
            continue;
        }

        AssetDependencyIssueRecord record;
        record.edgeIndex = edge.index;
        record.sourceNode = edge.source;
        record.targetNode = edge.target;
        record.sourceId = m_nodes[edge.source].id;
        record.dependencyPath = !edge.resolvedPath.empty() ? edge.resolvedPath : edge.reference;
        record.requirement = edge.requirement;
        record.state = edge.state;
        record.issue = edge.issue;
        record.impact = edge.impact;
        record.message = edge.message;
        record.caseCorrected = edge.caseCorrected;
        m_report.issues.push_back(std::move(record));
    }

    for (std::size_t i = 0; i < nodeCount; ++i) {
        const AssetDependencyNode &node = m_nodes[i];
        const bool recordAnnotation = node.impact != AssetImpactLevel::None ||
            !node.impactingEdgeIndices.empty();
        if (!recordAnnotation) {
            continue;
        }

        AssetImpactAnnotation annotation;
        annotation.nodeIndex = i;
        annotation.nodeId = node.id;
        annotation.level = node.impact;
        annotation.edgeIndices = node.impactingEdgeIndices;
        for (std::size_t edgeIndex : annotation.edgeIndices) {
            const AssetDependencyEdge &edge = m_edges[edgeIndex];
            const AssetLoadState targetState = m_nodes[edge.target].state;
            if (targetState == AssetLoadState::Missing || targetState == AssetLoadState::Corrupt ||
                targetState == AssetLoadState::Blocked || targetState == AssetLoadState::Cycle) {
                AddUniqueIndex(annotation.blockingNodeIndices, edge.target);
            }
        }
        m_report.impacts.push_back(std::move(annotation));
    }

    m_report.resolutionTime = std::chrono::steady_clock::now() - startedAt;
    m_report.resolved = true;
    return m_report;
}

std::vector<std::size_t> AssetDependencyGraph::GetAffectedDependents(std::size_t nodeIndex) const {
    std::vector<std::size_t> result;
    if (nodeIndex >= m_nodes.size()) {
        return result;
    }
    std::vector<char> visited(m_nodes.size(), false);
    std::queue<std::size_t> queue;
    visited[nodeIndex] = true;
    queue.push(nodeIndex);
    while (!queue.empty()) {
        const std::size_t node = queue.front();
        queue.pop();
        result.push_back(node);
        for (std::size_t edgeIndex : m_nodes[node].incomingEdges) {
            const std::size_t dependent = m_edges[edgeIndex].source;
            if (!visited[dependent]) {
                visited[dependent] = true;
                queue.push(dependent);
            }
        }
    }
    return result;
}

std::vector<std::size_t> AssetDependencyGraph::GetDependencyClosure(std::size_t nodeIndex) const {
    std::vector<std::size_t> result;
    if (nodeIndex >= m_nodes.size()) {
        return result;
    }
    std::vector<char> visited(m_nodes.size(), false);
    std::queue<std::size_t> queue;
    visited[nodeIndex] = true;
    queue.push(nodeIndex);
    while (!queue.empty()) {
        const std::size_t node = queue.front();
        queue.pop();
        result.push_back(node);
        for (std::size_t edgeIndex : m_nodes[node].outgoingEdges) {
            const std::size_t dependency = m_edges[edgeIndex].target;
            if (!visited[dependency]) {
                visited[dependency] = true;
                queue.push(dependency);
            }
        }
    }
    return result;
}

bool AssetDependencyGraph::IsReadyForImport(std::size_t nodeIndex) const {
    if (nodeIndex >= m_nodes.size()) {
        return false;
    }
    switch (m_nodes[nodeIndex].state) {
    case AssetLoadState::Available:
    case AssetLoadState::Ready:
    case AssetLoadState::Degraded:
    case AssetLoadState::Cycle:
        return true;
    case AssetLoadState::Pending:
    case AssetLoadState::Missing:
    case AssetLoadState::Corrupt:
    case AssetLoadState::Blocked:
    case AssetLoadState::Loaded:
    case AssetLoadState::LoadFailed:
    case AssetLoadState::Skipped:
        return false;
    }
    return false;
}

void AssetDependencyGraph::MarkNodeLoadState(std::size_t nodeIndex, AssetLoadState state,
    AssetDependencyIssueKind issue, const std::string &message) {
    if (nodeIndex >= m_nodes.size()) {
        throw std::out_of_range("Asset dependency node index is out of range");
    }
    m_nodes[nodeIndex].state = state;
    m_nodes[nodeIndex].issue = issue;
    if (!message.empty()) {
        m_nodes[nodeIndex].message = message;
    }
}

const char *AssetDependencyGraph::RequirementToString(AssetDependencyRequirement requirement) {
    return requirement == AssetDependencyRequirement::Required ? "required" : "optional";
}

const char *AssetDependencyGraph::LoadStateToString(AssetLoadState state) {
    switch (state) {
    case AssetLoadState::Pending: return "pending";
    case AssetLoadState::Available: return "available";
    case AssetLoadState::Missing: return "missing";
    case AssetLoadState::Corrupt: return "corrupt";
    case AssetLoadState::Degraded: return "degraded";
    case AssetLoadState::Cycle: return "cycle";
    case AssetLoadState::Blocked: return "blocked";
    case AssetLoadState::Ready: return "ready";
    case AssetLoadState::Loaded: return "loaded";
    case AssetLoadState::LoadFailed: return "load_failed";
    case AssetLoadState::Skipped: return "skipped";
    }
    return "unknown";
}

const char *AssetDependencyGraph::IssueToString(AssetDependencyIssueKind issue) {
    switch (issue) {
    case AssetDependencyIssueKind::None: return "none";
    case AssetDependencyIssueKind::Missing: return "missing";
    case AssetDependencyIssueKind::Corrupt: return "corrupt";
    case AssetDependencyIssueKind::CaseCorrected: return "case_corrected";
    case AssetDependencyIssueKind::Cycle: return "cycle";
    case AssetDependencyIssueKind::Blocked: return "blocked";
    case AssetDependencyIssueKind::ImportFailed: return "import_failed";
    }
    return "unknown";
}

} // namespace Assimp
