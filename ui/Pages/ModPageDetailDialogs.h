#pragma once

// ModPage 安装选项弹窗构建工具(在 ModPageDetail.h 之后包含)。
// 仅在 ModPage 相关 cpp 的 implementation 命名空间内包含。

namespace {
    ProjectInfo parseProject(const std::string& source, const json& raw)
    {
        ProjectInfo p;
        if (source == "modrinth") {
            p.source = "modrinth";
            p.id = ccgsl::jget(raw, "project_id", std::string());
            p.title = ccgsl::jget(raw, "title", std::string());
            p.desc = ccgsl::jget(raw, "description", std::string());
            p.iconUrl = ccgsl::jget(raw, "icon_url", std::string());
            if (p.id.empty() || p.title.empty()) {
                p.id.clear();
            }
        } else if (source == "curseforge") {
            p.source = "curseforge";
            p.id = std::to_string(ccgsl::jget(raw, "id", 0LL));
            p.title = ccgsl::jget(raw, "name", std::string());
            p.desc = ccgsl::jget(raw, "summary", std::string());
            if (raw.contains("logo") && raw["logo"].is_object()) {
                p.iconUrl = ccgsl::jget(raw["logo"], "thumbnailUrl", std::string());
            }
            if (p.id == "0" || p.title.empty()) {
                p.id.clear();
            }
        } else {
            p.source = "hangar";
            // Hangar 项目键 = namespace.slug(搜索响应无顶层 slug 字段)。
            const json& ns = raw.contains("namespace") ? raw["namespace"] : json::object();
            p.slug = ccgsl::jget(ns, "slug", std::string());
            p.id = p.slug;
            p.title = ccgsl::jget(raw, "name", std::string());
            p.desc = ccgsl::jget(raw, "description", std::string());
            p.iconUrl = ccgsl::jget(raw, "avatarUrl", std::string());
            if (p.slug.empty() || p.title.empty()) {
                p.id.clear();
            }
        }
        return p;
    }

