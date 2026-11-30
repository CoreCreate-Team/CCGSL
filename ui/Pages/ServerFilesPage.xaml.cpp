#include "pch.h"
#include "ServerFilesPage.xaml.h"
#if __has_include("ServerFilesPage.g.cpp")
#include "ServerFilesPage.g.cpp"
#endif
#include "ServerFilesPageHighlight.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLConfigManager.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLI18n.h"
#include "core/CCGSLLogger.h"
#include "core/CCGSLServerManager.h"
#include "ui/ActionGuard.h"
#include "ui/AppBus.h"

#include <algorithm>
#include <chrono>
#include <map>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::CCGSL::implementation
{
    namespace {
    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    // 预览上限。2 MB 就足以把界面拖死 —— 点一次 6 MB 的 mappings.txt,
    // UI 响应 3-4 秒、停手后 CPU 仍稳定 ~100% 单核不降;同样的操作点小文件只有 10-16 ms。
    // RichEditBox 对"几 MB 纯文本 + 全文重着色"没有抵抗力,而配置文件预览根本不需要
    // 这么大。收到 256 KB:超出只读开头一段、明确标注已截断、禁止保存(避免写回截断内容)。
    constexpr size_t kMaxPreviewBytes = 256 * 1024;

    // 单个目录一次最多挂载多少个子节点:目录里几千个文件时,一口气建几千个
    // TreeViewNode 会把 UI 线程卡住数秒;展开/折叠来回点就是反复卡。
    constexpr size_t kMaxChildrenPerDir = 400;

    const std::vector<std::string> kExtensions = {
        ".yml", ".yaml", ".json", ".conf", ".ini", ".properties", ".xml",
        ".toml", ".txt", ".log", ".sh", ".bat", ".cmd", ".ps1", ".cfg", ".env",
        ".mcmeta", ".mcfunction", ".lock", ".md",
    };

    // 文件夹节点前缀("📁" = 4 字节 UTF-8 + 空格):节点标注与路径重建
    // 共用;nodeRelativePath 的 substr(5) 依赖此字节数,改动必须两处同步。
    constexpr const char* kFolderMarker = "📁 ";

    // 只读文件前 maxBytes 字节。宽路径直开:_wfopen_s 与 ccgsl::writeFile 同一套
    // 路径处理,避免中文/emoji 路径按 ANSI 窄化后打不开。
    bool readFilePrefix(const std::string& file, size_t maxBytes, std::string& out)
    {
        FILE* f = nullptr;
        if (_wfopen_s(&f, ccgsl::utf8ToWide(file).c_str(), L"rb") != 0 || f == nullptr) {
            return false;
        }
        out.resize(maxBytes);
        const size_t n = fread(out.data(), 1, maxBytes, f);
        out.resize(n);
        const bool ok = ferror(f) == 0;
        fclose(f);
        return ok;
    }

    // 扩展名 → 语法模式('L'=日志,'s'=Shell,'p'=PowerShell,'f'=mcfunction);
    // 0 表示交给内容嗅探。'.md' 等通用文本扩展名走嗅探。
    char modeForPath(const std::string& path)
    {
        const std::string low = ccgsl::toLower(path);
        if (ccgsl::endsWith(low, ".json") || ccgsl::endsWith(low, ".mcmeta")) {
            return 'j';
        }
        if (ccgsl::endsWith(low, ".yml") || ccgsl::endsWith(low, ".yaml")) {
            return 'y';
        }
        if (ccgsl::endsWith(low, ".xml")) {
            return 'x';
        }
        if (ccgsl::endsWith(low, ".ini") || ccgsl::endsWith(low, ".properties")
            || ccgsl::endsWith(low, ".conf") || ccgsl::endsWith(low, ".cfg")
            || ccgsl::endsWith(low, ".toml") || ccgsl::endsWith(low, ".env")
            || ccgsl::endsWith(low, ".lock")) {
            return 'i';
        }
        if (ccgsl::endsWith(low, ".log")) {
            return 'L';
        }
        if (ccgsl::endsWith(low, ".bat") || ccgsl::endsWith(low, ".cmd")) {
            return 'b';
        }
        if (ccgsl::endsWith(low, ".sh")) {
            return 's';
        }
        if (ccgsl::endsWith(low, ".ps1")) {
            return 'p';
        }
        if (ccgsl::endsWith(low, ".mcfunction")) {
            return 'f';
        }
        return 0; // .txt/.md 等 → 内容嗅探
    }
    } // namespace

    ServerFilesPage::ServerFilesPage()
        : ServerFilesPage(ccgsl::ui::makeServerDetailContext(
              ccgsl::AppBus::instance().currentServerName())) {}

    ServerFilesPage::ServerFilesPage(ccgsl::ui::ServerDetailContextPtr owner)
        : m_owner(std::move(owner))
    {
        InitializeComponent();
        // 实时着色:键入后防抖重扫(见 EditorBox_TextChanged)。
        EditorBox().TextChanged([weak = get_weak()](
                                    IInspectable const&,
                                    RoutedEventArgs const&) {
            if (const auto strong = weak.get()) {
                strong.get()->EditorBox_TextChanged(nullptr, nullptr);
            }
        });
        RefreshFiles();
        // 60s autosave loop。
        // 用条件变量等 60 秒而不是 60 次 1 秒 sleep:析构置停止标志后 notify_all
        // 立刻唤醒,join 不会把 UI 线程卡住(1 秒轮询最坏要等满 1 秒,
        // 快速来回切页面时能明显感到顿)。
        m_autoSaveThread = std::thread([this]() {
            std::unique_lock<std::mutex> lock(m_autoSaveMutex);
            while (!m_autoSaveStop) {
                if (m_autoSaveCv.wait_for(lock, std::chrono::seconds(60),
                                          [this] { return m_autoSaveStop.load(); })) {
                    break; // 收到停止信号
                }
                if (!m_autoSaveStop) {
                    // All state reads and UI access happen on the UI thread
                    // inside the dispatched lambda, guarded by a weak ref so
                    // a destroyed page cannot be touched.
                    ccgsl::AppBus::instance().dispatch([weak = get_weak()]() {
                        if (const auto strong = weak.get()) {
                            auto* page = strong.get();
                            if (!page->m_currentFile.empty()
                                && page->AutoSaveBox().IsChecked().GetBoolean()) {
                                page->Save();
                            }
                        }
                    });
                }
            }
        });
    }

    ServerFilesPage::~ServerFilesPage()
    {
        // 取证埋点:页面析构跑在 UI 线程上,这里的 join() 会阻塞 UI 线程直到
        // 自动保存线程结束。这只量时长、不改逻辑(已知的 UI 线程阻塞点之一)。
        m_autoSaveStop = true;
        m_autoSaveCv.notify_all(); // 立即唤醒等待中的自动保存线程
        if (m_autoSaveThread.joinable()) {
            ccgsl::ui::ProbeScope probeJoin(
                "ServerFilesPage dtor m_autoSaveThread.join()(UI 线程阻塞)");
            m_autoSaveThread.join();
        }
    }


    void ServerFilesPage::RefreshFiles()
    {
        const auto request = m_owner->snapshot();
        const std::string dir = ccgsl::ui::serverDetailDirectory(request);
        if (dir.empty()) return;
        // 目录扫描移后台线程:基岩版数千小文件的全量递归列举曾阻塞
        // UI 线程导致卡死(生产反馈 #1/#15)。
        StatusText().Text(ccgsl::tr(L"正在扫描文件…"));
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, dir, request]() {
            auto lease = request.acquireLease();
            if (!lease) return;
            std::vector<std::string> files;
            // 目录索引:dirPath → 直接子项(名字 + 是否目录)。
            std::map<std::string, std::vector<DirEntry>> dirIndex;
            try {
                files = ccgsl::listFilesRecursive(dir, kExtensions);
                std::sort(files.begin(), files.end());
                // 去重表:每目录一个 set —— 逐项线性扫同目录已有项的话,单目录几千
                // 个文件就是 O(n²) 次字符串比较(重目录上是很可观的纯 CPU 消耗);
                // 用 set 后比较次数降到 O(n log n)。
                std::map<std::string, std::set<std::string>> seen;
                const auto addEntry = [&dirIndex, &seen](const std::string& d, const DirEntry& e) {
                    // 键 = 文件名 + 类型标记。\x1F 是单元分隔符,Windows 文件名里不合法,
                    // 不会与真实文件名冲突(注意别写成 "\x1Fd":C++ 会把 d 也当十六进制位)。
                    const std::string key = e.name + std::string("\x1F") + (e.isDir ? "d" : "f");
                    if (!seen[d].insert(key).second) {
                        return; // 已存在
                    }
                    dirIndex[d].push_back(e);
                };
                for (const auto& f : files) {
                    std::string parent;
                    std::string remaining = f;
                    size_t slash = 0;
                    while ((slash = remaining.find('/')) != std::string::npos) {
                        const std::string seg = remaining.substr(0, slash);
                        remaining = remaining.substr(slash + 1);
                        const std::string dirPath = parent.empty() ? seg : parent + "/" + seg;
                        addEntry(parent, DirEntry{ seg, true });
                        parent = dirPath;
                    }
                    addEntry(parent, DirEntry{ remaining, false });
                }
                // 排序:目录在前、名字升序。
                for (auto& kv : dirIndex) {
                    std::sort(kv.second.begin(), kv.second.end(),
                              [](const DirEntry& a, const DirEntry& b) {
                                  if (a.isDir != b.isDir) {
                                      return a.isDir;
                                  }
                                  return a.name < b.name;
                              });
                }
            } catch (...) {
                files.clear();
            }
            // 诊断:文件页扫出 0 个文件时,必须能一眼看出是"目录不对"还是"真的空"。
            // (从卡片上的「编辑配置」打开本页时 AppBus::currentServerName()
            //  没被设置,serverDir("") 会指到不存在的 Servers\,状态栏显示"共 0 个目录"。)
            CCGSL_LOG_INFO("files: server='" + request.name
                           + "' dir='" + dir + "' matched=" + std::to_string(files.size())
                           + " dirs=" + std::to_string(dirIndex.size()));
            lease = {}; // Release IO protection before any possibly-inline UI dispatch.
            ccgsl::AppBus::instance().dispatch([weak, dirIndex, request]() {
                if (!request.current()) return;
                if (const auto strong = weak.get()) {
                    auto* page = strong.get();
                    page->m_dirIndex = dirIndex;
                    page->m_loadedDirs.clear();
                    page->FileList().RootNodes().Clear();
                    // 只挂载根级节点;子目录在 Expanding 时按需加载(#15)。
                    page->AppendDirChildren(nullptr, "");
                    page->StatusText().Text(
                        hstring(ccgsl::trs(L"共 ") + std::to_wstring(page->m_dirIndex.size())
                                + ccgsl::trs(L" 个目录，展开目录可查看文件。")));
                }
            });
        });
    }

    // #15 按需挂载 dirPath 的直接子节点:目录(默认折叠)+ 文件叶子。
    // parent 为 nullptr 时挂到根节点。
    void ServerFilesPage::AppendDirChildren(const TreeViewNode& parent, const std::string& dirPath)
    {
        const auto it = m_dirIndex.find(dirPath);
        if (it == m_dirIndex.end()) {
            return;
        }
        const auto root = FileList().RootNodes();
        const size_t total = it->second.size();
        const size_t limit = total > kMaxChildrenPerDir ? kMaxChildrenPerDir : total;
        for (size_t i = 0; i < limit; ++i) {
            const auto& entry = it->second[i];
            TreeViewNode node;
            if (entry.isDir) {
                node.Content(box_value(H(std::string(kFolderMarker) + entry.name)));
                node.IsExpanded(false);
                // 懒加载目录:声明「有子节点」,TreeView 才会显示展开箭头
                // (否则首屏无箭头,需点一次触发 Expanding 后才出现)。
                node.HasUnrealizedChildren(true);
            } else {
                node.Content(box_value(H(entry.name)));
            }
            if (parent) {
                parent.Children().Append(node);
            } else {
                root.Append(node);
            }
        }
        // 节点太多时只挂前 kMaxChildrenPerDir 个,并明确告知还剩多少 ——
        // 用户要的是"能点开、不卡死",而不是把几千个节点全塞进 UI 线程。
        if (total > limit) {
            TreeViewNode more;
            // H() 只接 std::string,这里已是宽串 → 直接构 hstring
            more.Content(box_value(hstring(ccgsl::trs(L"…还有 ") + std::to_wstring(total - limit)
                                          + ccgsl::trs(L" 项未显示。选择「打开文件夹」可查看全部文件。"))));
            if (parent) {
                parent.Children().Append(more);
            } else {
                root.Append(more);
            }
        }
    }

    // 从节点链重建相对路径(文件夹节点内容带 "📁 " 前缀)。
    std::string ServerFilesPage::nodeRelativePath(const TreeViewNode& node)
    {
        std::vector<std::string> chain;
        for (auto cur = node; cur; cur = cur.Parent()) {
            const auto content = cur.Content();
            std::string name;
            if (content) {
                name = winrt::to_string(
                    winrt::unbox_value_or<hstring>(content, hstring{}));
            }
            if (ccgsl::startsWith(name, kFolderMarker)) {
                name = name.substr(5); // "📁"(4 字节 UTF-8) + 空格
            }
            if (!name.empty()) {
                chain.push_back(name);
            }
        }
        std::string path;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            if (!path.empty()) {
                path += "/";
            }
            path += *it;
        }
        return path;
    }

    void ServerFilesPage::FileList_Expanding(TreeView const&, TreeViewExpandingEventArgs const& e)
    {
        // #15 懒加载:第一次展开某目录时挂载其子节点(基岩版
        // behavior_packs 数千文件不再一次性建全部 UI 节点)。
        const auto node = e.Node();
        if (!node) {
            return;
        }
        const std::string path = nodeRelativePath(node);
        if (m_loadedDirs.count(path)) {
            return;
        }
        m_loadedDirs.insert(path);
        AppendDirChildren(node, path);
        // 真实子节点已挂载:清除「未实现子节点」标记,箭头改由真实
        // 子节点驱动(空目录不再显示箭头)。
        node.HasUnrealizedChildren(false);
    }

    void ServerFilesPage::FileList_ItemInvoked(TreeView const&, TreeViewItemInvokedEventArgs const& e)
    {
        const auto node = e.InvokedItem().try_as<TreeViewNode>();
        if (!node) {
            return;
        }
        // 从节点链(父级文件夹名 + 自身文件名)重建相对路径。
        // 节点内容为 boxed hstring(非 TextBlock),须按字符串解箱。
        const std::string path = nodeRelativePath(node);
        if (path.empty()) {
            return;
        }
        // 目录由 TreeView 自己展开/折叠(见 FileList_Expanding),不能当文件读:
        // 读目录只会失败并把编辑器清空,快速连点还会堆一串无意义的后台读 + 重着色。
        if (m_dirIndex.find(path) != m_dirIndex.end()) {
            return;
        }
        LoadFile(path);
    }

    // 异步加载文件内容:读盘在后台线程,UI 只做 SetText + 着色,
    // 连续快速点击通过序号丢弃过期结果(生产反馈 #1 卡死根因)。
    void ServerFilesPage::LoadFile(const std::string& path)
    {
        const auto request = m_owner->snapshot();
        const std::string dir = ccgsl::ui::serverDetailDirectory(request);
        if (dir.empty()) return;
        if (m_ownerRevisionSeen != request.revision) {
            m_ownerRevisionSeen = request.revision;
            m_fileBusy = false;
            ++m_loadSeq;
        }
        // 连点同一个文件:正在读就直接返回,不再叠加一次后台读盘。
        if (m_fileBusy && path == m_pendingFile) {
            return;
        }
        const uint64_t seq = ++m_loadSeq;
        m_pendingFile = path;
        CurrentFileText().Text(H(path));
        m_fileBusy = true;
        StatusText().Text(ccgsl::tr(L"正在读取…"));
        const auto weak = get_weak();
        ccgsl::AppBus::instance().runWorker([weak, dir, path, seq, request]() {
            auto lease = request.acquireLease();
            if (!lease) return;
            std::string content;
            bool truncated = false;
            bool readOk = false;
            try {
                const std::string full = dir + "/" + path;
                std::error_code ec;
                const auto size = std::filesystem::file_size(ccgsl::fsPath(full), ec);
                if (!ec && size > kMaxPreviewBytes) {
                    // 大文件只读开头一段:全文塞进 RichEditBox + 全文字法着色
                    // 是"点开大日志就长时间卡顿、CPU 飙高"的直接原因。
                    truncated = true;
                    readOk = readFilePrefix(full, kMaxPreviewBytes, content);
                } else {
                    readOk = ccgsl::readFileEx(full, content);
                }
            } catch (...) {
                content.clear();
            }
            lease = {}; // Release IO protection before any possibly-inline UI dispatch.
            ccgsl::AppBus::instance().dispatch([weak, path, seq, content, truncated, readOk, request]() {
                if (!request.current()) return;
                if (const auto strong = weak.get()) {
                    auto* page = strong.get();
                    if (page->m_loadSeq != seq) {
                        return; // 过期结果(用户已点开别的文件)
                    }
                    page->m_fileBusy = false;
                    page->m_pendingFile.clear();
                    if (!readOk) {
                        // Keep the previous document/draft and its baseline.
                        page->CurrentFileText().Text(H(page->m_currentFile));
                        page->StatusText().Text(ccgsl::tr(L"读取失败，编辑内容已保留。"));
                        return;
                    }
                    page->m_loading = true;
                    try {
                        page->EditorBox().Document().SetText(
                            winrt::Microsoft::UI::Text::TextSetOptions::None,
                            H(ccgsl::editorText::displayText(content)));
                    } catch (...) {
                        page->m_loading = false;
                        page->m_textBaseline = {};
                        page->StatusText().Text(ccgsl::tr(L"无法载入文本，未保存文件。"));
                        return;
                    }
                    std::string logical;
                    const bool textOk = page->ReadEditorLogical(logical);
                    page->m_loading = false;
                    page->m_currentFile = path;
                    page->m_documentSeq = seq;
                    ++page->m_editSeq; // Invalidate highlighting for the previous document.
                    page->m_textBaseline = {};
                    if (textOk && !truncated) page->m_textBaseline.load(content, logical);
                    page->m_lastObservedLogical = logical;
                    page->m_hasObservedLogical = textOk;
                    page->m_truncated = truncated;
                    page->StatusText().Text(
                        truncated ? hstring(ccgsl::trs(L"文件过大，仅显示前 ")
                                        + std::to_wstring(kMaxPreviewBytes / 1024)
                                        + ccgsl::trs(L" KiB。此预览无法保存。"))
                                  : hstring(L""));
                    // 按扩展名自动选择语法;扩展名不认识时按内容嗅探(内容理解)。
                    page->m_currentMode = modeForPath(path);
                    // 截断预览(超 256KB)直接跳过着色:着色要先 GetText 全文,再对整篇
                    // 重置颜色 —— 在大文档上这两步本身就是把 UI 线程按死的主因。
                    // 大文件的正文也不适合按语法逐 token 上色,跳过它反而更可用。
                    if (!truncated) {
                        // 着色前必须置位:SetText 之后 m_loading 已复位,而着色会触发
                        // TextChanged —— 不屏蔽就是"着色→TextChanged→再着色"的死循环。
                        page->m_highlighting = true;
                        try { highlightText(page->EditorBox(), page->m_currentMode); }
                        catch (...) {}
                        page->m_highlighting = false;
                    }
                }
            });
        });
    }

    bool ServerFilesPage::ReadEditorLogical(std::string& logical)
    {
        try {
            winrt::hstring text;
            // Unlike implicit Document.GetText(None), the full range with
            // AllowFinalEop has exactly one known structural final paragraph.
            EditorBox().Document().GetRange(0, 0x7FFFFFFF).GetText(
                winrt::Microsoft::UI::Text::TextGetOptions::AllowFinalEop, text);
            return ccgsl::editorText::fromRichEditWithFinalEop(winrt::to_string(text), logical);
        } catch (...) {
            logical.clear();
            return false;
        }
    }

    void ServerFilesPage::EditorBox_TextChanged(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_loading || m_highlighting || m_currentFile.empty()) return;
        std::string logical;
        if (!ReadEditorLogical(logical)) return;
        // Formatting can enqueue TextChanged after m_highlighting is reset.
        // Content equality stops that loop and still catches same-length edits.
        if (m_hasObservedLogical && logical == m_lastObservedLogical) return;
        m_lastObservedLogical = std::move(logical);
        m_hasObservedLogical = true;
        const uint64_t seq = ++m_editSeq;
        const uint64_t documentSeq = m_documentSeq;
        const auto request = m_owner->snapshot();
        ccgsl::AppBus::instance().dispatch([weak = get_weak(), seq, documentSeq, request]() {
            if (!request.current()) return;
            if (const auto strong = weak.get()) {
                auto* page = strong.get();
                if (page->m_editSeq == seq && page->m_documentSeq == documentSeq
                    && !page->m_currentFile.empty()) {
                    page->m_highlighting = true;
                    try { highlightText(page->EditorBox(), page->m_currentMode); }
                    catch (...) {}
                    page->m_highlighting = false;
                }
            }
        });
    }

    void ServerFilesPage::Save()
    {
        if (m_currentFile.empty()) return;
        if (m_fileBusy || m_saveBusy) {
            StatusText().Text(ccgsl::tr(L"正在读取或保存，请稍候。"));
            return;
        }
        if (m_truncated) {
            StatusText().Text(ccgsl::tr(L"文件仅供预览，请用系统编辑器修改。"));
            return;
        }
        std::string logical;
        if (!ReadEditorLogical(logical)) {
            StatusText().Text(ccgsl::tr(L"无法读取编辑内容，未保存文件。"));
            return;
        }
        const auto plan = m_textBaseline.prepare(logical);
        if (plan.kind == ccgsl::editorText::SaveKind::Unchanged) {
            // Both manual Save and the 60-second autosave perform zero IO.
            StatusText().Text(ccgsl::tr(L"没有更改。"));
            return;
        }
        if (plan.kind != ccgsl::editorText::SaveKind::Write) {
            StatusText().Text(ccgsl::tr(L"保存可能改变文件内容。请使用系统文本编辑器修改。"));
            return;
        }
        const auto request = m_owner->snapshot();
        const std::string dir = ccgsl::ui::serverDetailDirectory(request);
        if (dir.empty()) {
            StatusText().Text(ccgsl::tr(L"服务器正忙或当前页面已过期。请稍后重试，或重新打开服务器详情。"));
            return;
        }
        const auto weak = get_weak();
        const std::string file = m_currentFile;
        const std::string content = plan.bytes;
        const std::string writtenLogical = plan.logical;
        const uint64_t documentSeq = m_documentSeq;
        const uint64_t saveSeq = ++m_saveSeq;
        m_saveBusy = true;
        try {
            ccgsl::AppBus::instance().runWorker(
                [weak, dir, file, content, writtenLogical, documentSeq, saveSeq, request]() {
                bool ok = false;
                bool busy = false;
                try {
                    auto lease = request.acquireLease();
                    if (!lease) busy = true;
                    else ok = ccgsl::writeFile(dir + "/" + file, content);
                } catch (...) {}
                // The IO lease is gone before possibly-inline UI dispatch.
                ccgsl::AppBus::instance().dispatch(
                    [weak, ok, busy, file, writtenLogical, documentSeq, saveSeq, request]() {
                    if (const auto strong = weak.get()) {
                        auto* page = strong.get();
                        if (page->m_saveSeq != saveSeq) return;
                        page->m_saveBusy = false;
                        if (!request.current() || page->m_documentSeq != documentSeq
                            || page->m_currentFile != file) return;
                        if (ok) page->m_textBaseline.saved(writtenLogical);
                        // Further editor changes remain intact and dirty against
                        // the snapshot actually written, including same-size edits.
                        page->StatusText().Text(busy
                            ? ccgsl::tr(L"服务器暂不可用，已保留编辑内容。")
                            : ok ? ccgsl::tr(L"已保存") : ccgsl::tr(L"保存失败，编辑内容已保留。"));
                    }
                });
            });
        } catch (...) {
            m_saveBusy = false;
            StatusText().Text(ccgsl::tr(L"无法开始保存，编辑内容已保留。"));
        }
    }

    void ServerFilesPage::SaveButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        Save();
    }

    // 撤销/重做:RichEditBox 自带编辑历史,显式调用 ITextDocument 接口,
    // 同时提供按钮(快捷键 Ctrl+Z/Ctrl+Y 由控件原生支持)。
    void ServerFilesPage::UndoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        try {
            EditorBox().Document().Undo();
        } catch (...) {
        }
    }

    void ServerFilesPage::RedoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        try {
            EditorBox().Document().Redo();
        } catch (...) {
        }
    }

    void ServerFilesPage::RefreshButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        RefreshFiles();
    }

    void ServerFilesPage::OpenFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const auto request = m_owner->snapshot();
        auto lease = request.acquireLease();
        if (!lease) return;
        ccgsl::openLocalFile(ccgsl::CCGSLServerManager::instance().serverDir(request.name));
    }
}
