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
  contributors may be used to endorse or promote products derived
  from this software without specific prior written permission.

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

/** @file MaterialReferenceIntegrity.cpp
 *  @brief Bounded, thread-safe material reference integrity engine.
 *
 *  The implementation is a single linear scan followed by a bounded index
 *  analysis. All traversal is iterative (no recursion over reference
 *  chains), every container size is clamped by MaterialReferenceLimits and
 *  no mutable global state is used.
 */
#include <assimp/MaterialReferenceIntegrity.h>

#include <assimp/IOSystem.hpp>
#include <assimp/scene.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <exception>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace Assimp {

namespace {

constexpr uint32_t kInvalidIndex = std::numeric_limits<uint32_t>::max();
constexpr size_t kMaxRelatedLocations = 64;
constexpr size_t kMaxChainRenderHops = 64;
constexpr uint32_t kHardMaxSceneMaterials = 1000000u;
constexpr uint32_t kHardMaxPropertiesPerMaterial = 100000u;
constexpr uint32_t kHardMaxSceneTextures = 1000000u;

MaterialReferenceOptions ClampOptions(MaterialReferenceOptions options) {
    MaterialReferenceLimits &limits = options.limits;
    limits.maxIndexEntries = std::max<uint32_t>(1u, std::min<uint32_t>(limits.maxIndexEntries,
            MaterialReferenceLimits::kHardMaxIndexEntries));
    limits.maxChainDepth = std::max<uint32_t>(1u, std::min<uint32_t>(limits.maxChainDepth,
            MaterialReferenceLimits::kHardMaxChainDepth));
    limits.maxPathBytes = std::max<uint32_t>(1u, std::min<uint32_t>(limits.maxPathBytes,
            MaterialReferenceLimits::kHardMaxPathBytes));
    limits.maxIssues = std::max<uint32_t>(1u, std::min<uint32_t>(limits.maxIssues,
            MaterialReferenceLimits::kHardMaxIssues));
    return options;
}

/// Safe copy of an aiString that never trusts the possibly corrupted length
/// field: the inline data buffer is AI_MAXLEN bytes and always bounded by it.
std::string SafeAiString(const aiString &value) {
    const size_t len = strnlen(value.data, AI_MAXLEN);
    return std::string(value.data, len);
}

std::string BoundedString(std::string value, uint32_t maxBytes) {
    if (value.size() > maxBytes) {
        value.resize(maxBytes);
    }
    return value;
}

MaterialReferenceLocation BoundedLocation(MaterialReferenceLocation location, uint32_t maxBytes) {
    location.materialName = BoundedString(std::move(location.materialName), maxBytes);
    location.propertyKey = BoundedString(std::move(location.propertyKey), maxBytes);
    location.propertySemantic = BoundedString(std::move(location.propertySemantic), maxBytes);
    location.rawReference = BoundedString(std::move(location.rawReference), maxBytes);
    location.resolvedTarget = BoundedString(std::move(location.resolvedTarget), maxBytes);
    location.chainPath = BoundedString(std::move(location.chainPath), maxBytes * 4u);
    return location;
}

bool IsBlank(const std::string &value) {
    for (char c : value) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc != ' ' && uc != '\t' && uc != '\r' && uc != '\n' && uc != '\v' && uc != '\f') {
            return false;
        }
    }
    return true;
}

std::string SemanticName(unsigned int semantic) {
    const char *name = aiTextureTypeToString(static_cast<aiTextureType>(semantic));
    if (name != nullptr && name[0] != '\0') {
        return name;
    }
    return "type#" + std::to_string(semantic);
}

/// Decode an aiPTI_String material property directly from its serialized
/// layout ([uint32 length][bytes][NUL], mDataLength == length + 5).
/// All length and bounds checks happen before any byte is read, so a
/// corrupted property cannot drive an out-of-bounds access.
bool DecodeStringPropertyValue(const aiMaterialProperty *property, std::string &value) {
    value.clear();
    if (property == nullptr || property->mType != aiPTI_String || property->mData == nullptr) {
        return false;
    }
    if (property->mDataLength < 5u) {
        return false;
    }
    uint32_t length = 0;
    std::memcpy(&length, property->mData, sizeof(length));
    if (length > AI_MAXLEN - 1u) {
        return false;
    }
    if (static_cast<uint64_t>(length) + 5u != property->mDataLength) {
        return false;
    }
    if (property->mData[property->mDataLength - 1] != '\0') {
        return false;
    }
    value.assign(property->mData + 4, length);
    return true;
}

std::string DescribeLocation(const MaterialReferenceLocation &loc) {
    std::string result;
    if (loc.materialIndex != kInvalidIndex) {
        result += "material #" + std::to_string(loc.materialIndex);
        if (!loc.materialName.empty()) {
            result += " ('" + loc.materialName + "')";
        }
    }
    if (!loc.propertySemantic.empty()) {
        result += ", texture semantic=" + loc.propertySemantic;
        result += ", slot=" + std::to_string(loc.textureSlot);
    }
    if (!loc.rawReference.empty()) {
        result += ", stored reference='" + loc.rawReference + "'";
    }
    return result;
}

