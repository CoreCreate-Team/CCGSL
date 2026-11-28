/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档上传:分片上传 + 断点续传 + 下载(Range)。接口见 SPEC 第 11 节(冻结)。
 *
 * 本仓库原没有上传链路(CCGSLHttpDownload.h 只有 GET→落盘;CCGSLSyncHttp.h 是
 * 字符串 body 且没有 ResponseHeadersRead),所以这里按既有铁律新建:
 *   · 一律 `HttpCompletionOption::ResponseHeadersRead`(默认完成语义会等整个
 *     响应体,大包必超时 —— 见 core/CCGSLHttpDownload.h:168-174);
 *   · 读/写一律 `_wfopen_s` 宽路径,**不用 std::ofstream**(中文路径会炸);
 *   · 三 catch 齐全(hresult_error 不是 std::exception 派生,漏了会
 *     0xC0000409 fail-fast);
 *   · 进度节流 / 取消 / 慢启动 / 重试策略照 httpDownloadFile 的骨架,方向反过来;
 *   · 超时常量取 core/CCGSLHttpDownload.h:27-42。
 */
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace ccgsl {
namespace cloud {

struct UploadResult {
    bool ok = false;
    std::string id;
    std::string error;
    long long uploadedBytes = 0;
};

// 进度回调(phase 为 ASCII 关键字:pack/hash/upload/complete/download/extract/done;
// detail 给日志/自测读,用户可见文案由 UI 层本地化)。
using CloudProgress = std::function<void(const std::string& phase, int percent,
                                         const std::string& detail)>;

// 分片上传一个备份包:POST 初始化(或复用续传 id)→ 逐片 PUT(Content-Range +
// X-Chunk-Sha256)→ POST complete 校验整包 sha256。
// 续传:先 GET /backups/{id} 读 uploadedBytes 决定从哪片继续;offset 落盘到
// dataPath("CCGSL/cloud_upload_<id>.meta")(照 .dlmeta 的语义:成功即删除,
// 失败保留以便下次续传)。
UploadResult uploadBackupFile(const std::string& zipPath, const std::string& serverName,
                              const std::string& displayName, const std::string& sha256,
                              CloudProgress progress, const std::atomic<bool>* cancel);

// 下载备份包(支持 Range 续传:destZipPath + ".partial" 已有字节数即为续传起点),
// 落盘后校验 sha256(期望值取自本地历史;本地没有时取 GET /backups/{id})。
bool downloadBackupFile(const std::string& id, const std::string& destZipPath,
                        CloudProgress progress, std::string& error,
                        const std::atomic<bool>* cancel);

// 逐卷下载(SPEC §16.5.9;与整份下载同源:Range 续传/直链/5113 特判一致)。
// expectedSize/expectedSha 由服务端 detail 的该卷字段给出(<=0/空 时会自行回读 detail)。
// partTotal:本份备份的**总卷数**(调用方已知的 parts.size())⇒ 进度 detail 里可带 "part=<i>/<N>"
// (对齐 ui/Pages/CloudUiHelpers.h 的 cloudParsePartProgress 契约:只认 "part=<i>/<N>")。
// 缺省 0 = 不带 /N(保持旧行为,兼容既有调用方)。
bool downloadBackupPart(const std::string& id, int partIndex, const std::string& destZipPath,
                        long long expectedSize, const std::string& expectedSha,
                        CloudProgress progress, std::string& error,
                        const std::atomic<bool>* cancel, int partTotal = 0);

// 大文件流式计算 sha256(小写 hex;打不开/读失败返回空串,不退化成
// sha256("")=e3b0c442…,否则"读不到"看起来像"内容为空")。
std::string fileSha256Hex(const std::string& path);

// 一份文件的两个摘要。**一趟遍历同时算**(SPEC 14.1:123pan file/create 的 etag
// 要求文件 MD5,我们的契约要求 sha256;为了 MD5 再整读一遍 10 GiB 的包不可接受)。
struct FileDigests {
    std::string sha256;
    std::string md5;
};
FileDigests fileSha256AndMd5(const std::string& path);

// 带 MD5 的上传入口(冻结的 uploadBackupFile 没有 md5 参数):runBackup 用它,
// 避免"打包后为 MD5 再读一遍"。参数/语义与 uploadBackupFile 完全一致。
UploadResult uploadBackupFileWithDigests(const std::string& zipPath, const std::string& serverName,
                                         const std::string& displayName,
                                         const std::string& sha256, const std::string& md5,
                                         CloudProgress progress,
                                         const std::atomic<bool>* cancel);

// 上传分片元数据文件路径(续传 offset 落盘处;id 非法时返回空串)。
std::string cloudUploadMetaPath(const std::string& id);

// 服务端未给 chunkSize 时的回退片大小(SPEC 4.2 默认 8 MiB)。
constexpr long long kDefaultChunkBytes = 8LL * 1024 * 1024;
constexpr long long kMinChunkBytes = 64LL * 1024;
constexpr long long kMaxChunkBytes = 64LL * 1024 * 1024;
// 服务端给的 sliceSize 是**权威值**(裁决 §7-M7):只做下界保护;超过这个硬上限
// 视为"荒谬值" ⇒ 报可执行错误,不再静默回退 8 MiB(平台样例出现过 100 MB)。
constexpr long long kMaxSliceBytesHardLimit = 256LL * 1024 * 1024;

// ---- 多分卷上传(SPEC §16;CLIENT-PLAN §1.3)------------------------------
// 一卷一个**自包含 zip**;本层只管"一卷一个文件"的字节搬运,不关心卷内清单。
struct BackupPartUpload {
    int index = 1;           // 从 1 起(服务端契约)
    std::string localPath;   // 该卷 zip 路径(调用方在**本卷上传成功后**立刻删)
    std::string sha256;
    std::string md5;
    long long sizeBytes = 0;
    // ---- 第 12 次构建新增(只增字段,既有调用点零改动)----
    // 本次重新打包出来的大小与**首次成功 init 声明的**大小不一致(PartDeclVerdict::SizeDrift)
    // ⇒ true。语义:"这一卷要向服务端**重新声明**大小,因此必须拿到它**明确采纳**的回执",
    // 否则一个分片都不许发(判据见 CCGSLCloudUploadDetail.h 的 partInitAdoptedDeclaration)。
    bool expectsRestart = false;
};

// 该卷 init 回执的真正定义在 core/CCGSLCloudUploadDetail.h(内部共享层,依赖 winrt);
// 这里只**前置声明** —— 调用方传 nullptr 时完全不需要它的定义(既有调用点因此零改动)。
struct PartInitReceipt;

// ---- 多分卷上传的**流式三件套**(CLIENT-PLAN §1.3 的"打包一卷 → 上传一卷")----
// 为什么拆三件:峰值断言要求"全程不同时存在两个卷 zip",所以必须由调用方
// "打包一卷 → 上传一卷 → 删一卷"逐个驱动,而不是先把 N 个 zip 都打完。
struct PartsUploadSession {
    bool ok = false;
    std::string id;
    std::string error;
    std::string mode;            // 服务端为整份选的传输模式(每卷 init 会再给一次)
    long long sliceSize = 0;
    std::vector<int> remoteIndexes; // 服务端确认的分卷序号(升序)
};

// ① 建立整份会话:POST /backups{sizeBytes=Σ计划, parts:[{index,sizeBytes}]}
PartsUploadSession beginPartsUpload(const std::string& serverName, const std::string& displayName,
                                    long long totalBytes,
                                    const std::vector<BackupPartUpload>& parts,
                                    const std::atomic<bool>* cancel);

// ② 上传**一卷**:parts/{i}/init(该卷 size/sha256/md5)→ 逐片 → parts/{i}/complete
//    reuse=true(秒传)时跳过字节但仍会走 complete(幂等)。
//    localPath 必须在这之后由调用方立刻删掉(峰值 = S + Z_part)。
//    receipt(可选,缺省 nullptr ⇒ 既有调用点零改动):该卷 init 的只读回执。调用方靠它
//    把"服务端是否已握有本卷声明"(declarationEffective)落到本地清单,并区分
//    "服务端明确重置了该卷"与"服务端静默保留了旧声明"。
bool uploadOnePart(const PartsUploadSession& session, const BackupPartUpload& part,
                   CloudProgress progress, long long doneTotalBefore, long long totalBytes,
                   long long& partUploadedBytes, std::string& error,
                   const std::atomic<bool>* cancel, PartInitReceipt* receipt = nullptr);

// ③ 整份收尾:POST /backups/{id}/complete(**不声明 sizeBytes**)
bool completePartsUpload(const PartsUploadSession& session, long long totalBytes,
                         CloudProgress progress, std::string& error,
                         const std::atomic<bool>* cancel);

// 大文件流式计算 sha256(小写 hex;打不开/读失败返回空串,不退化成
} // namespace cloud

// 兼容别名:两种调用写法(ccgsl::cloud::x / ccgsl::x)都指向同一份定义。
using cloud::BackupPartUpload;
using cloud::PartsUploadSession;
using cloud::beginPartsUpload;
using cloud::completePartsUpload;
using cloud::uploadOnePart;
using cloud::CloudProgress;
using cloud::FileDigests;
using cloud::UploadResult;
using cloud::fileSha256AndMd5;
using cloud::uploadBackupFileWithDigests;
using cloud::downloadBackupFile;
using cloud::downloadBackupPart;
using cloud::fileSha256Hex;
using cloud::uploadBackupFile;

} // namespace ccgsl