    // 安装选项弹窗的内容面板(模式切换/提示/自定义区/加载器选项)。
    StackPanel buildInstallDialogContent(const ProjectInfo& project, bool startCustom,
                                         const std::string& loaderDetected, int cfDetected,
                                         const std::string& mcDetected,
                                         const std::shared_ptr<InstallDialogState>& st)
    {
        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(480);

        ComboBox modeBox;
        modeBox.Items().Append(box_value(L"智能安装(推荐)"));
        modeBox.Items().Append(box_value(L"自定义安装"));
        modeBox.SelectedIndex(startCustom ? 1 : 0);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(modeBox, L"InstallModeBox");
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(modeBox, ccgsl::tr(L"安装模式"));
        panel.Children().Append(modeBox);

        std::wstring smartText = L"智能安装:游戏版本 ";
        smartText += mcDetected.empty() ? L"未检测到(将取最新适配版)" : ccgsl::utf8ToWide(mcDetected);
        smartText += L";加载器 ";
        smartText += loaderDetected.empty() ? L"未检测到" : ccgsl::utf8ToWide(loaderDetected);
        TextBlock tip;
        tip.Text(hstring(smartText));
        tip.Opacity(0.75);
        tip.TextWrapping(TextWrapping::Wrap);
        panel.Children().Append(tip);

        StackPanel custom;
        custom.Spacing(8);
        TextBlock gvLabel;
        gvLabel.Text(ccgsl::tr(L"游戏版本"));
        gvLabel.Opacity(0.7);
        custom.Children().Append(gvLabel);
        ComboBox gvBox;
        gvBox.MinWidth(430);
        gvBox.Items().Append(box_value(L"加载中…"));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(gvBox, L"InstallGameVersionBox");
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(gvBox, L"游戏版本");
        custom.Children().Append(gvBox);
        TextBlock ldLabel;
        ldLabel.Text(ccgsl::tr(L"加载器"));
        ldLabel.Opacity(0.7);
        custom.Children().Append(ldLabel);
        ComboBox loaderBox;
        loaderBox.MinWidth(430);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(loaderBox, L"InstallLoaderBox");
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(loaderBox, L"加载器");
        custom.Children().Append(loaderBox);
        TextBlock rvLabel;
        rvLabel.Text(ccgsl::tr(L"模组发布版本"));
        rvLabel.Opacity(0.7);
        custom.Children().Append(rvLabel);
        ComboBox verBox;
        verBox.MinWidth(430);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(verBox, L"InstallVersionBox");
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(verBox, L"模组发布版本");
        custom.Children().Append(verBox);
        TextBlock rvHint;
        rvHint.Text(ccgsl::tr(L"请先选择游戏版本与加载器,再选择发布版本。"));
        rvHint.Opacity(0.6);
        rvHint.TextWrapping(TextWrapping::Wrap);
        custom.Children().Append(rvHint);
        custom.Visibility(Visibility::Collapsed);
        panel.Children().Append(custom);

        modeBox.SelectionChanged([custom](IInspectable const& sender, SelectionChangedEventArgs const&) {
            const auto cb = sender.try_as<ComboBox>();
            if (!cb) return;
            custom.Visibility(cb.SelectedIndex() == 1 ? Visibility::Visible : Visibility::Collapsed);
        });
        if (startCustom) {
            custom.Visibility(Visibility::Visible); // SelectedIndex 在挂 handler 前已设,补一次显隐
        }

        // 加载器选项:单一来源(F-511)。改前这里按 project.source 写三份表,
        // 默认项判定又是三组裸字符串比较;现在表与判定都在
        // ccgsl::ui::loaderOptionsForSource()/isDefaultFor() 里(顺序/显示名不变)。
        {
            const std::vector<ccgsl::ui::LoaderOption> opts =
                ccgsl::ui::loaderOptionsForSource(project.source);
            int defIdx = -1;
            for (size_t i = 0; i < opts.size(); ++i) {
                loaderBox.Items().Append(box_value(hstring(opts[i].label)));
                st->loaderValues->push_back(opts[i]);
                if (opts[i].isDefaultFor(cfDetected, loaderDetected)) defIdx = (int)i;
            }
            if (defIdx < 0) defIdx = 0;
            loaderBox.SelectedIndex(defIdx);
        }

        st->modeBox = modeBox;
        st->gvBox = gvBox;
        st->loaderBox = loaderBox;
        st->verBox = verBox;
        st->rvHint = rvHint;
        st->custom = custom;
        return panel;
    }

    // 游戏版本列表(Modrinth 标签接口;Hangar 也用它,游戏版本通用)。
    void startGameVersionLoad(const winrt::weak_ref<winrt::CCGSL::implementation::ModPage>& weak,
                              const ProjectInfo& project, bool mcim,
                              const std::shared_ptr<InstallDialogState>& st,
                              const std::string& mcDetected)
    {
        std::wstring u;
        bool withKey = false;
        std::vector<std::pair<std::wstring, std::wstring>> headers;
        if (project.source == "curseforge") {
            const std::string base = mcim ? mcimCfBase() : std::string("https://api.curseforge.com");
            u = ccgsl::utf8ToWide(base + "/v1/minecraft/version?sortDescending=true");
            const std::string key = ccgsl::curseForgeApiKey();
            headers.push_back({ L"x-api-key", ccgsl::utf8ToWide(key) });
            withKey = true;
        } else {
            const std::string base = mcim ? mcimModrinthBase() : std::string("https://api.modrinth.com");
            u = ccgsl::utf8ToWide(base + "/v2/tag/game_version");
        }
        const auto fill = [weak, st, mcDetected](const json& v) {
            if (hasError(v)) return;
            std::vector<std::string> vers;
            if (v.is_array()) {
                for (const auto& e : v) {
                    if (e.is_object() && e.contains("version") && e["version"].is_string()) {
                        vers.push_back(e["version"].get<std::string>());
                    }
                }
            } else if (v.is_object() && v.contains("data") && v["data"].is_array()) {
                for (const auto& e : v["data"]) {
                    if (e.is_object() && e.contains("versionString")
                        && e["versionString"].is_string()) {
                        vers.push_back(e["versionString"].get<std::string>());
                    }
                }
            }
            if (vers.empty()) return;
            ccgsl::AppBus::instance().dispatch([weak, st, vers, mcDetected]() {
                if (const auto strong = weak.get()) {
                    try {
                        st->gvBox.Items().Clear();
                        int sel = -1;
                        int idx = 0;
                        if (!mcDetected.empty()) {
                            st->gvBox.Items().Append(box_value(hstring(ccgsl::utf8ToWide(
                                mcDetected) + L" (检测到)")));
                            sel = 0;
                            idx = 1;
                        }
                        for (const auto& s : vers) {
                            st->gvBox.Items().Append(box_value(H(s)));
                            if (sel < 0 && !mcDetected.empty() && s == mcDetected) sel = idx;
                            ++idx;
                        }
                        st->gvBox.SelectedIndex(sel >= 0 ? sel : 0);
                    } catch (...) {
                    }
                }
            });
        };
        if (withKey) {
            ccgsl::CCGSLDownloadApi::instance().fetchJsonHeaders(u, headers, fill);
        } else {
            ccgsl::CCGSLDownloadApi::instance().fetchJson(u, fill);
        }
    }

