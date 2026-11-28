/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 「按目录自定义勾选」纯逻辑实现(SPEC §B7 / §B8;P5+P7)
 *
 * 纪律(与 core/CCGSLBackupFilter.cpp 同一套):
 *   · **不 include** 任何 winrt / Windows / <filesystem> 头 —— 目录列表由调用方喂进来
 *     (窄字符 fs 接口在 Windows 上按 CP_ACP 解释,`serverconfig/生存服/` 会变乱码),
 *     所以本 TU 可以在 macOS 上 `clang++ -std=c++20` 直接编回归(§H.3)。
 *   · **不写第二份匹配规则**:进不进包一律问 decideEntry();本层只做"集合运算 +
 *     聚合 + 状态派生"。
 *   · 原因串一律用过滤器的**规则原文**(FilterDecision::reason 或内置排除规则的
 *     reason),不在这里另起一句 —— UI 与自检都按"原因以规则形状开头"这条约定断言。
 */
#include "CCGSLBackupTree.h"

#include <algorithm>
#include <functional>
#include <map>

namespace ccgsl {
namespace cloud {

namespace {

// ---------------------------------------------------------------- 小工具

void pushUnique(std::vector<std::string>& list, const std::string& value)
{
    if (value.empty()) {
        return;
    }
    if (std::find(list.begin(), list.end(), value) == list.end()) {
        list.push_back(value);
    }
}

// ASCII 小写 + 分隔符统一 + 段规范化。与 core/CCGSLBackupFilter.cpp:58-110 的
// analyze() **同形**,但**不改写"绝对"这个事实**:前导分隔符保留(它一旦被折叠掉,
// "/abs/path" 就会变成看起来安全的相对路径 —— 那是安全闸的洞,不是小事)。
std::string canonicalKey(const std::string& raw)
{
    std::string slashed;
    slashed.reserve(raw.size());
    for (const char ch : raw) {
        slashed.push_back(ch == '\\' ? '/' : ch);
    }
    const bool absolute = !slashed.empty() && slashed.front() == '/';
    std::string key;
    std::size_t pos = 0;
    while (pos <= slashed.size()) {
        const std::size_t slash = slashed.find('/', pos);
        const std::size_t end = (slash == std::string::npos) ? slashed.size() : slash;
        const std::string seg = slashed.substr(pos, end - pos);
        if (!seg.empty() && seg != ".") {
            if (!key.empty()) {
                key.push_back('/');
            }
            key.append(seg);
        }
        if (slash == std::string::npos) {
            break;
        }
        pos = slash + 1;
    }
    if (absolute) {
        key.insert(key.begin(), '/');
    }
    for (std::size_t i = 0; i < key.size(); ++i) {
        if (key[i] >= 'A' && key[i] <= 'Z') {
            key[i] = static_cast<char>(key[i] - 'A' + 'a'); // UTF-8 多字节安全(逐字节)
        }
    }
    return key;
}

bool keyIsSelfOrDescendantOf(const std::string& key, const std::string& ancestor)
{
    if (ancestor.empty() || key.size() < ancestor.size()) {
        return false;
    }
    if (key.compare(0, ancestor.size(), ancestor) != 0) {
        return false;
    }
    return key.size() == ancestor.size() || key[ancestor.size()] == '/';
}

bool entryIsSelfOrDescendantOf(const std::string& entry, const std::string& key)
{
    return keyIsSelfOrDescendantOf(canonicalKey(entry), key);
}

// 该 key 有没有被清单里的**某个严格祖先**盖住(排除语义下 = 已经排除了)。
bool hasStrictAncestorInList(const std::vector<std::string>& list, const std::string& key)
{
    for (const std::string& raw : list) {
        const std::string cand = canonicalKey(raw);
        if (cand.size() < key.size() && keyIsSelfOrDescendantOf(key, cand)) {
            return true;
        }
    }
    return false;
}

template <typename Pred> void eraseWhere(std::vector<std::string>& list, Pred pred)
{
    list.erase(std::remove_if(list.begin(), list.end(), pred), list.end());
}

// 「全开」的选择:第 4 步(可选开关)一定不拦任何条目。
BackupSelection allSwitchesOn()
{
    BackupSelection sel;
    sel.includeWorlds = true;
    sel.includeMods = true;
    sel.includePlugins = true;
    sel.includeConfig = true;
    sel.includeLibraries = true;
    sel.includeVersions = true;
    sel.includeCoreJar = true;
    sel.includeRunningData = true;
    return sel;
}

const char* kSymlinkReason =
    "链接/junction(不参与备份:收集器不跟随链接,避免自指/越界;SPEC §B8.1 要求两侧同语义)";

// 树节点能不能勾、不能勾是因为什么。**只有两个来源**:内置排除表 / 链接。
void classifyNode(BackupTreeNode& node, const BackupSelection& sel)
{
    if (node.path.empty()) {
        node.checkable = false; // 根不参与勾选(全选/全不选另有出口)
        node.reason.clear();
        return;
    }
    if (node.isSymlink) {
        node.checkable = false;
        node.reason = kSymlinkReason;
        return;
    }
    if (!builtinExcluded(node.path, sel.includeRunningData)) {
        node.checkable = true;
        node.reason.clear();
        return;
    }
    // 命中内置排除表:不可勾选,原因 = **规则原文**。探针/自检认的是"原因以规则形状
    // 开头"这条约定,所以这里取 decideEntry 的原因串;清掉 extraExcludes 是为了拿到
    // 内置规则那一条(否则用户排除会抢先命中,给出的原因就不是"为什么不可勾选"了)。
    BackupSelection probe = sel;
    probe.extraExcludes.clear();
    const FilterDecision d = decideEntry(node.path, node.isDir, probe);
    node.checkable = false;
    node.reason = (d.reason != nullptr && d.reason[0] != '\0') ? d.reason : kSymlinkReason;
}

NodeCheck aggregateCheck(const BackupTreeNode& node, const BackupSelection& sel)
{
    long long checked = 0;
    long long uncheckedCount = 0;
    for (const BackupTreeNode& child : node.children) {
        if (!child.checkable || child.path.empty()) {
            // 不可勾选的子项(内置排除/链接)不作为"部分勾选"的依据:否则每个含
            // *.log 的目录都会永远显示"部分勾选",用户无法理解也无法消除。
            continue;
        }
        const NodeCheck sub = aggregateCheck(child, sel);
        if (sub == NodeCheck::Partial) {
            return NodeCheck::Partial;
        }
        if (sub == NodeCheck::Checked) {
            ++checked;
        } else {
            ++uncheckedCount;
        }
    }
    if (checked == 0 && uncheckedCount == 0) {
        // 没有可勾选的孩子(空目录 / 里面全是内置排除项 / 就是个文件):看它自己。
        return decideEntry(node.path, node.isDir, sel).include ? NodeCheck::Checked
                                                              : NodeCheck::Unchecked;
    }
    if (uncheckedCount == 0) {
        return NodeCheck::Checked;
    }
    if (checked == 0) {
        return NodeCheck::Unchecked;
    }
    return NodeCheck::Partial;
}

void countStats(const BackupTreeNode& node, const BackupSelection& sel, TreeStats& out)
{
    ++out.total;
    if (node.isSymlink) {
        ++out.symlinks;
    } else if (!node.checkable && !node.path.empty()) {
        ++out.builtinExcluded;
    }
    if (node.checkable && !node.path.empty()) {
        ++out.checkable;
        if (aggregateCheck(node, sel) == NodeCheck::Checked) {
            ++out.checked;
        }
    }
    for (const BackupTreeNode& child : node.children) {
        countStats(child, sel, out);
    }
}

// 在树里按路径找节点(nullptr = 没找到)。
const BackupTreeNode* findNode(const BackupTreeNode& node, const std::string& key)
{
    if (canonicalKey(node.path) == key) {
        return &node;
    }
    for (const BackupTreeNode& child : node.children) {
        if (const BackupTreeNode* hit = findNode(child, key)) {
            return hit;
        }
    }
    return nullptr;
}

// 有内容但用户还没动过手的"来路"标记。
void markUserEdited(BackupContent& content)
{
    content.present = true;
    content.wellFormed = true;
    content.mode = kBackupContentModeDirs;
    // ★ 用户显式清单成为权威:switches(迁移产物/预设按钮带的那种)不再参与判定。
    //   为什么安全:迁移把 8 开关**展开过一遍**投影(backupContentFromSelection),
    //   include/exclude 已经带上了"开关为开"的分组名;丢掉 switches 之后只剩两类
    //   语义变化,都不会丢数据 ——
    //     ① includeRunningData 回到关(运行中数据**不进包**,更保守);
    //     ② core_file_name 为空时"根 *.jar"表达不出来(那种配置本来就起不来)。
    //   migratedFrom 作为来路记录保留(§C-6 的一次性迁移标记;它不参与判定)。
    content.hasSwitches = false;
    // 不写墙钟:updatedAt 留空 ⇒ 同样的操作两次落盘字节相同(幂等可验,也不给
    // 包内确定性 §B12.4 添一个墙钟)。
    content.updatedAt.clear();
}

// 取消勾选的核心集合运算(两个公开入口共用一处实现,免得出两套语义)。
// 只有**基线还会把它放进来**时才写 exclude,否则 exclude 会堆满无用的项
// (§B8.4:保持集合小)。
void applyUncheck(BackupContent& out, const BackupTreeNode& node, const std::string& key,
                  const BackupSelection& current)
{
    eraseWhere(out.include,
               [&](const std::string& e) { return entryIsSelfOrDescendantOf(e, key); });
    if (hasStrictAncestorInList(out.exclude, key)) {
        return; // 祖先已经排除:后代自动排除,不用再加一条
    }
    // ★ 判定用**用户看到的那一份选择**(current = 打开时 base 解析出来的那份),
    //   而不是"改完之后的基线"。两者在**这台服务器还没有自己的意见**(present=false)时
    //   不一样:那时用户看到的是 SPEC 契约默认值(mods/plugins/config 都开着),
    //   而写下去的 dirs 基线只开 includeWorlds ⇒ 用后者去判会把"用户取消勾选 mods"
    //   判成"本来就没勾、不用写排除",于是他明明取消了,下次备份还是照样打包 mods
    //   (静默违背用户意图 —— 这是本批次实测抓到的一处真缺陷)。
    BackupSelection probe = current;
    probe.extraIncludes = out.include;
    probe.extraExcludes = out.exclude;
    if (!decideEntry(node.path, node.isDir, probe).include) {
        return; // 基线本来就把它挡在外面了(不需要写 exclude,保持集合最小)
    }
    eraseWhere(out.exclude, [&](const std::string& e) {
        // 本子树下那些更细的排除现在都冗余了(父一旦排除,后代自动排除)。
        return keyIsSelfOrDescendantOf(key, canonicalKey(e));
    });
    pushUnique(out.exclude, node.path);
}

// 勾选的核心集合运算:去掉自身与后代的 include(父级 include 已经覆盖它们 =
// 集合最小),再加上自己。keepAncestorExcludes=true 时祖先排除**不动**(由调用方
// 先把它细化成兄弟排除)。
void applyCheck(BackupContent& out, const BackupTreeNode& node, const std::string& key,
                bool keepAncestorExcludes)
{
    if (!keepAncestorExcludes) {
        eraseWhere(out.exclude, [&](const std::string& e) {
            const std::string cand = canonicalKey(e);
            return cand == key || keyIsSelfOrDescendantOf(cand, key)
                   || keyIsSelfOrDescendantOf(key, cand);
        });
    }
    eraseWhere(out.include, [&](const std::string& e) {
        const std::string cand = canonicalKey(e);
        return cand == key || keyIsSelfOrDescendantOf(cand, key)
               || keyIsSelfOrDescendantOf(key, cand);
    });
    pushUnique(out.include, node.path);
}

} // namespace

// ============================================================================
// 一、建树
// ============================================================================

bool buildBackupTree(const std::vector<TreeInputEntry>& entries, const TreeLimits& limits,
                     const BackupSelection& sel, BackupTree& out, std::string& error)
{
    error.clear();
    out = BackupTree();

    struct NodeInfo {
        bool isDir = false;
        bool isSymlink = false;
    };
    std::map<std::string, NodeInfo> nodes;                  // canonicalKey → 信息
    std::map<std::string, std::vector<std::string>> childrenOf; // canonicalKey(父) → 子 key
    std::map<std::string, std::string> displayPath;         // canonicalKey → 原样路径(显示用)

    nodes[""] = NodeInfo{ true, false };
    displayPath[""] = "";

    const auto ensure = [&](const std::string& key) {
        if (nodes.find(key) == nodes.end()) {
            nodes[key] = NodeInfo{ true, false }; // 中途缺的父目录:按目录补齐
            displayPath[key] = key;
        }
    };

    for (const TreeInputEntry& e : entries) {
        std::string key = canonicalKey(e.path);
        if (key.empty()) {
            ++out.skippedUnsafe;
            continue;
        }
        std::string probeNorm;
        if (!backupPathIsSafeRelative(e.path, probeNorm)) {
            // 名字不合法(绝对路径/'..'/控制字符):树无法表达它。计数,交给卡片说出来。
            ++out.skippedUnsafe;
            continue;
        }
        // 逐级补齐父目录,最后挂上自己。
        std::size_t pos = 0;
        std::string parent;
        while (true) {
            const std::size_t slash = key.find('/', pos);
            const std::size_t end = (slash == std::string::npos) ? key.size() : slash;
            const std::string segKey = key.substr(0, end);
            ensure(segKey);
            { // 父子关系(去重):"world" 与 "world/level.dat" 都会挂一次,只留一条
                std::vector<std::string>& kids = childrenOf[parent];
                if (std::find(kids.begin(), kids.end(), segKey) == kids.end()) {
                    kids.push_back(segKey);
                }
            }
            if (slash == std::string::npos) {
                break;
            }
            parent = segKey;
            pos = slash + 1;
        }
        nodes[key].isDir = e.isDir;
        nodes[key].isSymlink = e.isSymlink;
        displayPath[key] = e.path;
        if (e.isSymlink) {
            ++out.symlinkCount;
        }
    }

    // ---- 物化(排序 + 每目录上限 + 节点预算 + 深度上限)--------------------------
    // 排序:目录在前、名字升序(与 ui/Pages/ServerFilesPage.xaml.cpp:203-210 同规则,
    // 也与收集器的排序一致 ⇒ 两次看到的顺序稳定)。
    const auto sortKeys = [&](std::vector<std::string>& kids) {
        std::sort(kids.begin(), kids.end(), [&](const std::string& a, const std::string& b) {
            const bool ad = nodes[a].isDir;
            const bool bd = nodes[b].isDir;
            if (ad != bd) {
                return ad; // 目录在前
            }
            const std::string& an = displayPath[a];
            const std::string& bn = displayPath[b];
            const std::size_t slashA = an.rfind('/');
            const std::size_t slashB = bn.rfind('/');
            const std::string nameA = slashA == std::string::npos ? an : an.substr(slashA + 1);
            const std::string nameB = slashB == std::string::npos ? bn : bn.substr(slashB + 1);
            return nameA < nameB;
        });
    };

    std::size_t budget = limits.maxNodes;
    // std::function 递归(深度受 maxDepth 约束;decltype 自引用写法避免多一次分配)。
    std::function<void(const std::string&, int, BackupTreeNode&)> materialize =
        [&](const std::string& key, int depth, BackupTreeNode& node) {
            node.path = displayPath[key];
            node.name = node.path.empty() ? std::string()
                                          : node.path.substr(node.path.rfind('/') + 1);
            node.isDir = nodes[key].isDir;
            node.isSymlink = nodes[key].isSymlink;
            if (budget > 0) {
                --budget;
            }
            ++out.nodeCount;
            classifyNode(node, sel);

            const auto it = childrenOf.find(key);
            if (it == childrenOf.end() || node.isSymlink) {
                // 链接不展开(收集器也不进去);即使输入里带了它下面的东西,也不建。
                return;
            }
            if (depth >= limits.maxDepth) {
                node.truncated = true;
                node.hiddenChildren = static_cast<long long>(it->second.size());
                ++out.placeholderCount;
                out.degraded = true;
                return;
            }
            std::vector<std::string> kids = it->second;
            sortKeys(kids);
            const std::size_t total = kids.size();
            if (total > limits.maxChildrenPerDir) {
                kids.resize(limits.maxChildrenPerDir);
            }
            std::size_t kept = 0;
            for (const std::string& childKey : kids) {
                if (budget == 0) {
                    out.degraded = true;
                    break;
                }
                node.children.push_back(BackupTreeNode());
                materialize(childKey, depth + 1, node.children.back());
                ++kept;
            }
            if (kept < total) {
                // "…还有 N 项未列出"(§B8.2 的显式降级;勾选语义不受影响:状态按目录存)
                node.truncated = true;
                node.hiddenChildren = static_cast<long long>(total - kept);
                ++out.placeholderCount;
                // 注意:**每目录 400 项的上限不算整棵树降级**(degraded 只表示
                // "节点预算/深度不够,有的层级根本没建")。截断由节点自己的
                // truncated/hiddenChildren 表达,界面按它给出"还有 N 项未列出"。
            }
        };

    materialize("", 0, out.root);

    // 根自身的 classifyNode 会把 checkable 设成 false;这里补上"根永远可聚合"的语义。
    out.ok = true;
    if (out.skippedUnsafe > 0) {
        error = "有 " + std::to_string(out.skippedUnsafe)
                + " 项名字不符合相对路径规则,勾选树无法列出它们";
    }
    return true;
}

NodeCheck nodeCheckState(const BackupTreeNode& node, const BackupSelection& sel)
{
    if (!node.path.empty() && !node.checkable) {
        return NodeCheck::Unchecked; // 内置排除 / 链接:永远不勾
    }
    return aggregateCheck(node, sel);
}

const char* nodeCheckText(NodeCheck state)
{
    switch (state) {
    case NodeCheck::Checked:
        return "已勾选";
    case NodeCheck::Partial:
        return "部分勾选";
    case NodeCheck::Unchecked:
    default:
        return "未勾选";
    }
}

TreeStats treeStats(const BackupTreeNode& root, const BackupSelection& sel)
{
    TreeStats out;
    countStats(root, sel, out);
    return out;
}

// ============================================================================
// 二、勾选 ⇒ backup_content
// ============================================================================

BackupContent contentToggledNodeInTree(const BackupContent& base, const BackupTreeNode& root,
                                       const BackupTreeNode& node, bool checked)
{
    // 用户**此刻看到**的那一份选择(在 markUserEdited 之前取:它会把 present 翻成 true,
    // 从而把"缺字段 ⇒ 契约默认值"换成"有字段 ⇒ dirs 基线")。
    const BackupSelection current = selectionFromBackupContent(base);
    BackupContent out = base;
    markUserEdited(out);
    if (node.path.empty()) {
        return out; // 根不能直接勾(UI 拦着;这里当 no-op)
    }
    const std::string key = canonicalKey(node.path);

    if (checked) {
        // 勾一个被排除压住的子项:把那条**祖先排除**细化成"祖先的其它孩子"，
        // 而不是简单删掉祖先(删掉会把整个祖先目录放回来 —— 用户点的是子目录)。
        std::vector<std::string> refined;
        for (const std::string& raw : out.exclude) {
            const std::string cand = canonicalKey(raw);
            const bool strictAncestor =
                cand.size() < key.size() && keyIsSelfOrDescendantOf(key, cand);
            if (!strictAncestor) {
                if (cand != key && !keyIsSelfOrDescendantOf(cand, key)) {
                    refined.push_back(raw); // 与本次操作无关的排除:原样保留
                }
                continue; // 自身与本子树下的排除:这次要放回来
            }
            const BackupTreeNode* anc = findNode(root, cand);
            if (anc == nullptr) {
                // 树里找不到那个祖先(理论上不会):不保留它 —— 用户这一下必须生效,
                // 宁可回得多一点(祖先整棵回来),也不让复选框点了没反应。
                continue;
            }
            for (const BackupTreeNode& sibling : anc->children) {
                if (sibling.path.empty() || !sibling.checkable) {
                    continue; // 不可勾选的兄弟本来就不进包,写进去是噪音
                }
                const std::string sib = canonicalKey(sibling.path);
                if (keyIsSelfOrDescendantOf(key, sib)) {
                    continue; // 通往目标那条路上的节点:它必须留下来
                }
                pushUnique(refined, sibling.path);
            }
        }
        out.exclude = refined;
        applyCheck(out, node, key, /*keepAncestorExcludes=*/true);
        return out;
    }

    applyUncheck(out, node, key, current);
    return out;
}

BackupContent contentToggledNode(const BackupContent& base, const BackupTreeNode& node,
                                 bool checked)
{
    const BackupSelection current = selectionFromBackupContent(base);
    BackupContent out = base;
    markUserEdited(out);
    if (node.path.empty()) {
        return out;
    }
    const std::string key = canonicalKey(node.path);
    if (checked) {
        applyCheck(out, node, key, /*keepAncestorExcludes=*/false);
        return out;
    }
    applyUncheck(out, node, key, current);
    return out;
}

BackupContent contentSelectAll(const BackupContent& base, const BackupTreeNode& root)
{
    BackupContent out = base;
    markUserEdited(out);
    out.include.clear();
    out.exclude.clear();
    // 只写**根的直接子项**就够(命中"本身或后代"):全选 = 可勾选的顶层项全进 include。
    // 不可勾选的(内置排除/链接)**永远不写进 include** —— 写了也不会生效,只会骗人。
    for (const BackupTreeNode& child : root.children) {
        if (child.path.empty() || !child.checkable) {
            continue;
        }
        pushUnique(out.include, child.path);
    }
    return out;
}

BackupContent contentSelectNone(const BackupContent& base, const BackupTreeNode& root)
{
    // ★ 与 applyUncheck 同一条道理:枚举"要排除什么"必须站在**用户看到的那一份**上
    //   (present=false 时是契约默认值,mods/plugins/config 都开着)。
    const BackupSelection current = selectionFromBackupContent(base);
    BackupContent out = base;
    markUserEdited(out);
    out.include.clear();
    out.exclude.clear();
    // 全不选:光清空 include 不够 —— 基线里 includeWorlds 仍然是 true,第 5 步还会把
    // 根下的普通文件(server.properties/eula.txt 之类)放进来。所以只给"本来会放进来"
    // 的顶层项写排除(其余靠开关自己挡着,不用堆集合)。
    BackupSelection probe = current;
    probe.extraIncludes.clear();
    probe.extraExcludes.clear();
    for (const BackupTreeNode& child : root.children) {
        if (child.path.empty()) {
            continue;
        }
        if (decideEntry(child.path, child.isDir, probe).include) {
            pushUnique(out.exclude, child.path);
        }
    }
    return out;
}

bool backupPathIsSafeRelative(const std::string& raw, std::string& normalized)
{
    normalized.clear();
    const std::string norm = normalizeListEntry(raw);
    if (norm.empty()) {
        return false;
    }
    // 复用过滤器的安全闸(**不抄第二份规则**):
    //   · builtinExcluded() 对不安全路径返回 false(安全闸不归它管);
    //   · "开关全开"的选择里第 4 步不拦任何东西、第 5 步一律包含 ⇒ 此时
    //     decideEntry 说 include==false 只可能是第 0 步安全闸说的。
    if (builtinExcluded(norm, true)) {
        normalized = norm;
        return true;
    }
    if (!decideEntry(norm, false, allSwitchesOn()).include) {
        return false;
    }
    normalized = norm;
    return true;
}

std::string normalizeListEntry(const std::string& raw)
{
    // 只做"用户输入的手感"归一:去首尾空白、统一分隔符、去 '.' 段与重复分隔符、
    // 去末尾分隔符。**绝不动 ".."**、也**绝不丢掉前导分隔符**(那会把绝对路径变成
    // 看起来安全的相对路径 —— 安全闸的判断必须发生在原文/规范化后的事实上)。
    std::string trimmed = raw;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
        trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty()
           && (trimmed.back() == ' ' || trimmed.back() == '\t' || trimmed.back() == '\r'
               || trimmed.back() == '\n')) {
        trimmed.pop_back();
    }
    return canonicalKey(trimmed);
}

bool contentAddExtraInclude(BackupContent& content, const std::string& raw, std::string& error)
{
    error.clear();
    std::string norm;
    if (!backupPathIsSafeRelative(raw, norm)) {
        error = "只接受服务器目录下的相对路径(不能是绝对路径、不能含 '..'、不能是空的)。";
        return false;
    }
    const bool runningData = content.hasSwitches ? content.switches.includeRunningData
                                                 : dirsModeSwitchBaseline().includeRunningData;
    if (builtinExcluded(norm, runningData)) {
        // §C-7:内置排除不可被用户清单覆盖 ⇒ **响亮拒绝**。安静收下才是坏结果:
        // 用户以为加上了,包里其实永远没有这一项。
        BackupSelection probe = selectionFromBackupContent(content);
        probe.extraExcludes.clear();
        error = std::string("这一项不能进备份包:") + decideEntry(norm, false, probe).reason
                + "。内置排除规则不允许被额外包含覆盖。";
        return false;
    }
    markUserEdited(content);
    eraseWhere(content.exclude, [&](const std::string& e) { return canonicalKey(e) == norm; });
    pushUnique(content.include, norm);
    return true;
}

bool contentAddExtraExclude(BackupContent& content, const std::string& raw, std::string& error)
{
    error.clear();
    std::string norm;
    if (!backupPathIsSafeRelative(raw, norm)) {
        error = "只接受服务器目录下的相对路径(不能是绝对路径、不能含 '..'、不能是空的)。";
        return false;
    }
    markUserEdited(content);
    eraseWhere(content.include, [&](const std::string& e) { return canonicalKey(e) == norm; });
    pushUnique(content.exclude, norm);
    return true;
}

bool contentRemoveListEntry(std::vector<std::string>& list, const std::string& raw)
{
    const std::string key = canonicalKey(raw);
    const std::size_t before = list.size();
    eraseWhere(list, [&](const std::string& e) { return canonicalKey(e) == key; });
    return list.size() != before;
}

std::vector<std::string> worldDirsFromServerProperties(const std::string& propsText)
{
    std::string level = "world"; // 没有 server.properties / 没有 level-name:MC 默认名
    std::size_t pos = 0;
    while (pos <= propsText.size()) {
        const std::size_t nl = propsText.find('\n', pos);
        const std::size_t end = (nl == std::string::npos) ? propsText.size() : nl;
        std::string line = propsText.substr(pos, end - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        std::size_t b = 0;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) {
            ++b;
        }
        if (b < line.size() && line[b] != '#' && line[b] != '!') {
            const std::size_t eq = line.find('=', b);
            if (eq != std::string::npos) {
                const std::string key = canonicalKey(line.substr(b, eq - b));
                const std::string value = line.substr(eq + 1);
                if (key == "level-name" && !value.empty()) {
                    level = value;
                }
            }
        }
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 1;
    }
    // level-name 本身也可能是"目录名里的脏东西"(用户手写 ./.. 之类):让它过一遍
    // 同一套安全闸,不合法就退回默认名 —— 迁移产物绝不许把不安全路径写进清单。
    std::string safe;
    if (!backupPathIsSafeRelative(level, safe)) {
        safe = "world";
    }
    return { safe, safe + "_nether", safe + "_the_end" };
}

std::string backupContentSummaryLine(const BackupContent& content)
{
    if (!content.present) {
        return "还没有自定义备份内容(按默认规则)";
    }
    std::string out = "备份内容:包含 " + std::to_string(content.include.size()) + " 项,排除 "
                      + std::to_string(content.exclude.size()) + " 项";
    if (content.hasSwitches) {
        out += " · 按预设开关";
    } else if (content.migratedFrom == kBackupContentMigratedFromAutoSel) {
        out += " · 由旧配置迁移后已自定义";
    } else {
        out += " · 按目录自定义";
    }
    out += " · 内置排除 " + std::to_string(excludedRuleCount()) + " 类不可勾选";
    return out;
}

bool backupContentChanged(const BackupContent& a, const BackupContent& b)
{
    return backupContentToJson(a) != backupContentToJson(b);
}

// ============================================================================
// 三、卡片状态派生
// ============================================================================

CardState deriveServerCardState(const CardFacts& facts)
{
    CardState out;
    const auto badge = [&out](const char* token) { out.badges.push_back(token); };
    const auto detail = [&out](const std::string& text) {
        if (!text.empty()) {
            out.detail = text;
        }
    };

    // ---- 可写性:配置读不出来 / 形状坏 ⇒ **只读,绝不回写** --------------------
    // 纪律出处:core/CCGSLBackupContentStore.h:16-19(缺字段不是"全不选")与
    // §B8.6 的权威排序 —— 拿默认值去覆盖用户的未知选择是这里唯一不能犯的错。
    if (!facts.configReadable) {
        out.writable = false;
        out.canEditContent = false;
        badge(kCardBadgeReadOnly);
        detail(facts.configError.empty() ? std::string("读不到这台服务器的配置,备份内容只读。")
                                         : facts.configError);
    }
    if (facts.corrupt) {
        out.writable = false;
        out.canEditContent = false;
        badge(kCardBadgeCorrupt);
        // 形状坏时**必须**说出人话。configError 为空也要有话说 —— 静默的只读
        // 比不给只读更糟(用户会以为"点了没反应")。
        detail(facts.configError.empty()
                   ? std::string("这台服务器的备份内容形状读不懂(已按默认规则处理,"
                                 "没有改动它的配置;改内容前请先备份 serverconfig/<名字>/"
                                 "CCGSLServerConfig.json)")
                   : facts.configError);
    }
    if (facts.legacyUnreadable) {
        badge(kCardBadgeLegacyBad);
        detail(facts.configError);
    }

    // ---- 备份内容的来路(§B8.6 / §C-6) ---------------------------------------
    if (facts.migrated) {
        badge(kCardBadgeMigrated);
    } else if (facts.custom) {
        badge(kCardBadgeCustom);
    } else if (facts.source == SelectionSource::ContractDefaults) {
        badge(kCardBadgeDefaults);
    }

    // ---- 目录状态(§B7.2 的三类错误态) --------------------------------------
    if (!facts.dirExists) {
        badge(kCardBadgeDirMissing);
        out.canBackup = false;
        detail("服务器目录不存在:" + facts.dir + "(先在「管理」页确认目录,或把服务器建回来)");
    } else if (!facts.dirReadable) {
        badge(kCardBadgeDirUnreadable);
        out.canBackup = false;
        detail("服务器目录不可读(权限或占用):" + facts.dir);
    }
    if (facts.external) {
        badge(kCardBadgeExternal);
    }
    if (facts.running) {
        badge(kCardBadgeRunning);
    }
    if (!facts.hasBackup) {
        badge(kCardBadgeNoBackup);
    }
    if (facts.treeDegraded) {
        badge(kCardBadgeTreeDegraded);
    }
    if (!facts.treeError.empty()) {
        badge(kCardBadgeTreeError);
        detail(facts.treeError);
    }

    // ---- 一行概要(卡片上"这套备份内容是什么") --------------------------------
    out.summaryLine = facts.summary.empty() ? std::string("备份内容:默认规则") : facts.summary;
    if (!facts.lastText.empty()) {
        out.summaryLine += " · " + facts.lastText;
    }
    return out;
}

const char* cardBadgeText(const std::string& token)
{
    if (token == kCardBadgeMigrated) {
        return "从旧配置迁移而来";
    }
    if (token == kCardBadgeCustom) {
        return "已按目录自定义";
    }
    if (token == kCardBadgeDefaults) {
        return "默认备份内容";
    }
    if (token == kCardBadgeReadOnly) {
        return "只读:配置读不出来";
    }
    if (token == kCardBadgeCorrupt) {
        return "只读:备份内容形状坏";
    }
    if (token == kCardBadgeLegacyBad) {
        return "旧云备份配置读不了(没有改动任何服务器)";
    }
    if (token == kCardBadgeDirMissing) {
        return "服务器目录不存在";
    }
    if (token == kCardBadgeDirUnreadable) {
        return "目录不可读/无权限";
    }
    if (token == kCardBadgeExternal) {
        return "外部目录";
    }
    if (token == kCardBadgeRunning) {
        return "运行中";
    }
    if (token == kCardBadgeNoBackup) {
        return "还没有备份";
    }
    if (token == kCardBadgeTreeDegraded) {
        return "目录项太多:勾选树只列出前若干项(勾选按目录生效,未列出的项随父目录)";
    }
    if (token == kCardBadgeTreeError) {
        return "目录树读不出来";
    }
    return nullptr;
}

} // namespace cloud
} // namespace ccgsl
