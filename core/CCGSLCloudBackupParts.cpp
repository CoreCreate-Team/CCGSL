/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:多分卷上传编排与逐卷恢复(CLIENT-PLAN §1.3/§1.5,SPEC §16)。
 *
 * 为什么单独成文件(而不是继续堆在 CCGSLCloudBackup.cpp):
 *   1. 峰值纪律在这里落地:**打包一卷 → 上传一卷 → 删一卷**,全程最多一个卷 zip;
 *   2. 它同时是"新建"与"续传"两条入口的公共驱动(避免两套编排漂移);
 *   3. `CCGSLCloudBackup.cpp` 已经很长,分轴后每处职责单读。
 *
 * 驱动(`drivePartsUpload`)的输入是**计划 + meta v3/v4**,两者都由调用方提供:
 *   · 新建:N>1 时 runBackupParts 用预检顺带产出的 plan 造 meta;
 *   · 续传:resumeBackupUpload 读本地 v3/v4 meta(含每卷 files[])+ 服务端 detail。
 * 服务端是**水位权威**:每卷 init 返回的 reuse/uploadedBytes/uploadedSlices 覆盖本地。
 */
#include "pch.h"
#include "CCGSLCloudBackup.h"

#include "CCGSLBackupManifest.h" // P3:续传时要逐字节复现同一份包内清单
#include "CCGSLCloudBackupStore.h"
#include "CCGSLCloudParts.h"
#include "CCGSLCloudUpload.h"
#include "CCGSLCloudUploadDetail.h"
#include "CCGSLCommon.h"
#include "CCGSLEncoding.h"
#include "CCGSLFileUtils.h"
#include "CCGSLHttpDownload.h" // 超时常量 kRequestTimeoutDefaultMs
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

#include <algorithm>
#include <ctime>
#include <filesystem>

