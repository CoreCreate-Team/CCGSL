/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档 · 「按该服务器真实目录自定义勾选」的**纯逻辑**层(SPEC §B7.1 / §B8.1-§B8.5,P5+P7)
 *
 * 这一层只做三件事,而且都不碰文件系统、不碰 winrt:
 *   ① 把一次**目录列举的结果**(相对路径 + 是不是目录 + 是不是链接)建成可勾选的树;
 *   ② 把树上的勾/取消/全选/全不选翻译成 backup_content 的 include/exclude(**唯一实现**);
 *   ③ 把"这台服务器的卡片该显示什么状态"从事实派生出来(含"只读,不许回写"的判定)。
 *
 * 为什么必须单独成一层(三条理由,每条都有代码事实):
 *   1. **判定权只有一份**:某个条目最终进不进包,由 core/CCGSLBackupFilter.h 的
 *      decideEntry() 说了算。树上的三态**不另写一套匹配规则**,而是直接拿
 *      decideEntry() 的结果聚合出来 —— 于是"界面上看起来勾了"与"包里真的有"不可能
 *      分叉(抄一份的下场是两处规则漂移,CCGSLBackupFilter.h:13-15)。
 *   2. **§C-7 的双向要求**:内置排除(13 条)**不可勾选**且原因串用规则原文;
 *      同时"额外包含"通道必须仍然可用(libraries/ / versions/ / 根核心 jar / 用户
 *      自己的目录)。两件事都落在这一层,一起被判据钉住,不会只做一半。
 *   3. **能在 macOS 上单编回归**(§H.3 明写 P2/P3 的纯逻辑部分可以)。真正的目录遍历
 *      与窗口控件在 Windows 侧:core/CCGSLBackupTreeScan.h(扫描)+
 *      ui/Pages/CloudSavePageServerCards.cpp(界面)。
 *
 * **目录树覆盖哪一棵树**(照 SPEC 6:117 的两棵树):只覆盖**服务器目录**那一棵
 * (serverRootDir/<name>/…)。第二棵 treeconfig/<name>/ 里的 json 是 SPEC 6:117 的
 * 默认包含、不受任何开关约束(CCGSLBackupFilter.h:41-43),所以**不进**勾选树 ——
 * 让用户能取消它,等于让用户能做出"恢复后配置全丢"的选择。卡片上以一句摘要说明它
 * 一定在包里。
 *
 * **链接/junction 与打包收集器同语义**(§B8.1 的硬要求):收集器 `entry.is_symlink()`
 * ⇒ `continue`(core/CCGSLCloudBackup.cpp:265-267,理由原文"不跟随链接:避免自指/越界")。
 * 树上仍然把链接**显示**出来(用户要看得见目录里有什么),但标成**不可勾选**并给出
 * "链接(不参与备份)"的原因 —— 否则会出现"界面上有、包里没有"的两套现实。
 */
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "CCGSLBackupFilter.h" // BackupContent / BackupSelection / decideEntry / builtinExcluded