/// Split a path into lexical segments on both '/' and '\\'.
std::vector<std::string> SplitPathSegments(const std::string &path) {
    std::vector<std::string> segments;
    std::string current;
    for (char c : path) {
        if (c == '/' || c == '\\') {
            if (!current.empty()) {
                segments.push_back(current);
                current.clear();
            }
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        segments.push_back(current);
    }
    return segments;
}

/// Classify the root prefix of a path. Returns the prefix to prepend to the
/// normalized segment stack and whether the path is absolute.
std::string PathRootPrefix(const std::string &path, bool &absolute) {
    absolute = false;
    if (path.size() >= 2 && path[0] == '\\' && path[1] == '\\') {
        absolute = true;
        return "//";
    }
    if (!path.empty() && path[0] == '/') {
        absolute = true;
        return "/";
    }
    if (path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
        (path[2] == '/' || path[2] == '\\')) {
        absolute = true;
        return std::string(1, path[0]) + ":/";
    }
    if (path.size() >= 1 && path[0] == '\\') {
        absolute = true;
        return "/";
    }
    return {};
}

std::string JoinSegments(const std::vector<std::string> &segments, const std::string &root) {
    std::string result = root;
    for (size_t i = 0; i < segments.size(); ++i) {
        if (i != 0 && !result.empty() && result.back() != '/') {
            result.push_back('/');
        }
        result += segments[i];
    }
    if (result.empty()) {
        return ".";
    }
    return result;
}

/// True for the common asset case: a relative, slash-separated path with no
/// "." / ".." segments and no Windows drive/UNC/root prefix, and a clean
/// base directory. The normalization result is then a single concatenation.
bool IsSimpleRelativeReference(const std::string &raw, const std::string &baseDirectory) {
    if (raw.empty() || raw[0] == '/' || raw[0] == '\\') {
        return false;
    }
    if (raw.size() >= 2 && std::isalpha(static_cast<unsigned char>(raw[0])) && raw[1] == ':') {
        return false;
    }
    auto isDotSegment = [](const std::string &path, size_t start, size_t length) {
        if (length == 0) {
            return true; // empty segment (consecutive separators)
        }
        if (length == 1 && path[start] == '.') {
            return true;
        }
        if (length == 2 && path[start] == '.' && path[start + 1] == '.') {
            return true;
        }
        return false;
    };
    size_t segmentStart = 0;
    for (size_t i = 0; i <= raw.size(); ++i) {
        if (i == raw.size() || raw[i] == '/') {
            const size_t length = i - segmentStart;
            if (isDotSegment(raw, segmentStart, length)) {
                return false;
            }
            segmentStart = i + 1;
        } else if (raw[i] == '\\') {
            return false;
        }
    }
    if (baseDirectory.empty()) {
        return true;
    }
    if (baseDirectory.find('\\') != std::string::npos) {
        return false;
    }
    size_t baseStart = (baseDirectory.empty() || baseDirectory[0] != '/') ? 0 : 1;
    for (size_t i = baseStart; i <= baseDirectory.size(); ++i) {
        if (i == baseDirectory.size() || baseDirectory[i] == '/') {
            const size_t length = i - baseStart;
            if (isDotSegment(baseDirectory, baseStart, length)) {
                return false;
            }
            baseStart = i + 1;
        }
    }
    return true;
}

/// One indexed reference record. Indices (not pointers) are used so the
/// backing vector may reallocate freely.
struct RefRecord {
    MaterialReferenceLocation location;
    std::string edgeTarget;
    MaterialReferenceKind kind = MaterialReferenceKind::GraphLink;
    uint32_t nextSame = kInvalidIndex;
    uint32_t keySlot = kInvalidIndex;
};

/// Fixed-capacity open-addressing string index. The slot array is sized from
/// the caller's hard entry budget (load factor <= 0.5) and never grows, so the
/// index memory has a deterministic upper bound. Keys are owned once here.
class BoundedStringIndex {
public:
    struct Slot {
        std::string key;
        uint32_t firstRecord = kInvalidIndex;
        uint32_t tailRecord = kInvalidIndex;
        uint32_t count = 0;
        bool used = false;
    };

    explicit BoundedStringIndex(uint32_t maxEntries) {
        const uint64_t wanted = std::max<uint64_t>(16u, static_cast<uint64_t>(maxEntries) * 10u / 7u + 1u);
        uint32_t capacity = 16;
        while (capacity < wanted && capacity < (1u << 29)) {
            capacity <<= 1;
        }
        m_slots.resize(capacity);
        m_mask = capacity - 1u;
    }

    uint32_t Intern(std::string key) {
        const uint32_t slot = Probe(key);
        if (m_slots[slot].used) {
            return slot;
        }
        m_slots[slot].used = true;
        m_slots[slot].key = std::move(key);
        return slot;
    }

    uint32_t Find(const std::string &key) const {
        const uint32_t slot = Probe(key);
        return m_slots[slot].used ? slot : kInvalidIndex;
    }

    const std::vector<Slot> &Slots() const {
        return m_slots;
    }

    Slot &At(uint32_t slot) {
        return m_slots[slot];
    }

private:
    uint32_t Probe(const std::string &key) const {
        uint64_t hash = 1469598103934665603ULL; // FNV-1a 64-bit
        for (unsigned char character : key) {
            hash ^= static_cast<uint64_t>(character);
            hash *= 1099511628211ULL;
        }
        uint32_t slot = static_cast<uint32_t>(hash & m_mask);
        while (m_slots[slot].used && m_slots[slot].key != key) {
            slot = (slot + 1u) & m_mask;
        }
        return slot;
    }

    std::vector<Slot> m_slots;
    uint32_t m_mask = 0;
};

class ValidationEngine {
public:
    explicit ValidationEngine(MaterialReferenceOptions options)
            : m_options(ClampOptions(std::move(options))),
              m_index(m_options.limits.maxIndexEntries) {
        m_report.issues.reserve(std::min<uint32_t>(m_options.limits.maxIssues, 64u));
    }

    const MaterialReferenceOptions &Options() const {
        return m_options;
    }

    MaterialReferenceReport TakeReport() {
        FinalizeIssueCapMarker();
        return std::move(m_report);
    }

    void AddIssue(MaterialReferenceIssueKind kind, MaterialReferenceSeverity severity,
                  std::string message, const MaterialReferenceLocation &location,
                  std::vector<MaterialReferenceLocation> related = {}) {
        // Reserve the final slot for the ReportCapacityExceeded marker.
        if (m_report.issues.size() + 1 >= m_options.limits.maxIssues) {
            m_report.reportCapped = true;
            return;
        }
        MaterialReferenceIssue issue;
        issue.kind = kind;
        issue.severity = severity;
        issue.message = std::move(message);
        issue.location = BoundedLocation(location, m_options.limits.maxPathBytes);
        for (auto &peer : related) {
            issue.related.push_back(BoundedLocation(std::move(peer), m_options.limits.maxPathBytes));
        }
        m_report.issues.push_back(std::move(issue));
    }

    /// Insert a reference into the bounded index. Returns the record index or
    /// kInvalidIndex when the hard entry cap is reached.
    uint32_t AddRecord(MaterialReferenceLocation location, std::string key,
                       MaterialReferenceKind kind, std::string edgeTarget = {}) {
        if (m_records.size() >= m_options.limits.maxIndexEntries) {
            m_report.indexCapped = true;
            ++m_report.rejectedReferences;
            if (!m_capIssueEmitted) {
                m_capIssueEmitted = true;
                AddIssue(MaterialReferenceIssueKind::IndexCapacityExceeded,
                        MaterialReferenceSeverity::Error,
                        "Material reference index reached its hard cap of " +
                                std::to_string(m_options.limits.maxIndexEntries) +
                                " entries; additional references are counted but not indexed",
                        location);
            }
            return kInvalidIndex;
        }
        const uint32_t index = static_cast<uint32_t>(m_records.size());
        RefRecord record;
        record.location = BoundedLocation(std::move(location), m_options.limits.maxPathBytes);
        record.edgeTarget = BoundedString(std::move(edgeTarget), m_options.limits.maxPathBytes);
        record.kind = kind;
        const uint32_t slot = m_index.Intern(BoundedString(std::move(key), m_options.limits.maxPathBytes * 2u));
        record.keySlot = slot;
        m_records.push_back(std::move(record));

        BoundedStringIndex::Slot &group = m_index.At(slot);
        if (group.count == 0) {
            group.firstRecord = index;
            group.tailRecord = index;
        } else {
            m_records[group.tailRecord].nextSame = index;
            group.tailRecord = index;
        }
        ++group.count;
        m_report.referencesIndexed = static_cast<uint64_t>(m_records.size());
        return index;
    }

    const std::vector<RefRecord> &Records() const {
        return m_records;
    }

    /// Emit one DuplicateReference finding per normalized key with >1 site.
    void FinalizeDuplicates() {
        if (!m_options.detectDuplicates || !m_options.reportDuplicates) {
            return;
        }
        for (uint32_t i = 0; i < m_records.size(); ++i) {
            const BoundedStringIndex::Slot &group = m_index.Slots()[m_records[i].keySlot];
            if (!group.used || group.firstRecord != i || group.count < 2) {
                continue;
            }
            const uint32_t count = group.count;
            ++m_report.duplicateGroups;
            m_report.duplicateOccurrences += static_cast<uint64_t>(count - 1);

            std::vector<MaterialReferenceLocation> peers;
            uint32_t shown = 0;
            for (uint32_t j = i; j != kInvalidIndex && shown < kMaxRelatedLocations;
                 j = m_records[j].nextSame, ++shown) {
                if (j == i) {
                    continue;
                }
                peers.push_back(m_records[j].location);
            }

            const std::string &groupKey = m_index.Slots()[m_records[i].keySlot].key;
            std::string message = "Duplicate reference target '" + groupKey + "' is declared at " +
                    std::to_string(count) + " location(s): " + DescribeLocation(m_records[i].location);
            if (count > kMaxRelatedLocations + 1) {
                message += "; the report lists the first " + std::to_string(kMaxRelatedLocations) +
                        " peer location(s)";
            }
            AddIssue(MaterialReferenceIssueKind::DuplicateReference, m_options.duplicateSeverity,
                    std::move(message), m_records[i].location, std::move(peers));
        }
    }

    /// Iterative DFS over the functional reference graph (out-degree <= 1).
    void AnalyzeGraphCycles() {
        if (!m_options.detectCycles) {
            return;
        }
        const uint32_t nodeCount = static_cast<uint32_t>(m_records.size());
        std::vector<unsigned char> color(nodeCount, 0); // 0=unvisited, 1=on path, 2=done
        std::vector<int32_t> position(nodeCount, -1);

        auto edgeTargetIndex = [&](uint32_t node) -> uint32_t {
            const RefRecord &record = m_records[node];
            if (record.kind != MaterialReferenceKind::GraphLink || record.edgeTarget.empty()) {
                return kInvalidIndex;
            }
            const uint32_t slot = m_index.Find(record.edgeTarget);
            if (slot == kInvalidIndex) {
                return kInvalidIndex;
            }
            return m_index.Slots()[slot].firstRecord;
        };

        for (uint32_t start = 0; start < nodeCount; ++start) {
            if (color[start] != 0) {
                continue;
            }
            std::vector<uint32_t> path;
            uint32_t current = start;
            while (true) {
                if (color[current] == 2) {
                    for (uint32_t node : path) {
                        color[node] = 2;
                        position[node] = -1;
                    }
                    break;
                }
                if (color[current] == 1 && position[current] >= 0) {
                    const int cycleStart = position[current];
                    std::vector<MaterialReferenceLocation> cycleLocations;
                    std::string chainPath;
                    const uint32_t cycleLength = static_cast<uint32_t>(path.size() - static_cast<size_t>(cycleStart));
                    const size_t renderCount = std::min<size_t>(cycleLength, kMaxChainRenderHops);
                    for (size_t k = 0; k < renderCount; ++k) {
                        const uint32_t node = path[static_cast<size_t>(cycleStart) + k];
                        if (!chainPath.empty()) {
                            chainPath += " -> ";
                        }
                        chainPath += m_index.Slots()[m_records[node].keySlot].key;
                        if (cycleLocations.size() < kMaxRelatedLocations) {
                            cycleLocations.push_back(m_records[node].location);
                        }
                    }
                    if (cycleLength > renderCount) {
                        chainPath += " -> ... (" + std::to_string(cycleLength - renderCount) + " more)";
                    }
                    chainPath += " -> " + m_index.Slots()[m_records[current].keySlot].key;

                    MaterialReferenceLocation primary = m_records[current].location;
                    primary.chainPath = chainPath;
                    ++m_report.cycles;
                    AddIssue(MaterialReferenceIssueKind::CyclicReference,
                            MaterialReferenceSeverity::Error,
                            "Cyclic reference chain of length " + std::to_string(cycleLength) +
                                    " detected: " + chainPath,
                            primary, std::move(cycleLocations));

                    for (uint32_t node : path) {
                        color[node] = 2;
                        position[node] = -1;
                    }
                    break;
                }

                // Bound the walked chain depth before pushing another node.
                if (path.size() >= m_options.limits.maxChainDepth) {
                    std::string prefix;
                    const size_t renderCount = std::min(path.size(), kMaxChainRenderHops);
                    for (size_t k = 0; k < renderCount; ++k) {
                        if (!prefix.empty()) {
                            prefix += " -> ";
                        }
                        prefix += m_index.Slots()[m_records[path[k]].keySlot].key;
                    }
                    if (path.size() > renderCount) {
                        prefix += " -> ...";
                    }
                    prefix += " -> " + m_index.Slots()[m_records[current].keySlot].key;

                    MaterialReferenceLocation primary = m_records[current].location;
                    primary.chainPath = prefix;
                    ++m_report.chainTruncations;
                    AddIssue(MaterialReferenceIssueKind::ChainTooLong,
                            MaterialReferenceSeverity::Warning,
                            "Reference chain exceeds the depth cap of " +
                                    std::to_string(m_options.limits.maxChainDepth) + " links; walk stopped at: " + prefix,
                            primary);
                    for (uint32_t node : path) {
                        color[node] = 2;
                        position[node] = -1;
                    }
                    color[current] = 2;
                    break;
                }

                color[current] = 1;
                position[current] = static_cast<int32_t>(path.size());
                path.push_back(current);

                const uint32_t next = edgeTargetIndex(current);
                if (next == kInvalidIndex) {
                    for (uint32_t node : path) {
                        color[node] = 2;
                        position[node] = -1;
                    }
                    break;
                }
                current = next;
            }
        }
    }

    void RecordDanglingLinks() {
        for (const RefRecord &record : m_records) {
            if (record.kind != MaterialReferenceKind::GraphLink || record.edgeTarget.empty()) {
                continue;
            }
            if (m_index.Find(record.edgeTarget) == kInvalidIndex) {
                ++m_report.missingReferences;
                MaterialReferenceLocation location = record.location;
                location.resolvedTarget = record.edgeTarget;
                AddIssue(MaterialReferenceIssueKind::MissingReferenceTarget,
                        MaterialReferenceSeverity::Warning,
                        "Reference link '" + m_index.Slots()[record.keySlot].key + "' points at unknown node id '" +
                                record.edgeTarget + "'",
                        location);
            }
        }
    }

    MaterialReferenceReport &Report() {
        return m_report;
    }

private:
    void FinalizeIssueCapMarker() {
        if (m_report.reportCapped && m_report.issues.size() < m_options.limits.maxIssues) {
            MaterialReferenceIssue marker;
            marker.kind = MaterialReferenceIssueKind::ReportCapacityExceeded;
            marker.severity = MaterialReferenceSeverity::Error;
            marker.message = "Detailed issue limit (" + std::to_string(m_options.limits.maxIssues) +
                    ") reached; remaining findings are reflected in the report counters";
            m_report.issues.push_back(std::move(marker));
        }
    }

    MaterialReferenceOptions m_options;
    MaterialReferenceReport m_report;
    std::vector<RefRecord> m_records;
    BoundedStringIndex m_index;
    bool m_capIssueEmitted = false;
};

class IOSystemExistenceProbe final : public MaterialReferenceExistenceProbe {
public:
    explicit IOSystemExistenceProbe(IOSystem *io) : m_io(io) {}

    bool Exists(const std::string &resolvedPath) const override {
        if (m_io == nullptr) {
            return false;
        }
        return m_io->Exists(resolvedPath.c_str());
    }

private:
    IOSystem *m_io;
};

} // namespace

