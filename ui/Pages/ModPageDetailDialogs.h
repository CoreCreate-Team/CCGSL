#pragma once

// ModPage 安装选项弹窗构建工具(在 ModPageDetail.h 之后包含)。
// 仅在 ModPage 相关 cpp 的 implementation 命名空间内包含。

namespace {
    bool hangarProxy(const std::string& loader)
    {
        return loader == "VELOCITY" || loader == "WATERFALL";
    }

    std::string selectedGameVersion(const std::shared_ptr<InstallDialogState>& st)
    {
        if (st->proxyVersion.Visibility() == Visibility::Visible)
            return ccgsl::wideToUtf8(st->proxyVersion.Text().c_str());
        if (st->gvBox.SelectedIndex() < 0) return {};
        auto mc = ccgsl::wideToUtf8(unbox_value<hstring>(st->gvBox.SelectedItem()).c_str());
        return mc == "加载中…" ? std::string{} : mc.substr(0, mc.find(" (检测到)"));
    }

    // 安装选项弹窗的内容面板(模式切换/提示/自定义区/加载器选项)。
    StackPanel buildInstallDialogContent(const ProjectInfo& project, bool startCustom,
                                         const std::string& loaderDetected, int cfDetected,
                                         const std::string& mcDetected,
                                         const std::shared_ptr<InstallDialogState>& st)
    {
        StackPanel panel;
        panel.Spacing(10);
        panel.HorizontalAlignment(HorizontalAlignment::Stretch);

        ComboBox modeBox;
        modeBox.Items().Append(box_value(L"智能安装(推荐)"));
        modeBox.Items().Append(box_value(L"自定义安装"));
        modeBox.SelectedIndex(startCustom ? 1 : 0);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(modeBox, L"InstallModeBox");
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(modeBox, ccgsl::tr(L"安装模式"));
        panel.Children().Append(modeBox);

        std::wstring smartText = L"智能安装:游戏版本 ";
        smartText += mcDetected.empty() ? L"未检测到，请选择版本" : ccgsl::utf8ToWide(mcDetected);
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
        gvBox.HorizontalAlignment(HorizontalAlignment::Stretch);
        gvBox.Items().Append(box_value(L"加载中…"));
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(gvBox, L"InstallGameVersionBox");
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(gvBox, L"游戏版本");
        custom.Children().Append(gvBox);
        TextBlock ldLabel;
        ldLabel.Text(ccgsl::tr(L"加载器"));
        ldLabel.Opacity(0.7);
        custom.Children().Append(ldLabel);
        ComboBox loaderBox;
        loaderBox.HorizontalAlignment(HorizontalAlignment::Stretch);
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(loaderBox, L"InstallLoaderBox");
        Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(loaderBox, L"加载器");
        custom.Children().Append(loaderBox);
        TextBox proxyVersion;
        proxyVersion.Header(box_value(ccgsl::tr(L"代理软件版本")));
        proxyVersion.Visibility(Visibility::Collapsed);
        custom.Children().Append(proxyVersion);
        TextBlock rvLabel;
        rvLabel.Text(ccgsl::tr(L"模组发布版本"));
        rvLabel.Opacity(0.7);
        custom.Children().Append(rvLabel);
        ComboBox verBox;
        verBox.HorizontalAlignment(HorizontalAlignment::Stretch);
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

        modeBox.SelectionChanged([custom](winrt::Windows::Foundation::IInspectable const& sender, SelectionChangedEventArgs const&) {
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
            auto opts =
                ccgsl::ui::loaderOptionsForSource(project.source);
            if (project.source == "curseforge" && (project.kind == "plugin" ||
                (cfDetected == 0 && !loaderDetected.empty()))) {
                opts = {{ccgsl::ui::LoaderVocab::CurseForge, "0", L"Bukkit 插件"}};
            }
            // Once the server loader is known, custom mode selects a release for that loader.
            if (!loaderDetected.empty()) {
                std::string value = loaderDetected;
                if (project.source == "curseforge") value = std::to_string(cfDetected);
                const auto found = std::find_if(opts.begin(), opts.end(), [&](const auto& option) {
                    return option.value == value;
                });
                if (found != opts.end()) opts = {*found};
                else opts = {{ccgsl::ui::loaderVocabForSource(project.source), value, ccgsl::utf8ToWide(value)}};
            }
            int defIdx = -1;
            for (size_t i = 0; i < opts.size(); ++i) {
                loaderBox.Items().Append(box_value(hstring(opts[i].label)));
                st->loaderValues->push_back(opts[i]);
                if (opts[i].isDefaultFor(cfDetected, loaderDetected)) defIdx = (int)i;
            }
            if (defIdx < 0) defIdx = 0;
            loaderBox.SelectedIndex(defIdx);
        }

        const auto showVersion = [gvBox, gvLabel, proxyVersion, source = project.source,
                                  options = st->loaderValues](const ComboBox& combo) {
            const int i = combo.SelectedIndex();
            const bool proxy = source == "hangar" && i >= 0 && static_cast<size_t>(i) < options->size()
                && hangarProxy(options->at(i).value);
            gvBox.Visibility(proxy ? Visibility::Collapsed : Visibility::Visible);
            gvLabel.Visibility(gvBox.Visibility());
            proxyVersion.Visibility(proxy ? Visibility::Visible : Visibility::Collapsed);
        };
        showVersion(loaderBox);
        loaderBox.SelectionChanged([showVersion](winrt::Windows::Foundation::IInspectable const& sender, auto&&) {
            if (auto combo = sender.try_as<ComboBox>()) showVersion(combo);
        });
        st->proxyVersion = proxyVersion;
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
                if (const auto strong = weak.get(); strong && strong->uiAlive() && !st->closed) {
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
        if (project.source == "curseforge") {
            if (!fetchCurseForge("/v1/minecraft/version?sortDescending=true", mcim, fill))
                st->rvHint.Text(ccgsl::tr(L"请先在设置中填写 CurseForge API Key。"));
        } else {
            const auto base = mcim ? mcimModrinthBase() : std::string("https://api.modrinth.com");
            ccgsl::CCGSLDownloadApi::instance().fetchJson(ccgsl::utf8ToWide(base + "/v2/tag/game_version"), fill);
        }
    }

    // 发布版本列表:随游戏版本/加载器变化刷新;loadedKey 记录当前已加载的组合。
    std::function<void(bool)> makeVersionReloader(
        const winrt::weak_ref<winrt::CCGSL::implementation::ModPage>& weak,
        const ProjectInfo& project, bool mcim, const std::shared_ptr<InstallDialogState>& st)
    {
        return [weak, project, mcim, st](bool force) {
            if (st->closed || st->loaderBox.SelectedIndex() < 0) return;
            const auto mc = selectedGameVersion(st);
            if (mc.empty()) {
                st->loadedKey->clear();
                st->verKeys->clear();
                st->verBox.Items().Clear();
                return;
            }
            // F-511:值走 LoaderOption(缓存键与查询串都用平台原样值 value)。
            const std::string loader = (*st->loaderValues)[st->loaderBox.SelectedIndex()].value;
            const std::string key = releaseListKey(project.source, project.id, mc, loader);
            if (!force && *st->loadedKey == key) {
                return;
            }
            *st->loadedKey = key;
            st->verBox.Items().Clear();
            st->verKeys->clear();
            ccgsl::AppBus::instance().dispatch([st]() {
                try { st->rvHint.Text(ccgsl::tr(L"正在查询发布版本…")); } catch (...) {}
            });
            std::wstring u;
            std::string curseForgePath;
            if (project.source == "modrinth") {
                const std::string base = mcim ? mcimModrinthBase() : std::string("https://api.modrinth.com");
                std::string us = base + "/v2/project/" + urlEncode(project.id) + "/version?";
                us += "loaders=%5B%22" + loader + "%22%5D&";
                us += "game_versions=%5B%22" + urlEncode(mc) + "%22%5D";
                u = ccgsl::utf8ToWide(us);
            } else if (project.source == "curseforge") {
                curseForgePath = "/v1/mods/" + project.id + "/files?pageSize=50&gameVersion=" + urlEncode(mc);
                if (loader != "0") curseForgePath += "&modLoaderType=" + loader;
            } else {
                u = ccgsl::utf8ToWide(
                    "https://hangar.papermc.io/api/v1/projects/" + urlEncode(project.slug)
                    + "/versions?limit=50&platform=" + loader + "&platformVersion=" + urlEncode(mc));
            }
            const auto fill = [weak, project, st, key](const json& v) {
                if (hasError(v)) {
                    // MCIM 镜像对「无匹配版本」返回 404:等同空列表,
                    // 显示「该组合没有可用发布版本」而非网络错误。
                    const std::string err = v["__error"].get<std::string>();
                    if (err.find("404") != std::string::npos) {
                        ccgsl::AppBus::instance().dispatch(
                            [weak, st, key]() {
                                if (const auto strong = weak.get()) {
                                    try {
                                        if (st->closed || *st->loadedKey != key) return;
                                        st->verBox.Items().Clear();
                                        st->verKeys->clear();
                                        st->rvHint.Text(ccgsl::tr(L"该组合没有可用发布版本。"));
                                    } catch (...) {
                                    }
                                }
                            });
                        return;
                    }
                    ccgsl::AppBus::instance().dispatch([st, key]() {
                        if (st->closed || *st->loadedKey != key) return;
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
                        const auto id = ccgsl::jget(e, "id", std::string());
                        if (!id.empty()) items.push_back({ id, ccgsl::utf8ToWide(vn + " (" + vt + ")") });
                    }
                } else if (project.source == "curseforge" && v.is_object() && v.contains("data")
                           && v["data"].is_array()) {
                    for (const auto& f : v["data"]) {
                        if (!f.is_object()) continue;
                        const std::string dn = ccgsl::jget(f, "displayName", std::string());
                        if (dn.empty()) continue;
                        const auto id = ccgsl::jget(f, "id", 0LL);
                        if (id > 0) items.push_back({ std::to_string(id), ccgsl::utf8ToWide(dn) });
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
                    [weak, st, items, key]() {
                        if (const auto strong = weak.get()) {
                            try {
                                if (st->closed || *st->loadedKey != key) return; // 组合已切换,丢弃过期响应
                                st->verBox.Items().Clear();
                                st->verKeys->clear();
                                for (const auto& it : items) {
                                    st->verBox.Items().Append(box_value(hstring(it.second)));
                                    st->verKeys->push_back(it.first);
                                }
                                if (!items.empty()) {
                                    const auto prev = std::find(st->verKeys->begin(), st->verKeys->end(), st->previousVersion);
                                    st->verBox.SelectedIndex(prev == st->verKeys->end()
                                        ? 0 : static_cast<int>(prev - st->verKeys->begin()));
                                    st->rvHint.Text(hstring(L"共 " + std::to_wstring(items.size())
                                                        + L" 个发布版本"));
                                } else {
                                    st->rvHint.Text(ccgsl::tr(L"该组合没有可用发布版本。"));
                                }
                            } catch (...) {
                            }
                        }
                    });
            };
            if (!curseForgePath.empty()) {
                if (!fetchCurseForge(curseForgePath, mcim, fill))
                    st->rvHint.Text(ccgsl::tr(L"请先在设置中填写 CurseForge API Key。"));
            } else {
                ccgsl::CCGSLDownloadApi::instance().fetchJson(u, fill);
            }
        };
    }

} // namespace

