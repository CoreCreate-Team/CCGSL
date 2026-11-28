/*
 * CCGSL · 恢复流程(P4)纯逻辑实现 —— 见头文件里的口径说明。
 * 本 TU **不碰文件系统、不碰 winrt**:一切"事实"由调用方喂进来(为的是判据能在
 * macOS 上直接跑红/绿,以及"同一份判定只有一处"这条纪律)。
 */
#include "CCGSLRestoreFlow.h"

#include <algorithm>
#include <set>

namespace ccgsl {
namespace cloud {

namespace {

// 包内/目标相对路径归一:反斜杠 → 正斜杠、去前导斜杠、去尾斜杠、去 "./"。
std::string normalizeRel(std::string p)
{
    std::replace(p.begin(), p.end(), '\\', '/');
    while (!p.empty() && p.front() == '/') {
        p.erase(p.begin());
    }
    while (p.size() >= 2 && p[0] == '.' && p[1] == '/') {
        p.erase(0, 2);
    }
    while (!p.empty() && p.back() == '/') {
        p.pop_back();
    }
    return p;
}

bool pathInList(const std::vector<std::string>& list, const std::string& normalized)
{
    for (const std::string& raw : list) {
        if (normalizeRel(raw) == normalized) {
            return true;
        }
    }
    return false;
}

// 清单条目里有没有某个前缀(用于 libraries/ versions/)
bool hasPrefixEntry(const std::vector<std::string>& normalizedPaths, const std::string& prefix)
{
    for (const std::string& p : normalizedPaths) {
        if (p.rfind(prefix, 0) == 0) {
            return true;
        }
    }
    return false;
}

std::string joinPaths(const std::vector<std::string>& v)
{
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        out += (i == 0 ? "" : "、") + v[i];
    }
    return out;
}

// 本次生效的选择可用吗(至少一棵树 / 一个开关 / 一条额外规则)。
// ⚠ 为什么**不**要求 manifest.hasContent:那一项是"该服务器的 backup_content 投影在不在",
//   而合法的包完全可以是"该服务器没有自己的 backup_content、走契约默认值"(
//   selection_source=contract_defaults;判据见 P2 的 119 条)。把它当成"内容不可用"
//   会把这一整类正常包判死(实测:--dev-cloudupload 的逐卷恢复与 --dev-cloudsched 的
//   恢复用例当场变红 —— 它们的夹具就是"没有 per-server backup_content"的那种)。
//   内容可用性真正要拦的是"一个开关都没开 / 一条规则都没有 = 恢复不出东西"。
bool selectionUsable(const BackupSelection& sel)
{
    return sel.includeWorlds || sel.includeMods || sel.includePlugins || sel.includeConfig
        || sel.includeCoreJar || sel.includeLibraries || sel.includeVersions
        || sel.includeRunningData || !sel.extraIncludes.empty() || !sel.extraExcludes.empty();
}

} // namespace

// ================================================================ 一、七步状态机

const char* restoreStepName(RestoreStep step)
{
    switch (step) {
    case RestoreStep::SelectBackupAndName:  return "选定备份并定名";
    case RestoreStep::DownloadAndVerify:    return "下载全部分卷并逐卷校验";
    case RestoreStep::ReadManifest:         return "读包内清单并核对";
    case RestoreStep::ConfirmBeforeApply:   return "展示将要恢复什么并确认";
    case RestoreStep::RegisterTargetServer: return "登记目标服务器";
    case RestoreStep::ApplyFiles:           return "落地文件";
    case RestoreStep::ApplyConfig:          return "应用配置(三层)";
    case RestoreStep::Report:               return "出恢复记录";
    case RestoreStep::PreStartCheckAndLaunch: return "启动前置校验并启动";
    }
    return "未知步骤";
}

const char* restoreStepSpecRef(RestoreStep step)
{
    switch (step) {
    case RestoreStep::SelectBackupAndName:  return "SPEC §B10.4 步骤 1";
    case RestoreStep::DownloadAndVerify:    return "SPEC §B12.3 步骤 3";
    case RestoreStep::ReadManifest:         return "SPEC §B10.4 步骤 2 / §B12.3 步骤 4";
    case RestoreStep::ConfirmBeforeApply:   return "SPEC §B12.3 步骤 5(C4:下载后、应用前确认)";
    case RestoreStep::RegisterTargetServer: return "SPEC §B10.4 步骤 3(硬约束 2)";
    case RestoreStep::ApplyFiles:           return "SPEC §B10.4 步骤 4 / §B12.3 步骤 6";
    case RestoreStep::ApplyConfig:          return "SPEC §B10.4 步骤 5 / §B12.3 步骤 7";
    case RestoreStep::Report:               return "SPEC §B12.3 步骤 8 / §B10.3";
    case RestoreStep::PreStartCheckAndLaunch: return "SPEC §B10.4 步骤 6 / §B10.4 步骤 7";
    }
    return "";
}

std::vector<RestoreStepMapEntry> restoreStepMap()
{
    std::vector<RestoreStepMapEntry> out;
    for (int i = 1; i <= kRestoreStepCount; ++i) {
        const RestoreStep s = static_cast<RestoreStep>(i);
        out.push_back({ s, restoreStepName(s), restoreStepSpecRef(s) });
    }
    return out;
}

RestoreStepDecision enterRestoreStep(RestoreRunState& st, RestoreStep next)
{
    const int cur = static_cast<int>(st.step);
    const int want = static_cast<int>(next);
    // 推进的**唯一入口**:闸门全过才真的改 step(调用方不许自己写 st.step)。
    const auto allow = [&st, next]() {
        st.step = next;
        return RestoreStepDecision{ true, "" };
    };
    if (st.cancelled) {
        return { false, "已取消:本次恢复不会再推进任何步骤" };
    }
    // 只许"下一步",不许跳步、不许回头(跳步 = 绕过闸门)。
    if (want != cur + 1) {
        return { false, std::string("不许跳步:当前是『") + restoreStepName(st.step)
                            + "』,只能进入下一步『"
                            + restoreStepName(static_cast<RestoreStep>(cur + 1)) + "』" };
    }
    switch (next) {
    case RestoreStep::DownloadAndVerify:
        if (st.targetIsNewServer && !st.nameValidated) {
            return { false, "新服务器名还没过校验(SPEC §B10.4 步骤 1 要求走 "
                            "CCGSLServerManager::validate,不许自己拼路径)" };
        }
        return allow();
    case RestoreStep::ReadManifest:
        return allow();
    case RestoreStep::ConfirmBeforeApply:
        if (!st.manifestVerified) {
            return { false, "包内清单还没核对通过:不许在没核对之前让用户确认" };
        }
        return allow();
    case RestoreStep::RegisterTargetServer:
        if (!st.userConfirmed) {
            return { false, "用户还没确认『将要恢复什么』(SPEC §B12.3 步骤 5)" };
        }
        return allow();
    case RestoreStep::ApplyFiles: {
        // ★ 硬约束 1(顺序铁律)+ 硬约束 2(显式登记)都在这道闸门上。
        const HardConstraintResult h1 = checkHardConstraint1Order(st);
        if (!h1.ok) {
            return { false, std::string("硬约束 1(先 createServer 成功再 restore):") + h1.violation };
        }
        const HardConstraintResult h2 = checkHardConstraint2ExplicitRegistration(st);
        if (!h2.ok) {
            return { false, std::string("硬约束 2(必须显式登记):") + h2.violation };
        }
        return allow();
    }
    case RestoreStep::ApplyConfig:
        if (!st.filesApplied) {
            return { false, "文件还没落地:配置的落地必须排在文件之后(否则清单与目录对不上)" };
        }
        return allow();
    case RestoreStep::Report:
        if (!st.applyStarted) {
            return { false, "还没开始应用:没有可报告的结果" };
        }
        return allow();
    case RestoreStep::PreStartCheckAndLaunch:
        if (!st.configApplied && !st.applyStarted) {
            return { false, "配置还没处理完:启动前校验会读到半成品" };
        }
        return allow();
    case RestoreStep::SelectBackupAndName:
        break;
    }
    return { false, "未知步骤" };
}

RestoreStepDecision cancelRestoreRun(RestoreRunState& st)
{
    if (st.applyStarted) {
        // 应用已经开始:取消 = 不再往下走,但**不许**回滚已落地的文件
        // (硬约束 1 的反面:任何 remove_all(serverDir) 都会删掉刚恢复的数据)。
        st.cancelled = true;
        return { true, "已取消后续步骤;已经落地的文件**不回滚**(不会删你刚恢复的数据)" };
    }
    st.cancelled = true;
    return { true, "已取消:目标目录一个字节都没动(临时物由调用方清理)" };
}

// ================================================================ 二、两条硬约束

HardConstraintResult checkHardConstraint1Order(const RestoreRunState& st)
{
    HardConstraintResult r;
    r.specRef = "SPEC §B10.4 硬约束 1";
    if (st.restoreStartedBeforeCreateServer) {
        r.violation = "restore 在 createServer 之前就开始了 —— createServer 的失败回滚会执行 "
                      "remove_all(serverDir(name)),会把刚恢复的整棵目录删掉";
        return r;
    }
    if (!st.targetIsNewServer) {
        // 恢复到**既有**目标:没有 createServer 参与 ⇒ 顺序铁律的实质只有一条:
        // 目标必须**真的存在**(serverDir() 只是字符串拼接;不存在的目录不构成恢复目标,
        // 而"存在"的口径 = 在服务器列表里 **或** 目录已在盘上 —— 老入口 restoreBackup
        // 一直允许恢复到"用户自己建好的目录",这条不收紧,否则会静默打断既有用法)。
        if (!st.targetExists) {
            r.violation = "目标既不在服务器列表里,目录也不存在(serverDir() 只是拼接路径)";
            return r;
        }
        r.ok = true;
        return r;
    }
    if (!st.createServerAttempted) {
        r.violation = "还没调用 createServer 就直接进入落地阶段";
        return r;
    }
    if (!st.createServerOk) {
        r.violation = "createServer 没有返回成功(空串)⇒ 必须中止(此时目录是干净的),"
                      "绝不许继续往里恢复";
        return r;
    }
    if (!st.createdByThisCall) {
        r.violation = "目标服务器不是**本次调用**创建的(可能是别人建的/残留的)⇒ 不许往里恢复";
        return r;
    }
    if (!st.targetExists) {
        r.violation = "createServer 报成功但 serverExists(新名) 不是 true ⇒ 顺序前提不成立";
        return r;
    }
    r.ok = true;
    return r;
}

HardConstraintResult checkHardConstraint2ExplicitRegistration(const RestoreRunState& st)
{
    HardConstraintResult r;
    r.specRef = "SPEC §B10.4 硬约束 2";
    if (st.reliedOnRepairServerList) {
        r.violation = "流程指望 repairServerList() 自动登记 —— 它只在启动时跑一次"
                      "(AppInit.cpp:276-277 → CCGSLFileUtils.cpp:470-479),而且列表文件不存在时"
                      "只写一个空列表就返回,当次会话绝不会自动登记";
        return r;
    }
    if (!st.registeredExplicitly) {
        r.violation = "没有做显式登记(mkdir + 写全局列表 + 写 serverconfig/<name>/CCGSLServerConfig.json)";
        return r;
    }
    // "恢复完成后列表里有它 + serverconfig 那份写出来了"这两条证据是给**新建**服务器
    // 准备的(§B10.4 步骤 3 的显式登记就是为新服务器写的:它当次会话绝不会被
    // repairServerList 自动登记)。目标是**既有**服务器时,登记早于本流程,
    // 证据就是"它真的在列表里"(registeredExplicitly 已经覆盖)—— 不再要求重建这两条,
    // 否则会把"列表里有残留条目"的历史服务器挡在恢复之外(那不是本约束要管的事)。
    if (st.targetIsNewServer) {
        if (!st.targetInServerListAfterRestore) {
            r.violation = "恢复完成后 CCGSL_ServerList.json 里没有这台服务器";
            return r;
        }
        if (!st.serverConfigFileWritten) {
            r.violation = "serverconfig/<新名>/CCGSLServerConfig.json 没有写出来";
            return r;
        }
    }
    r.ok = true;
    return r;
}

HardConstraintResult checkRecoveredFilesSurviveRestoreFailure(const RollbackSafetyFacts& f)
{
    HardConstraintResult r;
    r.specRef = "SPEC §B11 判据 9k";
    if (!f.createServerBeforeRestore) {
        r.violation = "顺序反了:createServer 之前就开始 restore(这正是会把数据删掉的写法)";
        return r;
    }
    if (f.serverDirRemovedAfterApply) {
        r.violation = "应用开始之后有人 remove_all(serverDir) ⇒ 已恢复的文件被删掉了";
        return r;
    }
    if (f.applyStarted && f.restoreFailedAfterApply) {
        // 正确行为:失败只是中止,已落地的文件**仍在**。
        r.ok = true;
        return r;
    }
    if (!f.applyStarted) {
        r.violation = "没进到应用阶段:这条断言不成立(没有可保护的已恢复文件)";
        return r;
    }
    r.ok = true;
    return r;
}

// ================================================================ 三、包内清单逐条校验

RestorePackageVerification verifyRestorePackage(
    const std::vector<RestorePartInput>& parts,
    const std::function<long long(int partIndex, const std::string& path)>& sizeOfPart)
{
    RestorePackageVerification v;
    if (parts.empty()) {
        v.error = "一卷都没有下载到:无法核对包内清单";
        v.problems.push_back(v.error);
        return v;
    }
    v.downloadedParts = static_cast<int>(parts.size());

    std::set<int> seenIndex;
    for (const RestorePartInput& p : parts) {
        // ① 清单本身读得出来吗
        if (!p.manifest.ok) {
            v.contentUnavailable.push_back("第 " + std::to_string(p.downloadedIndex)
                                           + " 卷的包内清单读不出来:" + p.manifest.error);
            v.problems.push_back("清单不可读(第 " + std::to_string(p.downloadedIndex) + " 卷)");
            continue;
        }
        v.manifestPresent = true;
        if (p.manifest.version != kBackupManifestVersion) {
            v.problems.push_back("清单版本不认识: " + std::to_string(p.manifest.version));
        }
        // ② part_index / part_count 一致性
        if (p.manifest.partCount != v.downloadedParts) {
            v.partInconsistent.push_back(
                "第 " + std::to_string(p.downloadedIndex) + " 卷清单写 part_count="
                + std::to_string(p.manifest.partCount) + ",实际下载到 "
                + std::to_string(v.downloadedParts) + " 卷");
        }
        if (p.manifest.partIndex != p.downloadedIndex) {
            v.partInconsistent.push_back(
                "第 " + std::to_string(p.downloadedIndex) + " 卷清单写 part_index="
                + std::to_string(p.manifest.partIndex) + "(与实际卷号不符)");
        }
        if (!seenIndex.insert(p.downloadedIndex).second) {
            v.partInconsistent.push_back("第 " + std::to_string(p.downloadedIndex) + " 卷重复出现");
        }
        if (v.declaredPartCount == 0) {
            v.declaredPartCount = p.manifest.partCount;
        } else if (p.manifest.partCount != v.declaredPartCount) {
            v.partInconsistent.push_back("各卷清单的 part_count 互不相同("
                                         + std::to_string(v.declaredPartCount) + " vs "
                                         + std::to_string(p.manifest.partCount) + ")");
        }
        // ③ 内容可用性(选择为空 / 清单没有条目 ⇒ 这份包恢复不出东西来)
        if (!selectionUsable(p.manifest.effective)) {
            v.contentUnavailable.push_back("第 " + std::to_string(p.downloadedIndex)
                                           + " 卷的内容选择不可用(backup_content 缺 / 开关全关)");
        }
        if (p.manifest.entries.empty()) {
            v.contentUnavailable.push_back("第 " + std::to_string(p.downloadedIndex)
                                           + " 卷的清单里一个条目都没有");
        }
        v.manifestEntries += static_cast<long long>(p.manifest.entries.size());
        v.manifestEntriesBytes += p.manifest.entriesBytes;
        // ④ 清单 vs 包内实际条目(缺 / 多 / 大小不符)
        std::function<long long(const std::string&)> sizeOf;
        if (sizeOfPart) {
            const int idx = p.downloadedIndex;
            sizeOf = [&sizeOfPart, idx](const std::string& path) { return sizeOfPart(idx, path); };
        }
        const ManifestZipCheck zc = checkManifestAgainstZipEntries(p.manifest,
                                                                   p.zipEntryNames, sizeOf);
        for (const std::string& m : zc.missing) {
            v.missing.push_back("第 " + std::to_string(p.downloadedIndex) + " 卷:" + m);
        }
        for (const std::string& e : zc.extra) {
            v.extra.push_back("第 " + std::to_string(p.downloadedIndex) + " 卷:" + e);
        }
        for (const std::string& s : zc.sizeMismatch) {
            v.sizeMismatch.push_back("第 " + std::to_string(p.downloadedIndex) + " 卷:" + s);
        }
    }
    // ⑤ 卷号集合必须恰好是 {1..N}(缺卷 = 恢复不完整)
    for (int i = 1; i <= v.downloadedParts; ++i) {
        if (seenIndex.find(i) == seenIndex.end()) {
            v.partInconsistent.push_back("卷号集合不是 {1.." + std::to_string(v.downloadedParts)
                                         + "}:缺第 " + std::to_string(i) + " 卷");
        }
    }
    if (!v.manifestPresent) {
        v.error = "包里没有可读的 CCGSLBackupManifest.json(旧包或包被动过)";
    }
    for (const std::vector<std::string>* lst :
         { &v.partInconsistent, &v.missing, &v.extra, &v.sizeMismatch, &v.contentUnavailable }) {
        for (const std::string& s : *lst) {
            v.problems.push_back(s);
        }
    }
    v.selectionUsable = v.contentUnavailable.empty();
    v.ok = v.problems.empty();
    if (!v.ok && v.error.empty()) {
        v.error = v.problems.empty() ? std::string("清单核对失败") : v.problems.front();
    }
    return v;
}

// ================================================================ 四、冲突/缺失分类

RestoreFileClassification classifyRestorePayload(
    const std::vector<std::string>& packageEntryPaths, const RestoreTargetFacts& target,
    const std::string& coreFileName)
{
    RestoreFileClassification c;
    const std::string core = coreFileName.empty() ? std::string("server.jar") : coreFileName;

    std::vector<std::string> pkgNorm;
    pkgNorm.reserve(packageEntryPaths.size());
    for (const std::string& raw : packageEntryPaths) {
        const std::string p = normalizeRel(raw);
        if (p.empty()) {
            continue;
        }
        pkgNorm.push_back(p);
    }
    std::vector<std::string> localNorm;
    localNorm.reserve(target.existingPaths.size());
    for (const std::string& raw : target.existingPaths) {
        const std::string p = normalizeRel(raw);
        if (!p.empty()) {
            localNorm.push_back(p);
        }
    }

    for (const std::string& p : pkgNorm) {
        const bool coreFile = classifyRestoreSubject(p).subject == RestoreSubject::CoreGameFile;
        if (coreFile) {
            c.presentCoreFiles.push_back(p);
        }
        if (pathInList(target.existingPaths, p)) {
            c.sameNameOverwrites.push_back(p);
            ++c.overwriteCount;
        } else {
            c.newFiles.push_back(p);
            ++c.newCount;
        }
    }
    for (const std::string& p : localNorm) {
        if (!pathInList(pkgNorm, p)) {
            c.localOnlyKept.push_back(p);
            ++c.localOnlyCount;
        }
    }

    // ★ 缺失的核心游戏文件:包里没有 **且** 目标目录也没有 ⇒ 必须响亮报告 + 交接。
    //   三项分开看:核心 jar(名字由 core_file_name 定)、libraries/、versions/。
    const bool coreJarInPkg = pathInList(pkgNorm, core);
    const bool coreJarLocal = pathInList(target.existingPaths, core);
    if (!coreJarInPkg && !coreJarLocal) {
        c.missingCoreFiles.push_back(core);
    }
    const bool libInPkg = hasPrefixEntry(pkgNorm, "libraries/");
    const bool libLocal = hasPrefixEntry(localNorm, "libraries/");
    if (!libInPkg && !libLocal) {
        c.missingCoreFiles.push_back("libraries/");
    }
    const bool verInPkg = hasPrefixEntry(pkgNorm, "versions/");
    const bool verLocal = hasPrefixEntry(localNorm, "versions/");
    if (!verInPkg && !verLocal) {
        c.missingCoreFiles.push_back("versions/");
    }
    return c;
}

std::string restoreClassificationReportText(const RestoreFileClassification& c,
                                            const std::string& targetServerName)
{
    std::string s = "恢复了什么(服务器「" + targetServerName + "」):";
    s += "\n  · 覆盖同名文件 " + std::to_string(c.overwriteCount) + " 个";
    s += "\n  · 新增文件 " + std::to_string(c.newCount) + " 个";
    s += "\n  · 目标目录里已有、包里没有的文件 " + std::to_string(c.localOnlyCount)
        + " 个(**不删**,恢复只覆盖同名文件)";
    if (!c.presentCoreFiles.empty()) {
        s += "\n  · 包内带来的核心游戏文件 " + std::to_string(c.presentCoreFiles.size())
            + " 个(显式勾选备份过才有)";
    }
    if (!c.missingCoreFiles.empty()) {
        s += "\n  · ⚠ 缺失的核心游戏文件:" + joinPaths(c.missingCoreFiles) + "(见下面的交接说明)";
    }
    return s;
}

// ================================================================ 五、核心文件的响亮报告 + 交接

const char* existingInstallRepairFlowName()
{
    // 单一来源:UI 的交接入口与判据都读这一份(名字不许两处各写一套)。
    return "服务器安装/修复";
}

std::string coreFileHandoffActionLabel()
{
    return std::string("交给「") + existingInstallRepairFlowName() + "」流程补齐(由你显式触发)";
}

const char* restoreVisibilityNotice()
{
    return "备份内容对服务器运维者可见:备份包会上传到服务器并由服务器运维者读取;"
           "请勿把不想让运维者看到的内容放进服务器目录。";
}

CoreFileHandoff buildCoreFileHandoff(const std::vector<std::string>& missingCoreFiles,
                                     const std::string& coreFileName)
{
    CoreFileHandoff h;
    if (missingCoreFiles.empty()) {
        h.needed = false;
        return h;
    }
    h.needed = true;
    h.missing = missingCoreFiles;
    // 需求名在文案里出现(判据 7-e:缺的到底是哪个必须说清)。
    std::string list;
    for (std::size_t i = 0; i < missingCoreFiles.size(); ++i) {
        list += (i == 0 ? "" : "、") + missingCoreFiles[i];
    }
    h.headline = "缺失的核心游戏文件:" + list
        + " —— 核心游戏文件**不在**\"自动补齐\"范围内,CCGSL 不会自动下载或安装任何东西。";
    h.actionLabel = coreFileHandoffActionLabel();
    h.nextStep = std::string("下一步:点上面的入口,用 CCGSL 既有的「") + existingInstallRepairFlowName()
        + "」流程补齐;该流程可见、可取消,并会先给你一份预确认清单。"
          "在此之前服务器**起不来**(核心文件不在本地)。";
    if (!coreFileName.empty()) {
        h.nextStep += "本机核心文件名:" + coreFileName + "。";
    }
    h.requiresExplicitUserTrigger = true;
    h.visibleAndCancellable = true;
    h.preConfirmList = true;
    h.silentDownload = false;
    h.claimsDirectStart = false;
    h.crossDeviceUnverified = true;
    return h;
}

HandoffGateResult checkCoreFileHandoffGate(const CoreFileHandoff& h, bool userTriggered,
                                           bool cancelled)
{
    if (!h.needed) {
        return { false, "这次不缺口核心文件:没有可交接的东西(入口不该出现)" };
    }
    if (cancelled) {
        return { false, "用户在预确认清单里取消了:不许再去调安装/修复流程" };
    }
    if (!userTriggered) {
        return { false, "没有用户显式触发:交接动作**不许**自己发生(§Σ.9.1 第 2 条)" };
    }
    if (!h.requiresExplicitUserTrigger || !h.visibleAndCancellable || !h.preConfirmList) {
        return { false, "交接契约不完整(必须:可见、可取消、有预确认清单、由用户显式触发)" };
    }
    return { true, "" };
}

// ================================================================ 六、第 2 层交互式启动前清单

bool RestoreChecklist::allDecided() const
{
    for (const ChecklistItem& it : items) {
        if (!it.decided) {
            return false;
        }
    }
    return true;
}

int RestoreChecklist::undecidedCount() const
{
    int n = 0;
    for (const ChecklistItem& it : items) {
        if (!it.decided) {
            ++n;
        }
    }
    return n;
}

RestoreChecklist buildRestoreChecklist(const RestorePlan& plan,
                                       const std::vector<std::string>& coreFileMissing,
                                       const std::string& coreFileName)
{
    RestoreChecklist c;
    c.headline = "开始之前需要你确认这几项(可以逐项确认或改写成你要的值)";
    for (const RestoreItemPlan& item : plan.items) {
        if (item.layer != RestoreLayer::UserRemap) {
            continue;
        }
        ChecklistItem it;
        it.keyPath = item.keyPath;
        it.packagedValue = item.packagedValue;
        it.localValue = item.localValue;
        it.suggestedValue = item.proposedValue;
        it.question = item.evidence.empty() ? std::string("这一项需要你决定") : item.evidence;
        // 启动必需项(C-14 裁定 (a):只拦与 startServer 同源的三项)
        if (item.keyPath == "java_path") {
            it.blocksLaunch = true;
            it.blockReason = "本机没有可用的 Java:不定下来就起不来";
        } else if (item.keyPath == "extra_data.external_dir") {
            it.blocksLaunch = true;
            it.blockReason = "这台服务器的所在目录本机不存在:不定下来不知道该恢复到哪";
        } else if (item.keyPath == "extra_data.server_id") {
            it.blocksLaunch = true;
            it.blockReason = "服务器身份(server_id)与本机登记不一致:不定下来会归错服务器";
        } else if (item.keyPath == "name") {
            it.blocksLaunch = true;
            it.blockReason = "服务器名冲突:不定下来不知道该新建还是合并";
        }
        c.items.push_back(it);
    }
    if (!coreFileMissing.empty()) {
        ChecklistItem it;
        it.keyPath = coreFileName.empty() ? std::string("core_file_name") : coreFileName;
        it.question = std::string("缺核心游戏文件:") + joinPaths(coreFileMissing)
            + " —— 恢复流程不会自动下载;请用「" + existingInstallRepairFlowName()
            + "」流程补齐(由你显式触发、可取消)";
        it.blocksLaunch = true;
        it.blockReason = "核心文件不在本地,startServer 会拒绝:服务器核心文件不存在";
        it.localValue.clear();
        it.suggestedValue.clear();
        c.items.push_back(it);
    }
    return c;
}

bool decideChecklistItem(RestoreChecklist& c, const std::string& keyPath,
                         const std::string& value, bool acceptSuggested)
{
    for (ChecklistItem& it : c.items) {
        if (it.keyPath != keyPath) {
            continue;
        }
        if (acceptSuggested) {
            if (it.suggestedValue.empty()) {
                // fail-closed:没有建议值可接受 ⇒ 这一项**还没决定**(不许假装决定好了)。
                return false;
            }
            it.chosenValue = it.suggestedValue;
            it.accepted = true;
            it.rewritten = false;
            it.decided = true;
            return true;
        }
        it.chosenValue = value;
        it.accepted = false;
        it.rewritten = true;
        it.decided = true;
        return true;
    }
    return false;
}

bool decideAllChecklistItems(RestoreChecklist& c)
{
    // 启动必需项里有"没有建议值"的(例如缺核心文件那一项)⇒ 不许一键糊过去。
    for (const ChecklistItem& it : c.items) {
        if (it.blocksLaunch && it.suggestedValue.empty()) {
            return false;
        }
    }
    for (ChecklistItem& it : c.items) {
        it.decided = true;
        it.accepted = true;
        it.rewritten = false;
        it.chosenValue = it.suggestedValue;
    }
    return true;
}

std::vector<std::pair<std::string, std::string>> checklistWrites(const RestoreChecklist& c)
{
    std::vector<std::pair<std::string, std::string>> out;
    for (const ChecklistItem& it : c.items) {
        // 只有"有值可写"的项才写;缺核心文件那一类是交接项,不是配置项。
        if (it.decided && it.blocksLaunch && it.suggestedValue.empty() && it.chosenValue.empty()) {
            continue;
        }
        if (it.decided && !it.chosenValue.empty()) {
            out.emplace_back(it.keyPath, it.chosenValue);
        }
    }
    return out;
}

LaunchGateResult checkLaunchGate(const RestoreChecklist& c)
{
    LaunchGateResult r;
    for (const ChecklistItem& it : c.items) {
        if (!it.blocksLaunch) {
            continue;
        }
        if (!it.decided) {
            r.needsChecklist = true;
            r.reason = "还有 " + std::to_string(c.undecidedCount())
                + " 项需要你确认才能启动:" + it.keyPath + "(" + it.question + ")";
            return r;
        }
        if (it.chosenValue.empty() && !it.suggestedValue.empty()) {
            r.needsChecklist = true;
            r.reason = it.keyPath + " 还没定下值";
            return r;
        }
    }
    // 全部必需项都决定了 ⇒ 放行(其余项由 startServer 的同源校验兜底)。
    r.allow = true;
    return r;
}

// ================================================================ 七、启动前置校验(与 startServer 同源)

PreStartCheck restorePreStartCheck(const PreStartFacts& f)
{
    PreStartCheck r;
    // 顺序与文案都照 core/CCGSLServerProcessStart.cpp:59-116(**同一口径**,
    // 不许另写一套);测试会逐字比对这几条串。
    const std::string core = f.coreFileName.empty() ? std::string("server.jar") : f.coreFileName;
    if (f.forgeInstallerRunning) {
        r.missing.push_back("Forge/NeoForge 自动安装仍在进行中，请等待安装完成后再启动。");
    }
    if (!f.coreFileExists) {
        r.missing.push_back("服务器核心文件不存在");
    } else if (f.coreIsForgeInstaller) {
        r.missing.push_back("该核心是 Forge/NeoForge 安装器，自动安装未完成或失败。");
    }
    if (!f.javaExists) {
        r.missing.push_back("Java 不存在");
    }
    if (f.needsEula && !f.eulaAccepted) {
        r.missing.push_back("请先同意 Minecraft EULA（eula.txt 不存在或为 eula=false）");
    }
    r.ok = r.missing.empty();
    if (!r.ok) {
        r.summary = "启动前置校验没过(服务器「" + core + "」):" + joinPaths(r.missing);
    }
    return r;
}

// ================================================================ 八、P8 改名归因

NewServerIdentity decideNewServerIdentity(const std::string& manifestServerId,
                                          bool manifestServerIdRegistered,
                                          const std::vector<std::pair<std::string, std::string>>&
                                              localIds)
{
    NewServerIdentity out;
    const bool pkgHasId = manifestServerIdRegistered && !manifestServerId.empty();
    if (!pkgHasId) {
        // 旧包(没登记)⇒ 沿用"未登记"这个事实:**绝不新造**一个 id 冒充归属。
        out.adoptPackagedId = false;
        out.needsUserDecision = false;
        out.reason = "这份包没有登记 server_id(旧包)⇒ 新建的服务器先按『未登记』处理"
                     "(不会凭空造一个 id;下次备份会带上它自己的身份)";
        return out;
    }
    for (const auto& kv : localIds) {
        if (kv.second == manifestServerId) {
            out.adoptPackagedId = false;
            out.needsUserDecision = true;
            out.reason = "包内 server_id 已经**被本机另一台服务器占用**(「" + kv.first
                + "」)⇒ 不许静默沿用,请你确认(改选那一台/改名/或确认新建)";
            return out;
        }
    }
    out.adoptPackagedId = true;
    out.needsUserDecision = false;
    out.reason = "新建服务器:沿用包内登记的 server_id(本机没有别的服务器占用它)"
                 "⇒ 改名/换设备之后这份备份仍然认得这台服务器";
    return out;
}

bool backupRecordBelongsToServer(const std::string& recordServer,
                                 const std::string& currentName,
                                 const std::vector<std::string>& formerNames)
{
    if (recordServer.empty()) {
        return false;
    }
    if (recordServer == currentName) {
        return true;
    }
    for (const std::string& n : formerNames) {
        if (n == recordServer) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> unassignedBackupNames(const std::vector<std::string>& recordServers,
                                               const std::string& currentName,
                                               const std::vector<std::string>& formerNames)
{
    std::vector<std::string> out;
    for (const std::string& s : recordServers) {
        if (s.empty() || backupRecordBelongsToServer(s, currentName, formerNames)) {
            continue;
        }
        if (std::find(out.begin(), out.end(), s) == out.end()) {
            out.push_back(s);
        }
    }
    return out;
}

BackupAttribution attributeBackupToServer(const std::string& manifestServerId,
                                          bool manifestServerIdRegistered,
                                          const std::string& manifestServerName,
                                          const std::string& localServerId,
                                          const std::string& localServerName,
                                          const std::vector<std::string>& localFormerNames,
                                          const std::string& targetServerName)
{
    BackupAttribution a;
    const bool pkgId = manifestServerIdRegistered && !manifestServerId.empty();
    const bool localId = !localServerId.empty();
    const bool nameMatches = !manifestServerName.empty()
        && (manifestServerName == targetServerName || manifestServerName == localServerName);
    bool formerNameMatches = false;
    for (const std::string& n : localFormerNames) {
        if (!manifestServerName.empty() && n == manifestServerName) {
            formerNameMatches = true;
            break;
        }
    }
    // ① 身份(server_id)是**第一判据**:名字改了也不算另一台(§B12.6 / §B11 判据 9f)。
    if (pkgId && localId) {
        if (manifestServerId == localServerId) {
            if (nameMatches) {
                a.kind = BackupAttributionKind::SameServer;
                a.reason = "包内 server_id 与本机登记一致,名字也一致 ⇒ 同一台服务器";
                a.identitySource = "server_id";
            } else {
                a.kind = BackupAttributionKind::RenamedSameServer;
                a.reason = "包内 server_id 与本机登记一致,名字不同(备份时叫「"
                    + manifestServerName + "」,现在叫「" + targetServerName
                    + "」)⇒ **同一台服务器的旧备份**,不是另一台";
                a.identitySource = "server_id";
            }
            a.sameServer = true;
            return a;
        }
        // 两边都登记了但不同:名字一样也不许当同一台(名字冲突 ⇒ 第 2 层)
        a.kind = BackupAttributionKind::OtherServer;
        a.needsUserDecision = true;
        a.identitySource = "server_id";
        if (nameMatches) {
            a.reason = "名字看着像同一台(「" + manifestServerName
                + "」),但 server_id 不一致 ⇒ **名字冲突**,不许静默当成同一台,请你确认";
        } else {
            a.reason = "server_id 不一致 ⇒ 这份备份属于**另一台**服务器(备份时叫「"
                + manifestServerName + "」)";
        }
        return a;
    }
    // ② 包内没登记 server_id(旧包/从未登记):退到名字;名字命中 ⇒ 同一台,但要说出依据弱。
    if (!pkgId) {
        if (nameMatches) {
            a.kind = BackupAttributionKind::SameServer;
            a.sameServer = true;
            a.identitySource = "name";
            a.reason = "这份包里**没有登记** server_id(旧包);按名字「" + manifestServerName
                + "」判断是本机这台服务器 ⇒ 同一台(身份依据较弱:名字)";
            return a;
        }
        if (formerNameMatches) {
            a.kind = BackupAttributionKind::RenamedSameServer;
            a.sameServer = true;
            a.identitySource = "former_name";
            a.reason = "包里没有 server_id;名字「" + manifestServerName
                + "」在本机的曾用名表里 ⇒ 同一台(改名前的备份)";
            return a;
        }
        a.kind = BackupAttributionKind::UnknownIdentity;
        a.needsUserDecision = true;
        a.identitySource = "none";
        a.reason = "包里没有 server_id,名字「" + manifestServerName
            + "」也不匹配本机任何名字/曾用名 ⇒ 身份不可判,请你确认这是不是同一台服务器";
        return a;
    }
    // ③ 包内有 server_id,但本机这台没有登记 ⇒ 不许假装"同一台"。
    a.kind = BackupAttributionKind::UnknownIdentity;
    a.needsUserDecision = true;
    a.identitySource = "server_id";
    a.reason = "包内登记了 server_id,但本机这台服务器**没有** server_id ⇒ 无法比对身份"
               "(不静默判定),请你确认";
    if (nameMatches) {
        a.reason += ";名字一致可作参考,但名字是可改的显示名";
    }
    return a;
}

std::string backupAttributionText(const BackupAttribution& a, const std::string& manifestServerName,
                                  const std::string& targetServerName)
{
    std::string s = "备份归属:";
    switch (a.kind) {
    case BackupAttributionKind::SameServer:
        s += "同一台服务器";
        break;
    case BackupAttributionKind::RenamedSameServer:
        s += "同一台服务器(改名前的备份)";
        break;
    case BackupAttributionKind::OtherServer:
        s += "另一台服务器";
        break;
    case BackupAttributionKind::UnknownIdentity:
        s += "身份不可判";
        break;
    }
    if (!a.reason.empty()) {
        s += "。" + a.reason;
    }
    if (a.needsUserDecision) {
        s += " ⇒ 需要你确认(不会静默选择)";
    }
    if (!manifestServerName.empty() && manifestServerName != targetServerName) {
        s += " [备份里的名字:" + manifestServerName + "]";
    }
    return s;
}

std::vector<std::string> readFormerServerNames(const ccgsl::json& serverConfig)
{
    std::vector<std::string> out;
    if (!serverConfig.is_object() || !serverConfig.contains("extra_data")
        || !serverConfig["extra_data"].is_object()) {
        return out;
    }
    const ccgsl::json& ex = serverConfig["extra_data"];
    if (!ex.contains("server_names") || !ex["server_names"].is_array()) {
        return out;
    }
    for (const auto& v : ex["server_names"]) {
        if (v.is_string()) {
            out.push_back(v.get<std::string>());
        }
    }
    return out;
}

bool appendFormerServerNameInExtraData(ccgsl::json& extraData, const std::string& oldName,
                                      const std::string& currentName)
{
    if (!extraData.is_object() || oldName.empty()) {
        return false;
    }
    // 当前名 == 旧名 ⇒ 那不是"曾用名"(改名才记)。
    if (!currentName.empty() && currentName == oldName) {
        return false;
    }
    if (!extraData.contains("server_names") || !extraData["server_names"].is_array()) {
        extraData["server_names"] = ccgsl::json::array();
    }
    for (const auto& v : extraData["server_names"]) {
        if (v.is_string() && v.get<std::string>() == oldName) {
            return true; // 幂等:已经在里面了
        }
    }
    extraData["server_names"].push_back(oldName);
    return true;
}

bool appendFormerServerName(ccgsl::json& serverConfig, const std::string& oldName)
{
    if (!serverConfig.is_object() || oldName.empty()) {
        return false;
    }
    if (!serverConfig.contains("extra_data") || !serverConfig["extra_data"].is_object()) {
        serverConfig["extra_data"] = ccgsl::json::object();
    }
    return appendFormerServerNameInExtraData(serverConfig["extra_data"], oldName,
                                             ccgsl::jget(serverConfig, "name", std::string()));
}

// ================================================================ 九、可见记录

std::string restoreVisibleRecordText(const RestoreRunSummary& s)
{
    std::string out;
    out += "恢复了什么\n";
    out += "  · 服务器「" + s.targetServerName + "」:" + std::to_string(s.entries)
        + " 个条目 / " + std::to_string(s.parts) + " 卷\n";
    if (s.targetWasNewServer) {
        out += "  · 这台服务器是**本次新建**的(先登记、再恢复:SPEC §B10.4 硬约束 1)\n";
    }
    if (!s.attributionLine.empty()) {
        out += "  · " + s.attributionLine + "\n";
    }
    out += "\n自动补齐了哪几项(原值 → 新值 + 依据)\n";
    if (s.auditLines.empty()) {
        out += "  ·(无:本次没有需要自动补齐的环境项)\n";
    } else {
        for (const std::string& l : s.auditLines) {
            out += "  · " + l + "\n";
        }
    }
    out += "\n需要你确认才能启动\n";
    if (s.checklistLines.empty()) {
        out += "  ·(无)\n";
    } else {
        for (const std::string& l : s.checklistLines) {
            out += "  · " + l + "\n";
        }
    }
    if (!s.coreFileLines.empty()) {
        out += "\n缺失的核心游戏文件\n";
        for (const std::string& l : s.coreFileLines) {
            out += "  · " + l + "\n";
        }
    }
    if (!s.rejectedLines.empty()) {
        out += "\n拒绝落地(不在白名单 / 凭据形状)\n";
        for (const std::string& l : s.rejectedLines) {
            out += "  · " + l + "\n";
        }
    }
    if (!s.problems.empty()) {
        out += "\n核对发现的问题\n";
        for (const std::string& l : s.problems) {
            out += "  · " + l + "\n";
        }
    }
    out += "\n范围说明:「恢复完直接启动」已实测成立的范围**仅限同一台机器 / 同一服务器目录**;"
           "跨设备**未验证**(本报告不做该承诺)。\n";
    return out;
}

// ================================================================ 十、落盘路径的判定(单一来源)

const char* perServerConfigFileName()
{
    // 与 core/CCGSLServerManagerUtils.h 的 kPerServerConfigName 同值:那一边是
    // "每服务器配置文件路径"的单一来源,这一边是"恢复侧落盘判定"的单一来源。
    return "CCGSLServerConfig.json";
}

RestoreLandingPlan planRestoreLanding(const std::string& rel)
{
    RestoreLandingPlan p;
    const std::string norm = normalizeRel(rel);
    const std::size_t slash = norm.find('/');
    if (slash == std::string::npos) {
        // 只有末段(多卷打包路径的形状)。只有"每服务器配置本体"这个名字走配置目录,
        // 其余顶层文件仍然落服务器目录(不许把包里的任意同名文件当配置)。
        if (norm == perServerConfigFileName()) {
            p.area = RestoreLandingPlan::Area::PerServerConfigDir;
            p.rel = norm;
            p.perServerConfigBody = true;
        } else {
            p.area = RestoreLandingPlan::Area::ServerDir;
            p.rel = norm;
        }
        return p;
    }
    static const std::string kPrefix = "serverconfig/";
    if (norm.rfind(kPrefix, 0) == 0 && norm.size() > kPrefix.size()) {
        const std::string rest = norm.substr(kPrefix.size());
        if (rest.find('/') == std::string::npos) {
            // serverconfig/<X>:两种形状共用这一条路径形状 ——
            //   X == 每服务器配置本体名 ⇒ 多卷打包路径的形状(只有末段);
            //   否则 X 就是**源服务器名那一段** ⇒ 它映射到配置目录**根**(rel 空),
            //   整段换掉(SPEC §B10.4 步骤 4)。
            p.area = RestoreLandingPlan::Area::PerServerConfigDir;
            if (rest == perServerConfigFileName()) {
                p.rel = rest;
                p.perServerConfigBody = true;
            } else {
                p.rel.clear();
                p.perServerConfigBody = false;
            }
            return p;
        }
        // serverconfig/<源名>/<余下...>:源名这一段整段换掉(SPEC §B10.4 步骤 4 的
        // "serverconfig/<源名>/… 改名落进 serverconfig/<新名>/"),余下的子目录结构保留。
        const std::string afterSrc = rest.substr(rest.find('/') + 1);
        p.area = RestoreLandingPlan::Area::PerServerConfigDir;
        p.rel = afterSrc;
        p.perServerConfigBody = (afterSrc == perServerConfigFileName());
        return p;
    }
    p.area = RestoreLandingPlan::Area::ServerDir;
    p.rel = norm;
    p.perServerConfigBody = false;
    return p;
}

} // namespace cloud
} // namespace ccgsl
