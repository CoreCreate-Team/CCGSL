#pragma once

#include "CCGSLAddonInstallPlan.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace ccgsl::addonplan {

struct Relation {
    std::string projectId, versionId;
    bool incompatible = false;
};

struct Release {
    AddonInstallFile file;
    bool compatible = false;
    bool stable = false;
    bool disabled = false;
    std::string installedName;
    std::vector<Relation> relations;
    std::string metadataError;
    std::string versionLabel;
    std::optional<std::pair<std::int64_t, int>> publishedUtc; // Unix seconds and fractional nanoseconds.
};

using Key = std::tuple<std::filesystem::path, std::string, std::string>;
using Pins = std::map<Key, std::string>;
inline Key key(const AddonInstallRequest& request)
{
    return {request.directory, request.source, request.projectId};
}

inline void checkCancel(const std::function<bool()>& cancelled)
{
    if (cancelled && cancelled()) throw std::runtime_error("已取消安装。");
}

inline bool preferredRelease(const Release& a, const Release& b)
{
    // A known date takes precedence over an unknown date within the same channel.
    // When both dates are equal or missing, keep the publisher's relative order.
    return std::tie(a.stable, a.publishedUtc) > std::tie(b.stable, b.publishedUtc);
}

inline const Release& choose(const AddonInstallRequest& request, const std::vector<Release>& releases)
{
    const Release* installed = nullptr;
    const Release* available = nullptr;
    for (const auto& release : releases) {
        if (!release.installedName.empty()) {
            if (release.disabled) throw std::runtime_error(request.title + " 已禁用，请先在服务器中确认是否启用。");
            if (installed && installed->installedName != release.installedName)
                throw std::runtime_error(request.title + " 已安装多个版本，请先处理重复文件。");
            // Multiple release records may describe the same artifact. Prefer the matching pin.
            if (!installed || release.file.versionId == request.versionId ||
                (request.versionId.empty() && !installed->compatible && release.compatible))
                installed = &release;
        }
        if (release.compatible && (request.versionId.empty() || request.versionId == release.file.versionId) &&
            !release.file.url.empty() && (!available || preferredRelease(release, *available)))
            available = &release;
    }
    if (installed && (!installed->compatible ||
        (!request.versionId.empty() && request.versionId != installed->file.versionId)))
        throw std::runtime_error(request.title + " 已装版本与所需版本不兼容，请先处理已有文件。");
    if (!installed && !available)
        throw std::runtime_error(request.title + " 没有适配当前服务器的可下载版本。");
    const auto& result = installed ? *installed : *available;
    if (!result.metadataError.empty()) throw std::runtime_error(request.title + "：" + result.metadataError);
    return result;
}

struct Selected {
    AddonInstallRequest request;
    AddonInstallFile file;
    std::vector<Key> required;
};

struct Exclusion {
    AddonInstallRequest request;
    std::string parent;
};

inline void recordPin(Pins& pins, const AddonInstallRequest& request, std::string& error)
{
    if (request.versionId.empty()) return;
    auto [it, inserted] = pins.emplace(key(request), request.versionId);
    if (!inserted && it->second != request.versionId)
        error = request.title + " 的版本要求冲突，请调整安装队列。";
}

// Lookup returns references to catalog entries owned by the caller for the whole plan.
template<class Catalog>
AddonInstallPlan resolve(const std::vector<AddonInstallRequest>& roots, Catalog& catalog,
                         const std::function<bool()>& cancelled)
{
    try {
        Pins pins;
        std::set<Key> rootKeys;
        for (const auto& root : roots) {
            rootKeys.insert(key(root));
            std::string error;
            recordPin(pins, root, error);
            if (!error.empty()) throw std::runtime_error(error);
        }
        // A sibling can supply a version pin after an unpinned dependency was explored.
        // Rebuild the reachable closure; dependencies of discarded versions must disappear.
        std::set<Pins> previous;
        for (unsigned pass = 0; pass < 32 && previous.insert(pins).second; ++pass) {
            Pins discovered;
            std::map<Key, Selected> selected;
            std::set<Key> attempted;
            std::vector<AddonInstallRequest> pending(roots);
            std::vector<Exclusion> exclusions;
            std::string error;
            for (size_t i = 0; i < pending.size(); ++i) {
                checkCancel(cancelled);
                auto request = pending[i];
                const auto k = key(request);
                recordPin(discovered, request, error);
                if (const auto it = pins.find(k); it != pins.end()) request.versionId = it->second;
                if (!attempted.insert(k).second) {
                    const auto seen = selected.find(k);
                    if (seen != selected.end() && (seen->second.request.gameVersion != request.gameVersion ||
                        seen->second.request.loader != request.loader || seen->second.request.cfLoader != request.cfLoader))
                        error = request.title + " 在同一服务器上选择了不同的游戏版本或加载器。";
                    continue;
                }
                if (attempted.size() > 512 || pending.size() > 8192)
                    throw std::runtime_error("依赖项过多。请将队列分批安装。");
                try {
                    const auto& release = choose(request, catalog.versions(request));
                    auto& node = selected[k];
                    node = {request, release.file, {}};
                    node.file.dependency = rootKeys.count(k) == 0;
                    node.file.installed = !release.installedName.empty();
                    if (node.file.installed) node.file.fileName = release.installedName;
                    for (const auto& dep : release.relations) {
                        auto child = request;
                        child.projectId = dep.projectId.empty() ? catalog.projectForVersion(request, dep.versionId) : dep.projectId;
                        child.versionId = dep.versionId;
                        child.slug.clear();
                        child.title = child.projectId;
                        if (dep.incompatible) {
                            exclusions.push_back({child, request.title});
                        } else {
                            node.required.push_back(key(child));
                            pending.push_back(std::move(child));
                        }
                    }
                } catch (const std::runtime_error& e) {
                    if (error.empty()) error = e.what();
                }
            }
            if (pins != discovered) {
                pins = std::move(discovered);
                continue;
            }
            if (!error.empty()) throw std::runtime_error(error);
            for (const auto& exclusion : exclusions) {
                checkCancel(cancelled);
                const auto& req = exclusion.request;
                const auto it = selected.find(key(req));
                bool conflict = it != selected.end() &&
                    (req.versionId.empty() || it->second.file.versionId == req.versionId);
                if (!conflict && catalog.hasLocal(req)) {
                    const auto& releases = catalog.versions(req, true);
                    conflict = std::any_of(releases.begin(), releases.end(), [&](const Release& r) {
                        return !r.disabled && !r.installedName.empty() &&
                               (req.versionId.empty() || r.file.versionId == req.versionId);
                    });
                }
                if (conflict) throw std::runtime_error(exclusion.parent + " 与 " + req.projectId + " 不兼容。");
            }
            AddonInstallPlan result;
            std::set<Key> visiting, emitted;
            const std::function<void(const Key&)> emit = [&](const Key& k) {
                if (emitted.count(k)) return;
                const auto& node = selected.at(k);
                if (!visiting.insert(k).second) throw std::runtime_error(node.file.title + " 的必需依赖项相互引用，无法确定安装顺序。");
                for (const auto& dependency : node.required) emit(dependency);
                visiting.erase(k);
                emitted.insert(k);
                result.files.push_back(node.file);
            };
            for (const auto& root : roots) emit(key(root));
            return result;
        }
        throw std::runtime_error("依赖项的版本要求冲突，请调整安装队列。");
    } catch (const std::exception& e) {
        return {{}, e.what()};
    }
}
} // namespace ccgsl::addonplan