// ---------------------------------------------------------------------------
std::string NormalizeMaterialReferencePath(const std::string &raw, const std::string &baseDirectory) {
    const size_t rawBound = std::min(raw.size(), static_cast<size_t>(MaterialReferenceLimits::kHardMaxPathBytes));
    const std::string boundedRaw = raw.substr(0, rawBound);

    uint32_t embeddedIndex = 0;
    if (ParseEmbeddedMaterialReference(boundedRaw, embeddedIndex)) {
        return boundedRaw;
    }

    if (IsSimpleRelativeReference(boundedRaw, baseDirectory)) {
        std::string resolved;
        resolved.reserve(baseDirectory.size() + 1 + boundedRaw.size());
        resolved += baseDirectory;
        if (!baseDirectory.empty() && baseDirectory.back() != '/') {
            resolved.push_back('/');
        }
        resolved += boundedRaw;
        return resolved;
    }

    bool rawAbsolute = false;
    const std::string rawRoot = PathRootPrefix(boundedRaw, rawAbsolute);

    std::vector<std::string> segments;
    std::string root;

    if (rawAbsolute) {
        root = rawRoot;
        std::string body = boundedRaw;
        if (root == "//") {
            body = boundedRaw.substr(2);
        } else if (root.size() == 3 && root.back() == '/') {
            // Drive prefix "X:/" covers "X:\" and "X:/".
            body = boundedRaw.substr(3);
        } else if (root == "/") {
            body = boundedRaw.substr(1);
        }
        segments = SplitPathSegments(body);
    } else {
        bool baseAbsolute = false;
        root = PathRootPrefix(baseDirectory, baseAbsolute);
        if (baseAbsolute) {
            std::string baseBody = baseDirectory;
            if (root == "//") {
                baseBody = baseDirectory.substr(2);
            } else if (root.size() == 3 && root.back() == '/') {
                baseBody = baseDirectory.substr(3);
            } else if (root == "/") {
                baseBody = baseDirectory.substr(1);
            }
            segments = SplitPathSegments(baseBody);
        } else {
            segments = SplitPathSegments(baseDirectory);
        }
        const std::vector<std::string> rawSegments = SplitPathSegments(boundedRaw);
        segments.insert(segments.end(), rawSegments.begin(), rawSegments.end());
    }

    std::vector<std::string> normalized;
    for (const std::string &segment : segments) {
        if (segment.empty() || segment == ".") {
            continue;
        }
        if (segment == "..") {
            if (!normalized.empty() && normalized.back() != "..") {
                normalized.pop_back();
            } else if (root.empty()) {
                normalized.push_back("..");
            }
            // At an absolute root, ".." cannot escape.
            continue;
        }
        normalized.push_back(segment);
    }

    return JoinSegments(normalized, root);
}

