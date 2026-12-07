#include <assimp/AssetDependencyImportRunner.h>

#include <assimp/Importer.hpp>

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

namespace Assimp {

AssetDependencyImportRunner::AssetDependencyImportRunner(Importer &importer)
    : m_importer(importer) {}

AssetImportRunResult AssetDependencyImportRunner::Run(AssetDependencyGraph &graph,
    const AssetImportRunOptions &options) {
    if (!graph.Report().resolved) {
        throw std::logic_error("AssetDependencyGraph::Resolve must be called before running imports");
    }

    const std::size_t nodeCount = graph.Nodes().size();
    std::vector<std::size_t> selected;

    if (!options.rootNodeIndices.empty()) {
        for (std::size_t nodeIndex : options.rootNodeIndices) {
            if (nodeIndex >= nodeCount) {
                throw std::out_of_range("Selected asset node index is out of range");
            }
            selected.push_back(nodeIndex);
        }
        std::sort(selected.begin(), selected.end());
        selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
    } else {
        for (const AssetDependencyNode &node : graph.Nodes()) {
            if (node.importable || node.kind == AssetNodeKind::Model || node.kind == AssetNodeKind::Asset) {
                selected.push_back(node.index);
            }
        }
    }

    std::vector<std::size_t> orderPosition(nodeCount, static_cast<std::size_t>(-1));
    for (std::size_t position = 0; position < graph.Report().loadOrder.size(); ++position) {
        orderPosition[graph.Report().loadOrder[position]] = position;
    }
    std::sort(selected.begin(), selected.end(), [&](std::size_t left, std::size_t right) {
        const std::size_t leftPosition = orderPosition[left] == static_cast<std::size_t>(-1) ? nodeCount : orderPosition[left];
        const std::size_t rightPosition = orderPosition[right] == static_cast<std::size_t>(-1) ? nodeCount : orderPosition[right];
        if (leftPosition != rightPosition) {
            return leftPosition < rightPosition;
        }
        return left < right;
    });

    AssetImportRunResult result;
    result.requested = selected.size();

    for (std::size_t nodeIndex : selected) {
        AssetDependencyNode &node = graph.Nodes()[nodeIndex];
        AssetImportOutcome outcome;
        outcome.nodeIndex = nodeIndex;
        outcome.id = node.id;
        outcome.path = node.path;
        outcome.plannedState = node.state;
        outcome.issue = node.issue;

        const bool plannedRunnable = node.state == AssetLoadState::Available ||
            node.state == AssetLoadState::Ready || node.state == AssetLoadState::Degraded ||
            node.state == AssetLoadState::Cycle;
        const bool policyAllowsState =
            (node.state != AssetLoadState::Degraded || options.importDegraded) &&
            (node.state != AssetLoadState::Cycle || options.importCyclic);

        if (!plannedRunnable || !policyAllowsState) {
            outcome.attempted = false;
            outcome.succeeded = false;
            outcome.finalState = AssetLoadState::Skipped;
            outcome.error = node.message.empty() ? "Asset was not ready for import" : node.message;
            result.outcomes.push_back(std::move(outcome));
            ++result.skipped;
            graph.MarkNodeLoadState(nodeIndex, AssetLoadState::Skipped, node.issue, outcome.error);
            continue;
        }

        outcome.attempted = true;
        outcome.degraded = node.state == AssetLoadState::Degraded;
        outcome.cyclic = node.state == AssetLoadState::Cycle;
        const std::string importPath = node.resolvedPath.empty() ? node.path : node.resolvedPath;

        try {
            const aiScene *importedScene = m_importer.ReadFile(importPath.c_str(), options.postProcessFlags);
            if (importedScene != nullptr) {
                outcome.scene = std::unique_ptr<aiScene>(m_importer.GetOrphanedScene());
                outcome.succeeded = outcome.scene != nullptr;
                outcome.finalState = outcome.succeeded ? AssetLoadState::Loaded : AssetLoadState::LoadFailed;
                if (outcome.succeeded) {
                    ++result.succeeded;
                    if (outcome.degraded) {
                        ++result.degradedSucceeded;
                    }
                    if (outcome.cyclic) {
                        ++result.cyclicSucceeded;
                    }
                    graph.MarkNodeLoadState(nodeIndex, AssetLoadState::Loaded,
                        AssetDependencyIssueKind::None, "Imported successfully");
                } else {
                    outcome.error = m_importer.GetErrorString();
                    if (outcome.error.empty()) {
                        outcome.error = "Importer returned a scene but no owned scene was available";
                    }
                    ++result.failed;
                    graph.MarkNodeLoadState(nodeIndex, AssetLoadState::LoadFailed,
                        AssetDependencyIssueKind::ImportFailed, outcome.error);
                }
            } else {
                outcome.succeeded = false;
                outcome.finalState = AssetLoadState::LoadFailed;
                outcome.error = m_importer.GetErrorString();
                if (outcome.error.empty()) {
                    outcome.error = "Importer returned no scene";
                }
                ++result.failed;
                graph.MarkNodeLoadState(nodeIndex, AssetLoadState::LoadFailed,
                    AssetDependencyIssueKind::ImportFailed, outcome.error);
            }
        } catch (const std::exception &exception) {
            outcome.succeeded = false;
            outcome.finalState = AssetLoadState::LoadFailed;
            outcome.error = exception.what();
            ++result.failed;
            graph.MarkNodeLoadState(nodeIndex, AssetLoadState::LoadFailed,
                AssetDependencyIssueKind::ImportFailed, outcome.error);
        } catch (...) {
            outcome.succeeded = false;
            outcome.finalState = AssetLoadState::LoadFailed;
            outcome.error = "Unknown exception during asset import";
            ++result.failed;
            graph.MarkNodeLoadState(nodeIndex, AssetLoadState::LoadFailed,
                AssetDependencyIssueKind::ImportFailed, outcome.error);
        }

        ++result.attempted;
        result.outcomes.push_back(std::move(outcome));

        if (options.stopOnFirstFailure && result.failed > 0) {
            break;
        }
    }

    result.completed = !options.stopOnFirstFailure || result.failed == 0;
    result.partialSuccess = result.succeeded > 0 &&
        (result.failed > 0 || result.skipped > 0 || result.degradedSucceeded > 0 ||
            result.cyclicSucceeded > 0);
    return result;
}

} // namespace Assimp
