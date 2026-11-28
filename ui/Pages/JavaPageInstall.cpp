#include "pch.h"
#include "JavaPage.xaml.h"
#if __has_include("JavaPage.g.cpp")
#include "JavaPage.g.cpp"
#endif

#include "core/CCGSLCommon.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLDownloadApi.h"
#include "core/CCGSLDownloadTask.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJavaDetector.h"
#include "core/CCGSLJavaInstallPolicy.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLZipUtils.h"
#include "ui/AppBus.h"
#include "ui/CardUtils.h"
#include "ui/DialogUtils.h"

#include "nlohmann/json.hpp"

#include "ui/ActionGuard.h" // 取证埋点:JavaPageDetail.h 内的同步 HTTP 埋点需要它

#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include <atomic>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <mutex>
#include <vector>
#include <shellapi.h>
#include <stdexcept>
#include <winreg.h>

using json = nlohmann::json;

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Media;

namespace winrt::CCGSL::implementation
{
#include "JavaPageDetail.h"

    void JavaPage::StartInstall(const std::string& version)
    {
        if (m_installing) {
            StatusText().Text(ccgsl::tr(L"已有 Java 正在下载安装,请稍候…"));
            return;
        }
        if (m_source == "openlist") {
            return;
        }
        if (!BeginInstall()) return;
        const auto operation = m_installOperation;
        const auto weak = get_weak();
        if (m_source == "microsoft") {
            // Microsoft OpenJDK 直链(按系统架构自动选择)。
            const std::string arch = m_arch;
            const std::string name = "microsoft-jdk-" + version + "-windows-" + arch + ".zip";
            const std::string url = "https://aka.ms/download-jdk/" + name;
            StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"开始下载 ")) + name + " …"));
            StartDownload(url, name, version);
            return;
        }
        // Adoptium:查资产 API 自动选对应架构的 zip(无 zip 时回退安装包)。
        const std::string arch = m_arch;
        StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"正在查询 Adoptium Java ")) + version + ccgsl::wideToUtf8(ccgsl::trs(L" 的下载地址…"))));
        ccgsl::CCGSLDownloadApi::instance().fetchJson(
            ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"https://api.adoptium.net/v3/assets/latest/")) + version
                              + "/hotspot?os=windows&architecture=" + arch + "&image_type=jdk"),
            [weak, version, arch, operation](const json& v) {
                std::string link, name, err;
                if (hasError(v)) {
                    err = v["__error"].get<std::string>();
                } else if (v.is_array()) {
                    std::string installerLink, installerName;
                    for (const auto& bin : v) {
                        if (!bin.is_object()) {
                            continue;
                        }
                        const json& binData = bin.contains("binary") && bin["binary"].is_object()
                                                  ? bin["binary"] : json::object();
                        const json& pkg = binData.contains("package") && binData["package"].is_object()
                                              ? binData["package"] : json::object();
                        const std::string pkgName = ccgsl::jget(pkg, "name", std::string());
                        if (pkgName.empty()) {
                            continue;
                        }
                        const std::string pkgLink = ccgsl::jget(pkg, "link", std::string());
                        const std::string low = ccgsl::toLower(pkgName);
                        if (low.size() >= 4 && low.substr(low.size() - 4) == ".zip") {
                            link = pkgLink;
                            name = pkgName;
                            break;
                        }
                        if (installerLink.empty()
                            && (low.size() >= 4 && low.substr(low.size() - 4) == ".msi")) {
                            installerLink = pkgLink;
                            installerName = pkgName;
                        }
                    }
                    if (link.empty() && !installerLink.empty()) {
                        link = installerLink;
                        name = installerName;
                    }
                    if (link.empty()) {
                        err = "未找到 Windows " + arch + " 的安装包";
                    }
                } else {
                    err = "Adoptium 返回数据异常";
                }
                ccgsl::AppBus::instance().dispatch([weak, version, link, name, err, operation]() {
                    if (const auto strong = weak.get()) {
                        if (!err.empty()) {
                            strong->EndInstall(operation);
                            strong->StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"查询失败:")) + err));
                            strong->ShowResult(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"查询失败:")) + err));
                            return;
                        }
                        strong->StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"开始下载 ")) + name + " …"));
                        strong->StartDownload(link, name, version);
                    }
                });
            });
    }

    void JavaPage::LoadOpenlistCards()
    {
        OpenlistStatus().Text(ccgsl::tr(L"正在加载版本列表…"));
        const auto grid = OpenlistCardGrid();
        if (!grid) {
            return;
        }
        grid.Items().Clear();
        const auto weak = get_weak();
        ccgsl::CCGSLDownloadApi::instance().postJsonBody(
            L"https://openlist.coreyun.net/api/fs/list",
            json{ { "path", "/JAVA-JDK" }, { "page", 1 }, { "per_page", 200 }, { "refresh", false } },
            [weak, grid](const json& v) {
                struct Card { std::string dir; int ver = 0; };
                std::vector<Card> cards;
                if (!hasError(v) && v.contains("data") && v["data"].is_object()
                    && v["data"].contains("content") && v["data"]["content"].is_array()) {
                    for (const auto& e : v["data"]["content"]) {
                        if (!e.is_object() || !ccgsl::jget(e, "is_dir", false)) {
                            continue;
                        }
                        const std::string name = ccgsl::jget(e, "name", std::string());
                        if (ccgsl::toLower(name).rfind("jdk", 0) != 0) {
                            continue;
                        }
                        const std::string num = openlistVersion(name);
                        int ver = 0;
                        try {
                            ver = std::stoi(num);
                        } catch (...) {
                        }
                        if (ver > 0) {
                            cards.push_back({ name, ver });
                        }
                    }
                }
                std::stable_sort(cards.begin(), cards.end(),
                                 [](const Card& a, const Card& b) { return a.ver > b.ver; });
                ccgsl::AppBus::instance().dispatch([weak, grid, cards]() {
                    if (const auto strong = weak.get()) {
                        grid.Items().Clear();
                        for (const auto& c : cards) {
                            const std::string dirName = c.dir;
                            const auto onInstall = [weak, dirName]() {
                                if (const auto s = weak.get()) {
                                    s->ResolveOpenlistAndInstall(dirName);
                                }
                            };
                            strong->AppendJavaCard(
                                { grid, hstring(L"Java " + std::to_wstring(c.ver)),
                                hstring(ccgsl::trs(L"芯创云 · Windows 自动选择 · 点击下载安装并配置 PATH")),
                                hstring(ccgsl::trs(L"下载安装 OpenList Java ") + std::to_wstring(c.ver)),
                                onInstall });
                        }
                        strong->OpenlistStatus().Text(hstring(
                            ccgsl::trs(L"共 ") + std::to_wstring(cards.size())
                            + ccgsl::trs(L" 个版本(点击卡片一键下载安装)")));
                    }
                });
            });
    }

    void JavaPage::ResolveOpenlistAndInstall(const std::string& dirName)
    {
        if (m_installing) {
            StatusText().Text(ccgsl::tr(L"已有 Java 正在下载安装,请稍候…"));
            return;
        }
        if (!BeginInstall()) return;
        const auto operation = m_installOperation;
        StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"正在解析 ")) + dirName + ccgsl::wideToUtf8(ccgsl::trs(L" 的下载地址…"))));
        const auto weak = get_weak();
        const std::string verDir = "/JAVA-JDK/" + dirName;
        ccgsl::CCGSLDownloadApi::instance().postJsonBody(
            L"https://openlist.coreyun.net/api/fs/list",
            json{ { "path", verDir }, { "page", 1 }, { "per_page", 200 }, { "refresh", false } },
            [weak, verDir, dirName, operation](const json& v) {
                std::string platDir;
                std::string platFallback;
                if (!hasError(v) && v.contains("data") && v["data"].is_object()
                    && v["data"].contains("content") && v["data"]["content"].is_array()) {
                    for (const auto& e : v["data"]["content"]) {
                        if (!e.is_object() || !ccgsl::jget(e, "is_dir", false)) {
                            continue;
                        }
                        const std::string name = ccgsl::jget(e, "name", std::string());
                        const std::string low = ccgsl::toLower(name);
                        if (low.find("windows") == std::string::npos) {
                            continue;
                        }
                        if (low.find("x64") != std::string::npos || low.find("amd64") != std::string::npos
                            || low.find("x86_64") != std::string::npos) {
                            platDir = name;
                        } else if (low.find("64") != std::string::npos && platFallback.empty()) {
                            platFallback = name; // aarch64 等仅作备选
                        } else if (low.find("x86") != std::string::npos && platFallback.empty()) {
                            platFallback = name;
                        }
                    }
                }
                if (platDir.empty()) {
                    platDir = platFallback;
                }
                ccgsl::AppBus::instance().dispatch([weak, verDir, dirName, platDir, operation]() {
                    if (const auto strong = weak.get()) {
                        if (platDir.empty()) {
                            strong->EndInstall(operation);
                            strong->StatusText().Text(ccgsl::tr(L"未找到 Windows 平台目录,请点击「打开网页」手动下载。"));
                            strong->ShowResult(L"未找到 Windows 平台目录,请点击「打开网页」手动下载。");
                            return;
                        }
                        strong->PickOpenlistFile(verDir + "/" + platDir, dirName);
                    }
                });
            });
    }

    void JavaPage::PickOpenlistFile(const std::string& platPath, const std::string& dirName)
    {
        const auto weak = get_weak();
        const auto operation = m_installOperation;
        ccgsl::CCGSLDownloadApi::instance().postJsonBody(
            L"https://openlist.coreyun.net/api/fs/list",
            json{ { "path", platPath }, { "page", 1 }, { "per_page", 200 }, { "refresh", false } },
            [weak, platPath, dirName, operation](const json& v) {
                std::vector<std::pair<std::string, long long>> zips;
                std::vector<std::pair<std::string, long long>> others;
                if (!hasError(v) && v.contains("data") && v["data"].is_object()
                    && v["data"].contains("content") && v["data"]["content"].is_array()) {
                    for (const auto& e : v["data"]["content"]) {
                        if (!e.is_object() || ccgsl::jget(e, "is_dir", false)) {
                            continue;
                        }
                        const std::string name = ccgsl::jget(e, "name", std::string());
                        if (name.empty()) {
                            continue;
                        }
                        const long long size = ccgsl::jget(e, "size", 0LL);
                        const std::string low = ccgsl::toLower(name);
                        if (low.size() >= 4 && low.substr(low.size() - 4) == ".zip") {
                            zips.push_back({ name, size });
                        } else {
                            others.push_back({ name, size });
                        }
                    }
                }
                std::stable_sort(zips.begin(), zips.end());
                std::stable_sort(others.begin(), others.end());
                std::string pick;
                long long pickSize = -1;
                if (!zips.empty()) {
                    pick = zips.back().first;
                    pickSize = zips.back().second;
                } else if (!others.empty()) {
                    pick = others.back().first;
                    pickSize = others.back().second;
                }
                ccgsl::AppBus::instance().dispatch([weak, platPath, dirName, pick, pickSize, operation]() {
                    if (const auto strong = weak.get()) {
                        if (pick.empty()) {
                            strong->EndInstall(operation);
                            strong->StatusText().Text(ccgsl::tr(L"目录为空,请点击「打开网页」手动下载。"));
                            strong->ShowResult(L"目录为空,请点击「打开网页」手动下载。");
                            return;
                        }
                        ccgsl::CCGSLDownloadApi::instance().postJsonBody(
                            L"https://openlist.coreyun.net/api/fs/get",
                            json{ { "path", platPath + "/" + pick }, { "password", "" } },
                            [weak, pick, pickSize, dirName, operation](const json& g) {
                                std::string raw, err;
                                if (hasError(g)) {
                                    err = g["__error"].get<std::string>();
                                } else if (g.contains("data") && g["data"].is_object()) {
                                    raw = ccgsl::jget(g["data"], "raw_url", std::string());
                                }
                                if (raw.empty() && err.empty()) {
                                    err = "未取得下载地址";
                                }
                                ccgsl::AppBus::instance().dispatch([weak, raw, err, pick, pickSize, dirName, operation]() {
                                    if (const auto s = weak.get()) {
                                        if (!err.empty()) {
                                            s->EndInstall(operation);
                                            s->StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"获取下载地址失败:")) + err));
                                            s->ShowResult(ccgsl::utf8ToWide(ccgsl::wideToUtf8(ccgsl::trs(L"获取下载地址失败:")) + err));
                                            return;
                                        }
                                        s->StatusText().Text(H(ccgsl::wideToUtf8(ccgsl::trs(L"开始下载 ")) + pick));
                                        s->StartDownload(raw, pick, openlistVersion(dirName), pickSize);
                                    }
                                });
                            });
                    }
                });
            });
    }

}