// ---------------------------------------------------------------------------
bool ParseEmbeddedMaterialReference(const std::string &raw, uint32_t &embeddedIndex) {
    if (raw.size() < 2 || raw[0] != '*') {
        return false;
    }
    uint64_t value = 0;
    for (size_t i = 1; i < raw.size(); ++i) {
        const unsigned char digit = static_cast<unsigned char>(raw[i]);
        if (digit < '0' || digit > '9') {
            return false;
        }
        if (value > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
            return false;
        }
        value = value * 10u + static_cast<uint64_t>(digit - '0');
    }
    embeddedIndex = static_cast<uint32_t>(value);
    return true;
}

// ---------------------------------------------------------------------------
const char *MaterialReferenceIssueKindToString(MaterialReferenceIssueKind kind) {
    switch (kind) {
    case MaterialReferenceIssueKind::NoIssue:
        return "NoIssue";
    case MaterialReferenceIssueKind::MissingTexture:
        return "MissingTexture";
    case MaterialReferenceIssueKind::CyclicReference:
        return "CyclicReference";
    case MaterialReferenceIssueKind::DuplicateReference:
        return "DuplicateReference";
    case MaterialReferenceIssueKind::EmptyReference:
        return "EmptyReference";
    case MaterialReferenceIssueKind::MalformedReference:
        return "MalformedReference";
    case MaterialReferenceIssueKind::ChainTooLong:
        return "ChainTooLong";
    case MaterialReferenceIssueKind::IndexCapacityExceeded:
        return "IndexCapacityExceeded";
    case MaterialReferenceIssueKind::CorruptedAsset:
        return "CorruptedAsset";
    case MaterialReferenceIssueKind::ReportCapacityExceeded:
        return "ReportCapacityExceeded";
    case MaterialReferenceIssueKind::MissingReferenceTarget:
        return "MissingReferenceTarget";
    }
    return "UnknownIssue";
}