namespace ccgsl {
namespace cloud {

// ============================================================================
// 一、由真实目录的列举结果建树
// ============================================================================

// 一次目录列举的**一条**。路径是相对服务器根目录的 UTF-8 相对路径、'/' 分隔
// (与 decideEntry 认的写法一致)。目录自身也占一条(node 才能带出"空目录")。
struct TreeInputEntry {
    std::string path;        // "world"、"world/level.dat"
    bool isDir = false;
    bool isSymlink = false;  // 链接/junction:树上显示、不可勾选、不参与备份
};

// 上限(§B8.2 / §C-4 的落地值)。**这是"只显示这么多",不是"只有这么多"** ——
// 勾选状态按**目录**存,没渲染出来的兄弟项随父目录隐含(见 contentToggledNode)。
struct TreeLimits {
    std::size_t maxChildrenPerDir = 400; // ui/Pages/ServerFilesPage.xaml.cpp:36-38 的既有口径
    std::size_t maxNodes = 200000;       // §B8.2 建议的降级阈值(超出 ⇒ degraded 显式告知)
    int maxDepth = 24;                   // 防御性兜底(异常深/自指的目录结构不该拖死扫描)
};

struct BackupTreeNode {
    std::string name;   // 末段名("" = 根)
    std::string path;   // 相对服务器根('' = 根)
    bool isDir = false;
    bool isSymlink = false;
    // 能不能勾。**不可勾选只有两种来源**:① 命中内置排除表(§C-7:用户清单盖不动);
    // ② 链接/junction(收集器不跟随)。可选开关组(libraries/versions/根 jar/world…)
    // **一律可勾选** —— 它们正是 §C-7 保留的"额外包含"逃生舱,标成不可勾选会让
    // §B11 判据 8②("只勾 world 与 mods")与"按目录自定义"整个需求失去意义。
    bool checkable = false;
    std::string reason; // 不可勾选的原因。命中内置排除时是**规则原文**(规则形状开头)
    bool truncated = false;      // 这个目录下面还有没列出来的项(§B8.2 的「还有 N 项」)
    long long hiddenChildren = 0;// 没列出来的条数(仅展示用;勾选语义不受影响)
    std::vector<BackupTreeNode> children;
};

struct BackupTree {
    bool ok = false;
    bool degraded = false;          // 节点数超上限:只索引到 maxDepth 层(显式告知,不静默)
    std::size_t nodeCount = 0;      // 含根
    std::size_t symlinkCount = 0;
    std::size_t placeholderCount = 0; // 被截断的目录数
    // 名字不符合"安全相对路径"的条目:勾选树表达不了它们(它们仍按默认规则处理)。
    // 计数而非静默丢弃:静默跳过 = 用户以为树就是全部(与 §B8.2 的降级同理)。
    std::size_t skippedUnsafe = 0;
    BackupTreeNode root;            // path=="" 的根;children = 服务器根下的直接子项
};

// 建树。**输入必须已经过了链接判定**(Windows 侧扫描器做,core/CCGSLBackupTreeScan.h):
// 本层不碰 std::filesystem —— 窄字符 fs 接口在 Windows 上按 CP_ACP 解释,
// `serverconfig/生存服/` 会被解析成乱码(CCGSLBackupFilter.h:17-22 的同一条纪律)。
// sel 只用于两件事:① 决定 session.lock 这一条(includeRunningData)参不参与;
//                  ② 生成不可勾选节点的原因串(仍然是规则原文)。
// 返回 false 只在"输入本身坏了"(空路径 / 含 '..' / 绝对路径 —— 上层扫描器不该给它)。
bool buildBackupTree(const std::vector<TreeInputEntry>& entries, const TreeLimits& limits,
                     const BackupSelection& sel, BackupTree& out, std::string& error);

// 三态(§B8.4:「树节点三态(全选 / 部分 / 全不选)」)。
// 实现口径:对**可勾选**的子项聚合,每个叶子用自己的 decideEntry() 结果 ——
// 于是"没勾的 config/ 显示为未勾选"与"config/ 里的 *.log 不进包"这两件事同时成立。
enum class NodeCheck {
    Unchecked,
    Partial,
    Checked,
};
NodeCheck nodeCheckState(const BackupTreeNode& node, const BackupSelection& sel);

// 三态的人话(不许只靠颜色表达状态)。UI 直接显示;测试也断言它非空。
const char* nodeCheckText(NodeCheck state);

// 统计(**父节点与子节点分别计入**,所以 checked 不是"进包条目数",而是"树上被判为
// 已勾选的节点数"——用于给用户一句"共 N 项可勾选,已勾 M 项")。
struct TreeStats {
    long long total = 0;        // 全部节点(含根)
    long long checkable = 0;
    long long checked = 0;      // 可勾选且当前判定为"进包"的节点
    long long builtinExcluded = 0; // 不可勾选且非链接(= 命中内置排除表)
    long long symlinks = 0;
};
TreeStats treeStats(const BackupTreeNode& root, const BackupSelection& sel);

// ============================================================================
// 二、勾选 ⇒ backup_content(唯一落点;UI 只调这里,不自己拼清单)
// ============================================================================
//
// 全部函数的共同前提:**base 是这台服务器当前的内容**(来自
// resolveBackupSelectionForServer)。base.present==false(这台服务器还没有自己的
// 意见)也照常工作:先按 dirs 模式的开关基线展开成空清单,再叠加这次改动。
//
// ★ 一旦用户**显式**在树上动过手,内容里的 switches 就不再是权威(用户的意思比
//   预设/迁移产物新)⇒ 所有写操作都把 hasSwitches 清成 false,而 migratedFrom
//   作为**来路记录**保留(§C-6 的一次性迁移标记;它不影响判定)。

// 编辑器实际修改前,保留缺失 backup_content 时界面已经显示为勾选的默认项。
// 仅供 UI 适配使用;底下 contentToggledNode* 的程序化“指定选择”语义不变。
// 在副本上调用;只有本次操作成功才提交,打开/取消/拒绝输入都不制造待保存变化。
inline BackupContent materializeDefaultsForEditor(const BackupContent& base,
                                                  const MigrationInputs& inputs)
{
    if (base.present) {
        return base; // 已有目录选择或迁移产物不重新套用默认值。
    }
    BackupContent out = backupContentFromSelection(selectionFromBackupContent(base), inputs);
    out.migratedFrom.clear(); // 这是编辑器默认值投影,不是旧 auto.sel 迁移。
    return out;
}

// 勾/取消一个节点。checked=true ⇒ 该子树整体进包;false ⇒ 整体不进包。
// 父节点取消勾选时**把父节点写进 exclude**,而不是逐个删子项(§B8.4:保持集合小)。
BackupContent contentToggledNode(const BackupContent& base, const BackupTreeNode& node,
                                 bool checked);

// 同上,但**拿着整棵树**(界面弹窗里就是这种情况,而且只有它有树):
// 勾一个"被祖先排除压住"的子项时,把那条粗粒度的祖先排除**细化**成"祖先的其它孩子"
// 各自的排除,而不是简单删掉祖先 —— 否则用户点了一个子目录,结果整个祖先目录都回来了
// (比用户要的多,虽然不丢数据,但与他看到的不一致)。node 必须是 root 下的节点。
BackupContent contentToggledNodeInTree(const BackupContent& base, const BackupTreeNode& root,
                                       const BackupTreeNode& node, bool checked);

// 全选 / 全不选(作用在**可勾选**的项上;内置排除项永远不会被写进 include)。
BackupContent contentSelectAll(const BackupContent& base, const BackupTreeNode& root);
BackupContent contentSelectNone(const BackupContent& base, const BackupTreeNode& root);

// 「额外包含 / 额外排除」通道(§C-7 的双向判据里的另一半)。
// raw 是用户在输入框里敲的相对路径(允许反斜杠与末尾分隔符)。
//  - **不安全路径**(绝对路径 / 含 '..' / 控制字符 / 空)⇒ 拒绝,error 给可执行文案;
//  - 额外包含落在**内置排除表**上 ⇒ 拒绝,error = 该条规则的**原文**
//    (安静接受才是坏结果:用户以为勾上了,包里其实没有 —— §C-7 收紧后的必然结论);
//  - 其余照收(内含"可选开关组"的覆盖,这就是逃生舱)。
bool contentAddExtraInclude(BackupContent& content, const std::string& raw, std::string& error);
bool contentAddExtraExclude(BackupContent& content, const std::string& raw, std::string& error);
// 从清单里去掉一项(大小写/分隔符/末尾分隔符都按同一套规范化比对)。返回是否真的去掉。
bool contentRemoveListEntry(std::vector<std::string>& list, const std::string& raw);

// 该路径能不能作为用户清单条目(不安全路径 ⇒ false)。归一化结果写进 normalized。
// 实现**复用**过滤器的安全闸(不抄第二份规则):内置排除表对不安全路径返回 false,
// 而"全开"的选择里第 4 步不会拦任何东西 ⇒ 此时 include==false 只可能是安全闸说的。
bool backupPathIsSafeRelative(const std::string& raw, std::string& normalized);
// 归一化(只做去空白/统一分隔符/去首尾分隔符;不做大小写折叠 —— 匹配由过滤器负责)。
std::string normalizeListEntry(const std::string& raw);

// level-name 家族(§B8.3 的迁移展开要用它,§B8.1 的勾选树不需要)。
// propsText = `<服务器目录>/server.properties` 的**原文**(读不到就传空串)。
// 与 core/CCGSLCloudBackup.cpp:132-158(readLevelName + applyWorldNameGap)同语义:
// 没有 server.properties / 没有 level-name ⇒ Minecraft 默认名 "world"。
// 为什么在这里再写一次"解析":那一份是**收集阶段读文件**的实现(匿名命名空间里,
// 拿不到);这里只做"给定原文 ⇒ 三个目录名"的纯解析,读文件仍由调用方做一次,
// 于是迁移投影与收集阶段看到的是同一个 level-name(不是两处各猜一个)。
std::vector<std::string> worldDirsFromServerProperties(const std::string& propsText);

// 一次改动的落盘前后摘要(UI 显示"这次改了什么";也用于判据的可读性)。
std::string backupContentSummaryLine(const BackupContent& content);

// 这次编辑到底改没改内容(UI 保存前用它决定"要不要落盘")。
// 为什么必须用它:**present=false**(这台服务器还没有自己的意见,走的是契约默认值)
// 时,如果用户只是打开弹窗看了一眼就点保存,写下去的会是"两个空清单" ⇒ 读回来变成
// "有意见,且全不选",与 §B11 判据 8④(缺字段 = 契约默认值,不是全不选)正面冲突。
// 比较用**序列化后的字节**(键序归一)⇒ "一字未变"一定返回 false。
bool backupContentChanged(const BackupContent& a, const BackupContent& b);

// ============================================================================
// 三、卡片状态派生(§B7.1 的显示项 / §B7.2 的错误态 / "只读不回写"的判定)
// ============================================================================
//
// 输入是**事实**(全部由调用方读出来),输出是**状态**。刻意做成纯函数:
// "配置读不出来 ⇒ 只读" 这条纪律不依赖任何一个控件存在。

struct CardFacts {
    std::string name;
    std::string dir;          // 服务器目录的绝对路径(显示用)
    bool dirExists = false;   // §B7.2 错误态①:目录不存在
    bool dirReadable = true;  // §B7.2 错误态②:目录不可读/无权限
    bool external = false;    // extra_data.external_dir 非空 ⇒「外部目录」标记
    bool running = false;
    bool hasBackup = false;
    std::string lastAt;
    long long lastBytes = 0;
    std::string lastState;
    std::string lastText;     // 已格式化的一行("2026-09-21 10:00 · 1.7 GB · 2 卷");UI 给
    int partsReady = 0;
    int partCount = 0;
    // 每服务器配置(serverconfig/<name>/CCGSLServerConfig.json)读不出来 ⇒
    // 只读:不许拿默认值去覆盖用户的文件(§B8.6 / CCGSLBackupContentStore.h:16-19)。
    bool configReadable = true;
    std::string configError;  // 人话原因(= r.detail 或读失败原因);可为空串
    std::string summary;      // 一行摘要(通常 = filterSummary(r.sel))
    SelectionSource source = SelectionSource::ContractDefaults;
    bool migrated = false;      // 内容来自旧全局 auto.sel 的一次性迁移(未再改过)
    bool corrupt = false;       // backup_content 形状坏 ⇒ 只读、不回写
    bool legacyUnreadable = false; // 旧 cloud_backups.json 读到但坏了 ⇒ 响亮
    bool custom = false;        // 用户按目录自定义过(include/exclude 有内容)
    bool treeDegraded = false;  // 目录树超上限降级(要说出来,不能假装看全了)
    std::string treeError;      // 目录树扫描失败原因
};

// 稳定 token(UI 翻人话,测试断言 token 集合)。**不用颜色表达状态**。
inline constexpr auto kCardBadgeMigrated = "migrated-from-auto-sel";
inline constexpr auto kCardBadgeCustom = "custom-by-directory";
inline constexpr auto kCardBadgeDefaults = "default-selection";
inline constexpr auto kCardBadgeReadOnly = "readonly-config";
inline constexpr auto kCardBadgeCorrupt = "content-corrupt";
inline constexpr auto kCardBadgeLegacyBad = "legacy-config-unreadable";
inline constexpr auto kCardBadgeDirMissing = "server-dir-missing";
inline constexpr auto kCardBadgeDirUnreadable = "server-dir-unreadable";
inline constexpr auto kCardBadgeExternal = "external-dir";
inline constexpr auto kCardBadgeRunning = "running";
inline constexpr auto kCardBadgeNoBackup = "no-backup-yet";
inline constexpr auto kCardBadgeTreeDegraded = "tree-degraded";
inline constexpr auto kCardBadgeTreeError = "tree-unavailable";

struct CardState {
    std::vector<std::string> badges; // 见上面 kCardBadge*
    bool writable = true;            // false ⇒ 勾选结果**不许回写**(只读)
    bool canBackup = true;           // false ⇒ 这台服务器现在不能备份(并给 detail)
    bool canEditContent = true;      // false ⇒ 连"备份内容"弹窗都只能看
    std::string detail;              // 必须显示的人话原因(空 = 无异常)
    std::string summaryLine;         // 卡片上那一行"备份内容概要"
};

CardState deriveServerCardState(const CardFacts& facts);
const char* cardBadgeText(const std::string& token); // token ⇒ 人话(未知 token ⇒ nullptr)

} // namespace cloud
} // namespace ccgsl

using ccgsl::cloud::BackupTree;
using ccgsl::cloud::BackupTreeNode;
using ccgsl::cloud::CardFacts;
using ccgsl::cloud::CardState;
using ccgsl::cloud::NodeCheck;
using ccgsl::cloud::TreeInputEntry;
using ccgsl::cloud::TreeLimits;
using ccgsl::cloud::TreeStats;