namespace ccgsl {
namespace cloud {

namespace {

std::string nowStampLocal()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[24] = { 0 };
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return std::string(buf);
}

// 从 meta 的某卷里恢复文件清单(续传时"只重打缺失的那一卷"的依据)。
std::vector<BackupPlanEntry> filesFromMetaPart(const nlohmann::json& partMeta)
{
    std::vector<BackupPlanEntry> out;
    if (!partMeta.is_object() || !partMeta.contains("files") || !partMeta["files"].is_array()) {
        return out;
    }
    for (const auto& f : partMeta["files"]) {
        BackupPlanEntry e;
        e.srcRoot = jget(f, "srcRoot", std::string());
        e.rel = jget(f, "rel", std::string());
        e.size = jget(f, "size", 0LL);
        // P3:来自哪棵树也要恢复 —— 包内清单要写它,恢复路径按它决定落点。
        e.tree = jget(f, "tree", std::string());
        if (!e.srcRoot.empty() && !e.rel.empty()) {
            out.push_back(e);
        }
    }
    return out;
}

// 从 meta 重建计划(续传路径:不动网络、不重新分组,完全照本地清单)。
bool planFromMeta(const nlohmann::json& meta, BackupPlan& plan, std::string& error)
{
    plan = BackupPlan{};
    if (!restoreCloudInitResumeNaming(meta, plan, error)) return false;
    if (!meta.is_object() || !meta.contains("parts") || !meta["parts"].is_array()) {
        error = "meta has no parts";
        return false;
    }
    for (const auto& pm : meta["parts"]) {
        BackupPartPlan p;
        p.index = jget(pm, "index", 0);
        p.files = filesFromMetaPart(pm);
        p.plannedZipBytes = jget(pm, "sizePlanned", 0LL);
        p.rawBytes = 0;
        for (const auto& f : p.files) {
            p.rawBytes += f.size;
        }
        if (p.index <= 0 || p.files.empty()) {
            error = "meta part invalid";
            return false;
        }
        plan.parts.push_back(p);
    }
    std::sort(plan.parts.begin(), plan.parts.end(),
              [](const BackupPartPlan& a, const BackupPartPlan& b) { return a.index < b.index; });
    plan.partCount = static_cast<int>(plan.parts.size());
    for (const auto& p : plan.parts) {
        plan.totalBytes += p.plannedZipBytes;
        for (const auto& f : p.files) {
            plan.largestFile = std::max(plan.largestFile, f.size);
        }
    }
    // ★ P3:包内清单的输入必须**一起恢复**。不恢复的后果不是"少一条信息",而是
    //   "重打包出来的这一卷比首次声明**小一份清单**" ⇒ 续传自检判 part_declared_size_changed、
    //   整份备份作废(真机自测 --dev-cloudupload 实测到 8 条红,就是这一条)。
    plan.excludedCount = jget(meta, "excludedCount", 0LL);
    plan.cloudInitJson = jget(meta, "cloudInitJson", std::string());
    if (!plan.legacyCloudInitFingerprint && plan.cloudInitJson.empty()) {
        error = "续传元数据缺少初始化清单";
        return false;
    }
    if (!plan.cloudInitJson.empty()) {
        CloudInitPlan recipe;
        if (!parseCloudInitJson(plan.cloudInitJson, recipe, error)) return false;
    }
    if (meta.contains("manifest") && meta["manifest"].is_object()) {
        const nlohmann::json& mf = meta["manifest"];
        plan.manifest.serverName = jget(mf, "serverName", std::string());
        plan.manifest.serverId = jget(mf, "serverId", std::string());
        plan.manifest.source = static_cast<SelectionSource>(jget(mf, "source", 0));
        if (mf.contains("userIncludes") && mf["userIncludes"].is_array()) {
            for (const auto& u : mf["userIncludes"]) {
                if (u.is_string()) {
                    plan.manifest.userIncludes.push_back(u.get<std::string>());
                }
            }
        }
        if (mf.contains("effective") && mf["effective"].is_object()) {
            bool malformed = false;
            plan.manifest.effective = backupSelectionFromJson(mf["effective"], malformed);
            if (malformed) { error = "meta selection invalid"; return false; }
        }
        if (mf.contains("content") && mf["content"].is_object()) {
            ccgsl::json extra = ccgsl::json::object();
            extra[kBackupContentKey] = mf["content"];
            std::string contentError;
            plan.manifest.content = readBackupContent(extra, contentError);
        }
    }
    plan.ok = plan.partCount > 0;
    if (!plan.ok) {
        error = "meta plan empty";
    }
    return plan.ok;
}

// 把 meta 里某卷的字段写成"已完成"。
void markPartMeta(nlohmann::json& meta, int partIndex, const std::string& state,
                  long long sizeBytes, long long uploadedBytes)
{
    if (!meta.contains("parts") || !meta["parts"].is_array()) {
        return;
    }
    for (auto& pm : meta["parts"]) {
        if (jget(pm, "index", 0) == partIndex) {
            pm["state"] = state;
            if (sizeBytes > 0) {
                pm["sizeBytes"] = sizeBytes;
            }
            pm["uploadedBytes"] = uploadedBytes;
            return;
        }
    }
}

// 服务端 detail:每卷的水位(续传决策要两件事 —— 哪些卷已 ready、哪些卷服务端已经握着字节)。
// ⚠ **第 12 次构建的口径修正**:上一版把"服务端已经握着字节"(uploadedBytes > 0)当成
//   "续传前必须比包身份"的**判据门槛**。真机实测证明这条前提不成立:第 11 次构建的服务端
//   对"上传中"的卷在 GET /backups/{id} 里**不回报** uploadedBytes ⇒ 该门槛恒假、整条自检被跳过,
//   于是按新声明发了 PUT 撞 400 size_mismatch。现在的自检**只比本地清单里的首次声明**
//   (declaredBytes/declaredSha,见 drivePartsUpload 与 judgePartDeclaration),
//   不依赖服务端回报任何字段;uploadedBytes 只留作诊断(detail 解析与日志)。
struct RemotePartWater {
    int index = 0;
    std::string state;
    long long uploadedBytes = 0;
    long long sizeBytes = 0;
};

std::vector<RemotePartWater> remotePartWaters(const std::string& id, std::string& error)
{
    std::vector<RemotePartWater> out;
    error.clear();
    const std::string baseUrl = resolvedBaseUrl();
    const std::string token = resolvedToken();
    if (baseUrl.empty() || token.empty()) {
        error = baseUrl.empty() ? "cloud base url not configured" : "not logged in";
        return out;
    }
    const CloudHttpReply r = cloudHttpSend("GET", cloudApiUrl(baseUrl, "/backups/" + id),
                                          cloudJsonHeaders(token), std::string(), std::string(),
                                          kRequestTimeoutDefaultMs, nullptr);
    if (!r.transportOk) {
        error = r.error;
        return out;
    }
    if (r.status != 200) {
        error = cloudHttpErrorText(r);
        return out;
    }
    try {
        const json j = json::parse(r.body);
        if (j.is_object() && j.contains("parts") && j["parts"].is_array()) {
            for (const auto& p : j["parts"]) {
                if (!p.is_object()) {
                    continue;
                }
                RemotePartWater w;
                w.index = jget(p, "index", 0);
                w.state = jget(p, "state", std::string());
                w.uploadedBytes = jget(p, "uploadedBytes", 0LL);
                w.sizeBytes = jget(p, "sizeBytes", 0LL);
                if (w.index > 0) {
                    out.push_back(w);
                }
            }
        }
    } catch (...) {
    }
    return out;
}

// 服务端 detail:哪些卷已经 ready(续传时跳过打包)。语义与旧实现**逐字保持**
// (只换成走上面那份唯一解析,不再各读一遍 JSON)。
std::vector<int> readyRemoteParts(const std::string& id, std::string& error)
{
    std::vector<int> ready;
    const std::vector<RemotePartWater> waters = remotePartWaters(id, error);
    for (const auto& w : waters) {
        if (w.state == "ready") {
            ready.push_back(w.index);
        }
    }
    return ready;
}

// 本地 v3 清单里某卷的某个字符串字段(缺失 ⇒ 空串)。
std::string metaPartString(const nlohmann::json& meta, int partIndex, const char* key)
{
    if (!meta.is_object() || !meta.contains("parts") || !meta["parts"].is_array()) {
        return std::string();
    }
    for (const auto& pm : meta["parts"]) {
        if (jget(pm, "index", 0) == partIndex) {
            return jget(pm, key, std::string());
        }
    }
    return std::string();
}

// 本地 v3 清单里某卷的某个整数字段(缺失 ⇒ 0)。布尔按 0/1 存 ⇒ 同一个入口读。
long long metaPartInt(const nlohmann::json& meta, int partIndex, const char* key)
{
    if (!meta.is_object() || !meta.contains("parts") || !meta["parts"].is_array()) {
        return 0;
    }
    for (const auto& pm : meta["parts"]) {
        if (jget(pm, "index", 0) == partIndex) {
            if (pm.contains(key) && pm[key].is_boolean()) {
                return pm[key].get<bool>() ? 1 : 0;
            }
            return jget(pm, key, 0LL);
        }
    }
    return 0;
}

// 该卷的**首次声明**(declaredOnServer / declaredBytes / declaredSha)——
// 第 12 次构建的续传不变式就比这三个字段(见 CCGSLCloudUploadDetail.h 的 judgePartDeclaration)。
// 口径:只由"服务端**确实采纳**过的一次 init 回执"(PartInitReceipt::declarationEffective)
// 写入;写入后**不再**被后续的重新打包覆盖(除非服务端明确重置了该卷)。
struct MetaPartDecl {
    bool declaredOnServer = false;
    long long declaredBytes = 0;
    std::string declaredSha;
};

MetaPartDecl metaPartDecl(const nlohmann::json& meta, int partIndex)
{
    MetaPartDecl out;
    out.declaredSha = metaPartString(meta, partIndex, "declaredSha");
    out.declaredBytes = metaPartInt(meta, partIndex, "declaredBytes");
    out.declaredOnServer = metaPartInt(meta, partIndex, "declaredOnServer") != 0;
    return out;
}

} // namespace

bool cloudBackupPlanFromResumeMeta(const nlohmann::json& meta, BackupPlan& plan,
                                    std::string& error)
{
    return planFromMeta(meta, plan, error);
}

// ---------------------------------------------------------------- 闸门命中后的收尾

// SPEC §C-18(b) 已裁定:命中闸门 ⇒ **整份放弃并删除**,复用既有 DELETE /backups/{id}
// (零新契约;UI 的「放弃并删除」走的就是同一条)。
// 为什么不能只中止:第 1..i-1 卷(**不含凭据,但含用户数据**)已经在服务端磁盘上了。
// 若只说"已中止",用户会以为"被拦下了、什么都没发生",而那些卷还在 —— 这是 §C-18 选 (b)
// 的全部理由。
// 返回:云端 DELETE 是否成功(文案要按**事实**说,判据 10h 的红线)。
bool abandonPartsUpload(const std::string& backupId, const std::string& metaId,
                        const BackupPlan& plan)
{
    bool cloudDeleted = false;
    {
        std::string deleteError;
        cloudDeleted = CloudBackupStore::instance().deleteOnServer(backupId, deleteError);
        CloudBackupStore::instance().removeLocal(backupId);
        if (!cloudDeleted) {
            CCGSLLogger::instance().warning("cloud parts abandon: DELETE failed id="
                                            + cloudShortId(backupId) + " ["
                                            + (deleteError.empty() ? std::string("?") : deleteError)
                                            + "]");
        }
    }
    // 本地续传清单(v3 meta):命中后**不留** —— 留一份清单等于留下"继续上传"的可能性。
    cloudRemovePartsMeta(metaId);
    // 本地分卷临时物:每一卷的 staging 目录(卷 zip 由打包/上传点各自删)。
    for (const auto& p : plan.parts) {
        removePath(cloudPartStageDir(cloudPartStageServerName(p), p.index));
    }
    return cloudDeleted;
}

// ---------------------------------------------------------------- 公共驱动

// 逐卷驱动:缺的卷才打包;打包→上传→**立刻删** ⇒ 峰值只有 S + 一个卷 zip。
// session 由调用方建立(beginPartsUpload),便于"新建"与"续传"复用同一段。
bool drivePartsUpload(const BackupPlan& plan, const std::string& metaId,
                      const PartsUploadSession& session, CloudProgress progress,
                      std::string& error, const std::atomic<bool>* cancel, int& partsReadyOut)
{
    partsReadyOut = 0;
    error.clear();
    nlohmann::json meta;
    if (!cloudReadPartsMeta(metaId, meta)) {
        error = "local meta missing";
        return false;
    }
    // 服务端是水位权威:已 ready 的卷直接跳过(不打包、不占磁盘)
    std::string detailError;
    const std::vector<RemotePartWater> waters = remotePartWaters(session.id, detailError);
    if (!detailError.empty()) {
        error = "detail failed: " + detailError;
        return false;
    }
    const auto waterOf = [&waters](int partIndex) {
        for (const auto& w : waters) {
            if (w.index == partIndex) {
                return w;
            }
        }
        return RemotePartWater{};
    };

    long long doneTotal = 0;
    for (const auto& part : plan.parts) {
        const RemotePartWater water = waterOf(part.index);
        const bool alreadyReady = water.state == "ready";
        if (alreadyReady) {
            doneTotal += part.plannedZipBytes;
            ++partsReadyOut;
            markPartMeta(meta, part.index, "ready", part.plannedZipBytes, part.plannedZipBytes);
            cloudWritePartsMeta(metaId, meta);
            CCGSLLogger::instance().info("cloud part " + std::to_string(part.index)
                                         + " already ready, skipped");
            if (progress) {
                try {
                    progress("upload",
                             plan.totalBytes > 0
                                 ? static_cast<int>(doneTotal * 100 / plan.totalBytes)
                                 : 0,
                             "part=" + std::to_string(part.index) + "/"
                                 + std::to_string(plan.partCount) + " (ready)");
                } catch (...) {
                }
            }
            continue;
        }
        if (cancel != nullptr && cancel->load()) {
            error = "用户取消";
            return false;
        }
        // ---- 打包这一卷(峰值:此刻至多一个 zip + staging)----
        const BackupPartPackage pkg = packBackupPart(plan, part.index, progress, cancel);
        if (!pkg.ok) {
            error = pkg.error;
            return false;
        }
        // ---- ★★ 凭据闸门:**每一卷**打包后、init/传字节之前(SPEC §B9.4 / 判据 10a+10e)----
        // 位置就是 §B9.4 要求的那个窗口。命中 ⇒ 这一卷**一个字节都不会传**
        // (下面才轮到 init/分片),并且按 §C-18(b) 整份放弃并删除。
        // 与单卷路径共用 assertNoCredentialsInPackage(判据 10f:不许两处各写一套)。
        {
            std::vector<CredentialHit> gateHits;
            std::string gateError;
            if (!assertNoCredentialsInPackage(pkg.zipPath, gateHits, gateError)) {
                removePath(pkg.zipPath); // 峰值纪律:这一卷的 zip 立刻删
                const bool cloudDeleted = abandonPartsUpload(session.id, metaId, plan);
                error = gateError + " " + credentialAbandonNote(cloudDeleted);
                CCGSLLogger::instance().warning(
                    "cloud parts aborted by credential gate at part "
                    + std::to_string(part.index) + "/" + std::to_string(plan.partCount)
                    + " uploadedBefore=" + std::to_string(partsReadyOut)
                    + " cloudDeleted=" + (cloudDeleted ? "1" : "0"));
                return false;
            }
        }
        // ---- ★★ 续传前的「首次声明不变式」自检(第 12 次构建;**发任何分片之前**)----
        // **比哪些字段**(唯一判据,见 CCGSLCloudUploadDetail.h 的 judgePartDeclaration):
        //   本地 v3 清单 parts[i].declaredOnServer / declaredBytes / declaredSha
        //     ↔  本次重新打包的 { pkg.sizeBytes, pkg.sha256 }
        //   其中 declaredBytes/declaredSha 来自"服务端**确实采纳**过的那一次 init"
        //   (init 回执 PartInitReceipt::declarationEffective == true 时才写;见本函数下方),
        //   因此它就是**首次声明**的原值,不会被后来的重新打包改写。
        // 三条出口(与 judgePartDeclaration 一一对应):
        //   · Ok         ⇒ 正常续传;
        //   · SizeDrift  ⇒ 先问服务端"能不能重置这一卷"(expectsRestart):
        //                  409 part_size_conflict ⇒ 不可重试 + 可行动作;
        //                  200 + 明确重置证据 ⇒ 按新声明从第 0 片重传;
        //                  200 但没有任何重置证据 ⇒ 停下(一个分片都不发);
        //   · ContentDrift(大小相同、内容标识不同)⇒ **只能**明确失败:服务端从大小上
        //                  看不出异常,而同一区间用不同字节覆盖会被 409 chunk_conflict 拒掉。
        // 为什么不能再靠"服务端水位 > 0"来触发(第 6 次构建那版的漏洞):实测第 11 次构建的
        // 真机 detail 对"上传中"的卷并不回报 uploadedBytes ⇒ water.uploadedBytes == 0 ⇒
        // 旧判据整条被跳过,于是按新声明发了 PUT,撞 400 size_mismatch。本判据**不依赖服务端**
        // 回报任何东西(服务端还没定稿的语义不许成为客户端不变式的前提)。
        nlohmann::json pmDecl;
        const MetaPartDecl decl = cloudReadPartsMeta(metaId, pmDecl) ? metaPartDecl(pmDecl, part.index)
                                                                    : MetaPartDecl{};
        PartDeclView dv;
        dv.declaredOnServer = decl.declaredOnServer;
        dv.declaredBytes = decl.declaredBytes;
        dv.declaredSha = decl.declaredSha;
        dv.packBytes = pkg.sizeBytes;
        dv.packSha = pkg.sha256;
        const PartDeclVerdict verdict = judgePartDeclaration(dv);
        if (verdict == PartDeclVerdict::ContentDrift) {
            removePath(pkg.zipPath); // 峰值纪律:这一卷的 zip 立刻删,不留给下一轮
            error = "part_content_changed: 第 " + std::to_string(part.index)
                + " 卷重新打包出来的内容标识(sha256 前 12 位 "
                + (pkg.sha256.empty() ? std::string("?") : pkg.sha256.substr(0, 12))
                + ")与**首次声明**时的内容标识("
                + (decl.declaredSha.empty() ? std::string("?") : decl.declaredSha.substr(0, 12))
                + ")不一致,而两次打包的字节数相同(" + std::to_string(pkg.sizeBytes)
                + " 字节)—— 服务端按大小看不出任何异常,同一区间却会用不同字节覆盖"
                  "(会被服务端 409 chunk_conflict 拒掉)。请先「放弃并删除」这份备份,"
                  "再重新上传。";
            CCGSLLogger::instance().warning(
                "cloud part " + std::to_string(part.index)
                + " re-pack content id changed while remote holds a declaration: "
                  "resume would livelock on chunk_conflict");
            return false;
        }
        const bool sizeDrift = (verdict == PartDeclVerdict::SizeDrift);
        if (sizeDrift) {
            // 与首次声明**大小**不一致 ⇒ 不许按旧声明发分片。这一条只能靠"服务端明确采纳
            // 新声明"来解除,所以把判据交给 init 回执(见 CCGSLCloudUpload.cpp 的闸门 ③)。
            CCGSLLogger::instance().warning(
                "cloud part " + std::to_string(part.index) + " re-pack size drift: declared="
                + std::to_string(decl.declaredBytes) + " repacked="
                + std::to_string(pkg.sizeBytes) + " ⇒ asking the server to re-declare");
        }

        {
            nlohmann::json pm;
            if (cloudReadPartsMeta(metaId, pm)) {
                for (auto& e : pm["parts"]) {
                    if (jget(e, "index", 0) == part.index) {
                        e["state"] = "uploading";
                        e["sizeBytes"] = pkg.sizeBytes;
                        e["sha256"] = pkg.sha256;
                        e["md5"] = pkg.md5;
                        e["zipFileName"] =
                            wideToUtf8(std::filesystem::path(utf8ToWide(pkg.zipPath))
                                           .filename()
                                           .wstring());
                    }
                }
                cloudWritePartsMeta(metaId, pm);
            }
        }
        // ---- 上传这一卷(RAII:无论成败都删 zip ⇒ 峰值不累积)----
        BackupPartUpload up;
        up.index = part.index;
        up.localPath = pkg.zipPath;
        up.sha256 = pkg.sha256;
        up.md5 = pkg.md5;
        up.sizeBytes = pkg.sizeBytes;
        up.expectsRestart = sizeDrift; // 见 judgePartDeclaration 的三态注释
        long long partUploaded = 0;
        PartInitReceipt receipt;
        const bool okPart = uploadOnePart(session, up, progress, doneTotal, plan.totalBytes,
                                          partUploaded, error, cancel, &receipt);
        removePath(pkg.zipPath); // ★ 打完这一卷立刻删
        // ---- 只在服务端**确实采纳**了本次声明时,才把"首次声明"更新成这次的 (bytes, sha) ----
        // 这一句是整条不变式的**写点**:漏掉它 ⇒ 下次续传没有可比的对象(退化成旧行为);
        // 写早了(init 失败/服务端没采纳) ⇒ 本地清单谎报声明,下次会按错的基准放行。
        if (receipt.declarationEffective && cloudReadPartsMeta(metaId, meta)) {
            bool changed = false;
            for (auto& e : meta["parts"]) {
                if (jget(e, "index", 0) == part.index) {
                    e["declaredOnServer"] = true;
                    e["declaredBytes"] = up.sizeBytes;
                    e["declaredSha"] = up.sha256;
                    changed = true;
                }
            }
            if (changed) {
                cloudWritePartsMeta(metaId, meta);
            }
        }
        if (!okPart) {
            if (cloudReadPartsMeta(metaId, meta)) {
                markPartMeta(meta, part.index, "uploading", pkg.sizeBytes, partUploaded);
                cloudWritePartsMeta(metaId, meta);
            }
            return false; // 失败也保留 meta:下次按 planFingerprint 续传
        }
        doneTotal += pkg.sizeBytes;
        ++partsReadyOut;
        if (cloudReadPartsMeta(metaId, meta)) {
            markPartMeta(meta, part.index, "ready", pkg.sizeBytes, pkg.sizeBytes);
            cloudWritePartsMeta(metaId, meta);
        }
    }
    std::string completeError;
    if (!completePartsUpload(session, plan.totalBytes, progress, completeError, cancel)) {
        error = completeError;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 新建(N>1)

bool runBackupParts(const std::string& serverName, const std::string& displayName,
                    const BackupSelection& sel, const CloudDiskPrecheck& pre,
                    CloudProgress progress, std::string& error, const std::atomic<bool>* cancel)
{
    error.clear();
    try {
        const BackupPlan& plan = pre.plan;
        if (!plan.ok || plan.partCount <= 1) {
            error = "runBackupParts called without a multi-part plan";
            return false;
        }
        // 断点续传:同 planFingerprint 的 v3/v4 meta 存在 ⇒ 复用它的 id 与已完成卷
        const std::string fingerprint = cloudPlanFingerprint(serverName, plan);
        std::string metaId = cloudFindPartsMetaByFingerprint(fingerprint);
        if (!metaId.empty()) {
            CCGSLLogger::instance().info("cloud parts resume by fingerprint id="
                                         + cloudShortId(metaId));
        }

        std::vector<BackupPartUpload> planned;
        for (const auto& p : plan.parts) {
            BackupPartUpload u;
            u.index = p.index;
            u.sizeBytes = p.plannedZipBytes; // 计划值(服务端只做上限/求和校验)
            planned.push_back(u);
        }
        PartsUploadSession session = beginPartsUpload(serverName, displayName, plan.totalBytes,
                                                     planned, cancel);
        if (!session.ok) {
            error = session.error;
            return false;
        }
        if (metaId.empty()) {
            metaId = session.id;
            cloudWritePartsMeta(metaId, cloudPartsMetaFromPlan(session.id, serverName, displayName,
                                                               plan));
        } else if (metaId != session.id) {
            // 认领到的清单属于**另一个 id**(上次运行的记录已被删/被换新):把清单改挂到
            // 本次会话的 id 上并丢掉旧的 —— 否则进度会写进一个服务端不认的 id
            // (自测实测:陈旧 meta 会让"已完成卷"判定全落空,整份重传)。
            CCGSLLogger::instance().warning("cloud parts: stale meta re-keyed from "
                                            + cloudShortId(metaId) + " to "
                                            + cloudShortId(session.id));
            cloudRemovePartsMeta(metaId);
            metaId = session.id;
            cloudWritePartsMeta(metaId, cloudPartsMetaFromPlan(session.id, serverName, displayName,
                                                               plan));
        }

        int partsReady = 0;
        if (!drivePartsUpload(plan, metaId, session, progress, error, cancel, partsReady)) {
            return false;
        }

        // 历史落盘(partCount/partsReady 供 UI)
        CloudBackupRecord rec;
        rec.id = session.id;
        rec.name = displayName;
        rec.server = serverName;
        rec.state = "ready";
        rec.createdAt = "";
        rec.sizeBytes = plan.totalBytes;
        rec.sha256 = ""; // 多分卷无整份 sha256(完整性由每卷保证)
        rec.partCount = plan.partCount;
        rec.partsReady = partsReady;
        CloudBackupStore::instance().upsertLocal(rec);
        cloudRemovePartsMeta(metaId); // 整份完成 ⇒ 本地清单功成身退
        (void)sel;
        return true;
    } catch (const winrt::hresult_error& e) {
        error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "未知异常";
    }
    return false;
}

CloudResumeResult resumeBackupUpload(const std::string& backupId, CloudProgress progress,
                                     const std::atomic<bool>* cancel)
{
    CloudResumeResult res;
    try {
        if (!cloudSafeId(backupId)) {
            res.error = "invalid backup id";
            return res;
        }
        nlohmann::json meta;
        if (!cloudReadPartsMeta(backupId, meta) || jget(meta, "version", 0) < 3) {
            // 裁决 §7-M3:没有本地清单就不假装能续传(只提供"放弃并删除")
            res.error = "no_local_plan: 本地没有该备份的分卷清单,无法续传"
                        "(只能「放弃并删除」后重新备份)";
            return res;
        }
        BackupPlan plan;
        std::string planError;
        if (!cloudBackupPlanFromResumeMeta(meta, plan, planError)) {
            res.error = "bad_local_plan: " + planError;
            return res;
        }
        const std::string serverName = jget(meta, "server", std::string());
        const std::string displayName = jget(meta, "name", std::string("resume"));
        // 服务端必须还认这个 id(404 ⇒ 已删)
        std::string detailError;
        const std::vector<int> ready = readyRemoteParts(backupId, detailError);
        if (!detailError.empty()) {
            res.error = "resume detail failed: " + detailError;
            return res;
        }
        res.partCount = plan.partCount;
        res.partsReady = static_cast<int>(ready.size());

        std::vector<BackupPartUpload> planned;
        for (const auto& p : plan.parts) {
            BackupPartUpload u;
            u.index = p.index;
            u.sizeBytes = p.plannedZipBytes;
            planned.push_back(u);
        }
        // 复用同一个 id:服务端对已 ready 的卷直接返回 reuse/幂等
        PartsUploadSession session;
        session.ok = true;
        session.id = backupId;
        session.mode = jget(meta, "mode", std::string("proxy"));
        int partsReady = 0;
        std::string error;
        if (!drivePartsUpload(plan, backupId, session, progress, error, cancel, partsReady)) {
            res.error = error;
            return res;
        }
        CloudBackupRecord rec;
        rec.id = backupId;
        rec.name = displayName;
        rec.server = serverName;
        rec.state = "ready";
        rec.sizeBytes = plan.totalBytes;
        rec.partCount = plan.partCount;
        rec.partsReady = partsReady;
        CloudBackupStore::instance().upsertLocal(rec);
        cloudRemovePartsMeta(backupId);
        res.ok = true;
        res.partsReady = partsReady;
        res.uploadedBytes = plan.totalBytes;
        return res;
    } catch (const winrt::hresult_error& e) {
        res.error = winrt::to_string(e.message());
    } catch (const std::exception& e) {
        res.error = e.what();
    } catch (...) {
        res.error = "未知异常";
    }
    return res;
}

} // namespace cloud
} // namespace ccgsl