// ---------------------------------------------------------------------------
const char *MaterialReferenceSeverityToString(MaterialReferenceSeverity severity) {
    switch (severity) {
    case MaterialReferenceSeverity::Info:
        return "Info";
    case MaterialReferenceSeverity::Warning:
        return "Warning";
    case MaterialReferenceSeverity::Error:
        return "Error";
    }
    return "UnknownSeverity";
}

// ---------------------------------------------------------------------------
bool MaterialReferenceReport::AllResolved() const {
    for (const MaterialReferenceIssue &issue : issues) {
        if (issue.severity != MaterialReferenceSeverity::Info) {
            return false;
        }
    }
    return true;
}

bool MaterialReferenceReport::HasErrors() const {
    for (const MaterialReferenceIssue &issue : issues) {
        if (issue.severity == MaterialReferenceSeverity::Error) {
            return true;
        }
    }
    return false;
}

size_t MaterialReferenceReport::Count(MaterialReferenceIssueKind kind) const {
    size_t result = 0;
    for (const MaterialReferenceIssue &issue : issues) {
        if (issue.kind == kind) {
            ++result;
        }
    }
    return result;
}

const MaterialReferenceIssue *MaterialReferenceReport::Find(MaterialReferenceIssueKind kind) const {
    for (const MaterialReferenceIssue &issue : issues) {
        if (issue.kind == kind) {
            return &issue;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
MaterialReferenceReport ValidateMaterialReferences(const aiScene *scene,
        const MaterialReferenceOptions &options,
        const MaterialReferenceExistenceProbe *probe) {
    ValidationEngine engine(options);

    if (scene == nullptr) {
        engine.Report().corrupted = true;
        engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset, MaterialReferenceSeverity::Error,
                "Material reference validation rejected the scene: aiScene pointer is null",
                MaterialReferenceLocation{});
        return engine.TakeReport();
    }

    if (scene->mNumMaterials > kHardMaxSceneMaterials ||
        (scene->mNumMaterials > 0 && scene->mMaterials == nullptr)) {
        engine.Report().corrupted = true;
        MaterialReferenceLocation location;
        engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset, MaterialReferenceSeverity::Error,
                "Corrupted aiScene material array: mNumMaterials=" + std::to_string(scene->mNumMaterials) +
                        " but mMaterials is " + (scene->mMaterials == nullptr ? "null" : "present"),
                location);
        return engine.TakeReport();
    }

    const bool embeddedArrayConsistent =
            scene->mNumTextures <= kHardMaxSceneTextures &&
            (scene->mNumTextures == 0 || scene->mTextures != nullptr);
    if (!embeddedArrayConsistent) {
        engine.Report().corrupted = true;
        engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset, MaterialReferenceSeverity::Error,
                "Corrupted aiScene texture array: mNumTextures=" + std::to_string(scene->mNumTextures) +
                        " but mTextures is null",
                MaterialReferenceLocation{});
    }

    uint32_t ordinal = 0;
    for (uint32_t materialIndex = 0; materialIndex < scene->mNumMaterials; ++materialIndex) {
        const aiMaterial *material = scene->mMaterials[materialIndex];
        if (material == nullptr) {
            engine.Report().corrupted = true;
            MaterialReferenceLocation location;
            location.materialIndex = materialIndex;
            engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset, MaterialReferenceSeverity::Error,
                    "Corrupted aiScene: mMaterials[" + std::to_string(materialIndex) + "] is null",
                    location);
            continue;
        }

        MaterialReferenceLocation materialLocation;
        materialLocation.materialIndex = materialIndex;

        if (material->mNumProperties > kHardMaxPropertiesPerMaterial ||
            (material->mNumProperties > 0 && material->mProperties == nullptr)) {
            engine.Report().corrupted = true;
            MaterialReferenceLocation location = materialLocation;
            engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset, MaterialReferenceSeverity::Error,
                    "Corrupted material #" + std::to_string(materialIndex) +
                            " property array is inconsistent: mNumProperties=" +
                            std::to_string(material->mNumProperties),
                    location);
            continue;
        }

        for (uint32_t propertyIndex = 0; propertyIndex < material->mNumProperties; ++propertyIndex) {
            const aiMaterialProperty *property = material->mProperties[propertyIndex];
            if (property == nullptr) {
                engine.Report().corrupted = true;
                MaterialReferenceLocation location = materialLocation;
                engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset, MaterialReferenceSeverity::Error,
                        "Corrupted material #" + std::to_string(materialIndex) +
                                " property[" + std::to_string(propertyIndex) + "] is null",
                        location);
                continue;
            }

            // Bounded key classification without constructing a std::string for
            // the dozens of non-texture properties every material carries.
            const char *keyData = property->mKey.data;
            const bool isTextureKey =
                    std::strncmp(keyData, _AI_MATKEY_TEXTURE_BASE, AI_MAXLEN) == 0;
            const bool isNameKey =
                    std::strncmp(keyData, "?mat.name", AI_MAXLEN) == 0 ||
                    std::strncmp(keyData, "$mat.name", AI_MAXLEN) == 0;
            if (!isTextureKey) {
                if (materialLocation.materialName.empty() && isNameKey) {
                    std::string nameValue;
                    if (DecodeStringPropertyValue(property, nameValue)) {
                        materialLocation.materialName = nameValue;
                    }
                }
                continue;
            }
            const std::string key = SafeAiString(property->mKey);

            ++engine.Report().referencesSeen;

            MaterialReferenceLocation location = materialLocation;
            location.textureType = static_cast<aiTextureType>(property->mSemantic);
            location.textureSlot = property->mIndex;
            location.propertyKey = key;
            location.propertySemantic = SemanticName(property->mSemantic);
            location.ordinal = ordinal++;

            if (!DecodeStringPropertyValue(property, location.rawReference)) {
                engine.Report().corrupted = true;
                ++engine.Report().rejectedReferences;
                engine.AddIssue(MaterialReferenceIssueKind::MalformedReference,
                        MaterialReferenceSeverity::Warning,
                        "Texture reference at " + DescribeLocation(location) +
                                " has undecodable string property data",
                        location);
                continue;
            }

            if (location.rawReference.empty() || IsBlank(location.rawReference)) {
                ++engine.Report().rejectedReferences;
                engine.AddIssue(MaterialReferenceIssueKind::EmptyReference,
                        MaterialReferenceSeverity::Warning,
                        "Empty texture reference at " + DescribeLocation(location),
                        location);
                continue;
            }
            if (location.rawReference.size() > engine.Options().limits.maxPathBytes) {
                ++engine.Report().rejectedReferences;
                engine.AddIssue(MaterialReferenceIssueKind::MalformedReference,
                        MaterialReferenceSeverity::Warning,
                        "Texture reference at " + DescribeLocation(location) + " is " +
                                std::to_string(location.rawReference.size()) + " bytes, exceeding the cap of " +
                                std::to_string(engine.Options().limits.maxPathBytes) + " bytes",
                        location);
                continue;
            }

            uint32_t embeddedIndex = 0;
            if (ParseEmbeddedMaterialReference(location.rawReference, embeddedIndex)) {
                location.resolvedTarget = location.rawReference;
                bool resolved = false;
                if (engine.Options().checkEmbedded) {
                    resolved = embeddedArrayConsistent && embeddedIndex < scene->mNumTextures &&
                            scene->mTextures[embeddedIndex] != nullptr;
                } else {
                    resolved = true;
                }
                if (!resolved) {
                    ++engine.Report().missingReferences;
                    engine.AddIssue(MaterialReferenceIssueKind::MissingTexture,
                            MaterialReferenceSeverity::Warning,
                            "Missing embedded texture at " + DescribeLocation(location) + ": reference '" + location.rawReference +
                                    "' has no usable aiScene::mTextures[" + std::to_string(embeddedIndex) +
                                    "] (scene declares " + std::to_string(scene->mNumTextures) + " texture(s))",
                            location);
                }
                engine.AddRecord(std::move(location), "emb:" + std::to_string(embeddedIndex),
                        MaterialReferenceKind::EmbeddedTexture);
                continue;
            }

            std::string resolvedPath = NormalizeMaterialReferencePath(
                    location.rawReference, engine.Options().baseDirectory);
            location.resolvedTarget = resolvedPath;

            bool exists = true;
            if (probe != nullptr && engine.Options().checkFileSystem) {
                try {
                    exists = probe->Exists(resolvedPath);
                } catch (const std::exception &error) {
                    exists = false;
                    engine.Report().corrupted = true;
                    engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset,
                            MaterialReferenceSeverity::Error,
                            "Existence probe failed for '" + resolvedPath + "': " + error.what(),
                            location);
                } catch (...) {
                    exists = false;
                    engine.AddIssue(MaterialReferenceIssueKind::CorruptedAsset,
                            MaterialReferenceSeverity::Error,
                            "Existence probe failed for '" + resolvedPath + "'",
                            location);
                }
            }

            if (!exists) {
                ++engine.Report().missingReferences;
                engine.AddIssue(MaterialReferenceIssueKind::MissingTexture,
                        MaterialReferenceSeverity::Warning,
                        "Missing texture at " + DescribeLocation(location) + ": stored path '" + location.rawReference +
                                "' resolves to '" + resolvedPath + "' and no such target is available",
                        location);
            }

            std::string indexKey = "file:" + resolvedPath;
            engine.AddRecord(std::move(location), std::move(indexKey), MaterialReferenceKind::TextureFile);
        }
    }

    engine.FinalizeDuplicates();
    return engine.TakeReport();
}