    // 发布版本列表:随游戏版本/加载器变化刷新;loadedKey 记录当前已加载的组合。
    std::function<void(bool)> makeVersionReloader(
        const winrt::weak_ref<winrt::CCGSL::implementation::ModPage>& weak,
        const ProjectInfo& project, bool mcim, const std::shared_ptr<InstallDialogState>& st)
    {
        return [weak, project, mcim, st](bool force) {
            if (st->gvBox.SelectedIndex() < 0 || st->loaderBox.SelectedIndex() < 0) {
                return;
            }
            std::wstring gvText(winrt::unbox_value<hstring>(st->gvBox.SelectedItem()));
            std::string mc = ccgsl::wideToUtf8(gvText);
            if (mc == "加载中…" || mc.empty()) {
                return; // 游戏版本列表尚未就绪,等回填触发的 SelectionChanged 再查询
            }
            // 去掉「(检测到)」后缀。
            const std::string mcSuffix = "\x20(检测到)";
            const size_t sufPos = mc.find(mcSuffix);
            if (sufPos != std::string::npos) {
                mc = mc.substr(0, sufPos);
            }
            // F-511:值走 LoaderOption(缓存键与查询串都用平台原样值 value)。
            const std::string loader = (*st->loaderValues)[st->loaderBox.SelectedIndex()].value;
            const std::string key = releaseListKey(project.source, project.id, mc, loader);
            if (!force && *st->loadedKey == key) {
                return;
            }
            *st->loadedKey = key;
            ccgsl::AppBus::instance().dispatch([st]() {
                try { st->rvHint.Text(ccgsl::tr(L"正在查询发布版本…")); } catch (...) {}
            });
            std::wstring u;
            bool withKey = false;
            std::vector<std::pair<std::wstring, std::wstring>> headers;
            if (project.source == "modrinth") {
                const std::string base = mcim ? mcimModrinthBase() : std::string("https://api.modrinth.com");
                std::string us = base + "/v2/project/" + urlEncode(project.id) + "/version?";
                us += "loaders=%5B%22" + loader + "%22%5D&";
                us += "game_versions=%5B%22" + urlEncode(mc) + "%22%5D";
                u = ccgsl::utf8ToWide(us);
            } else if (project.source == "curseforge") {
                const std::string base = mcim ? mcimCfBase() : std::string("https://api.curseforge.com");
                std::string us = base + "/v1/mods/" + project.id + "/files?pageSize=50&gameVersion="
                                 + urlEncode(mc) + "&modLoaderType=" + loader;
                u = ccgsl::utf8ToWide(us);
                const std::string k = ccgsl::curseForgeApiKey();
                headers.push_back({ L"x-api-key", ccgsl::utf8ToWide(k) });
                withKey = true;
            } else {
                u = ccgsl::utf8ToWide(
                    "https://hangar.papermc.io/api/v1/projects/" + urlEncode(project.slug)
                    + "/versions?limit=50&platform=" + loader);
            }
            const auto fill = [weak, project, st, key](const json& v) {
                if (hasError(v)) {
                    // MCIM 镜像对「无匹配版本」返回 404:等同空列表,
                    // 显示「该组合没有可用发布版本」而非网络错误。
                    const std::string err = v["__error"].get<std::string>();
                    if (err.find("404") != std::string::npos) {
                        const json emptyList = json::array();
                        // 走同一收尾逻辑(items 为空 → 提示无可用版本)。
                        const json& use = emptyList;
                        ccgsl::AppBus::instance().dispatch(
                            [weak, st, key, use]() {
                                if (const auto strong = weak.get()) {
                                    try {
                                        if (*st->loadedKey != key) return;
                                        st->verBox.Items().Clear();
                                        st->verKeys->clear();
                                        st->rvHint.Text(ccgsl::tr(L"该组合没有可用发布版本。"));
                                        strong->m_verList = use;
                                        strong->m_verListKey = key;
                                    } catch (...) {
                                    }
                                }
                            });
                        return;
                    }
                    ccgsl::AppBus::instance().dispatch([st]() {
                        try { st->rvHint.Text(ccgsl::tr(L"发布版本查询失败:请检查网络后重试。")); } catch (...) {}
                    });
                    return;
                }
                std::vector<std::pair<std::string, std::wstring>> items;
                if (project.source == "modrinth" && v.is_array()) {
                    for (const auto& e : v) {
                        if (!e.is_object()) continue;
                        const std::string vn = ccgsl::jget(e, "version_number", std::string());
                        if (vn.empty()) continue;
                        const std::string vt = ccgsl::jget(e, "version_type", std::string());
                        items.push_back({ vn, ccgsl::utf8ToWide(vn + " (" + vt + ")") });
                    }
                } else if (project.source == "curseforge" && v.is_object() && v.contains("data")
                           && v["data"].is_array()) {
                    for (const auto& f : v["data"]) {
                        if (!f.is_object()) continue;
                        const std::string dn = ccgsl::jget(f, "displayName", std::string());
                        if (dn.empty()) continue;
                        items.push_back({ dn, ccgsl::utf8ToWide(dn) });
                    }
                } else if (project.source == "hangar" && v.is_object() && v.contains("result")
                           && v["result"].is_array()) {
                    for (const auto& e : v["result"]) {
                        if (!e.is_object()) continue;
                        const std::string nm = ccgsl::jget(e, "name", std::string());
                        if (nm.empty()) continue;
                        items.push_back({ nm, ccgsl::utf8ToWide(nm) });
                    }
                }
                ccgsl::AppBus::instance().dispatch(
                    [weak, st, items, key, v]() {
                        if (const auto strong = weak.get()) {
                            try {
                                if (*st->loadedKey != key) return; // 组合已切换,丢弃过期响应
                                st->verBox.Items().Clear();
                                st->verKeys->clear();
                                for (const auto& it : items) {
                                    st->verBox.Items().Append(box_value(hstring(it.second)));
                                    st->verKeys->push_back(it.first);
                                }
                                if (!items.empty()) {
                                    st->verBox.SelectedIndex(0);
                                    st->rvHint.Text(hstring(L"共 " + std::to_wstring(items.size())
                                                        + L" 个发布版本"));
                                } else {
                                    st->rvHint.Text(ccgsl::tr(L"该组合没有可用发布版本。"));
                                }
                                // 缓存列表,下载时按版本号取直链。
                                strong->m_verList = v;
                                strong->m_verListKey = key;
                            } catch (...) {
                            }
                        }
                    });
            };
            if (withKey) {
                ccgsl::CCGSLDownloadApi::instance().fetchJsonHeaders(u, headers, fill);
            } else {
                ccgsl::CCGSLDownloadApi::instance().fetchJson(u, fill);
            }
        };
    }

} // namespace