// ---------------------------------------------------------------------------
MaterialReferenceReport ValidateMaterialReferencesWithIOSystem(const aiScene *scene,
        const std::string &baseDirectory, IOSystem *io, const MaterialReferenceOptions &options) {
    MaterialReferenceOptions resolvedOptions = options;
    resolvedOptions.baseDirectory = baseDirectory;
    IOSystemExistenceProbe probe(io);
    return ValidateMaterialReferences(scene, resolvedOptions, io != nullptr ? &probe : nullptr);
}

// ---------------------------------------------------------------------------
MaterialReferenceReport ValidateMaterialReferenceGraph(const MaterialReferenceGraphInput &graph) {
    ValidationEngine engine(graph.options);
    engine.Report().referencesSeen = static_cast<uint64_t>(graph.nodes.size());

    for (const MaterialReferenceNodeInput &node : graph.nodes) {
        MaterialReferenceLocation location = node.location;
        if (node.id.empty() || IsBlank(node.id)) {
            ++engine.Report().rejectedReferences;
            engine.AddIssue(MaterialReferenceIssueKind::EmptyReference, MaterialReferenceSeverity::Warning,
                    "Graph node with an empty id at " + DescribeLocation(location) + " was rejected",
                    location);
            continue;
        }
        if (node.id.size() > engine.Options().limits.maxPathBytes) {
            ++engine.Report().rejectedReferences;
            engine.AddIssue(MaterialReferenceIssueKind::MalformedReference, MaterialReferenceSeverity::Warning,
                    "Graph node id '" + BoundedString(node.id, 128) + "' exceeds the id length cap of " +
                            std::to_string(engine.Options().limits.maxPathBytes),
                    location);
            continue;
        }

        std::string edgeTarget = node.target;
        if (node.kind == MaterialReferenceKind::GraphLink && (node.target.empty() || IsBlank(node.target))) {
            ++engine.Report().rejectedReferences;
            engine.AddIssue(MaterialReferenceIssueKind::EmptyReference, MaterialReferenceSeverity::Warning,
                    "Graph link node '" + node.id + "' has an empty target",
                    location);
            edgeTarget.clear();
        } else if (node.target.size() > engine.Options().limits.maxPathBytes) {
            ++engine.Report().rejectedReferences;
            engine.AddIssue(MaterialReferenceIssueKind::MalformedReference, MaterialReferenceSeverity::Warning,
                    "Graph link target of node '" + node.id + "' exceeds the reference length cap",
                    location);
            edgeTarget.clear();
        }

        engine.AddRecord(location, node.id, node.kind, std::move(edgeTarget));
    }

    engine.RecordDanglingLinks();
    engine.AnalyzeGraphCycles();
    engine.FinalizeDuplicates();
    return engine.TakeReport();
}

} // namespace Assimp
