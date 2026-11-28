/*
 * CCGSL - CoreCreateGameServerLauncher
 * Zip helpers via vendored zlib/minizip. Includes the zip-slip path
 * traversal guard.
 */
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace ccgsl {

struct ZipExtractResult {
    bool ok = false;
    std::string error;
    std::vector<std::string> jarFiles; // root-level .jar files after extraction
};

// liftSingleSubdir=true(默认,行为与从前逐字节一致):解压后若目标目录里
// "恰好只有一个子目录且没有根文件",把它提上来一层。
// **云存档恢复必须传 false**:多分卷下某一卷可能只含一个顶层目录,提上来会把
// 内容错位到服务器根目录(静默错位,比报错更难查)。
ZipExtractResult extractZip(const std::string& zipPath, const std::string& destDir,
                            bool liftSingleSubdir = true,
                            const std::function<bool()>& shouldCancel = {});
std::string readZipEntry(const std::string& zipPath, const std::string& entryName);
// Bounded inert metadata read. Empty on missing/oversize/decompression or CRC
// failure; the actual decompressed byte count is limited, not just ZIP headers.
std::string readZipEntryBounded(const std::string& zipPath, const std::string& entryName,
                                std::size_t maxBytes);

// 列出压缩包条目名(UTF-8、正斜杠、含目录项),不解压;失败返回空列表。
std::vector<std::string> listZipEntries(const std::string& zipPath);

// 条目 + **未压缩大小**(P4 恢复侧的"按包内清单逐条校验"要判大小)。
// 为什么必须有它:清单核对要拿"包内实际字节数"跟清单里写的 size 比。用
// readZipEntry().size() 代替会把整包解压一遍(10 GiB 级包不可接受);minizip 的
// 中央目录里本来就有未压缩大小 ⇒ 只读头,零解压。
struct ZipEntryInfo {
    std::string name;      // UTF-8、正斜杠
    long long sizeBytes = 0; // 未压缩大小(目录项为 0)
    bool isDirectory = false;
};
std::vector<ZipEntryInfo> listZipEntriesEx(const std::string& zipPath);

// 逐条目**流式**读取压缩包内容(解压到内存块,不落磁盘、不整包进内存):
// 对每个条目的每个数据块调用 onChunk(entryName, data, len)。onChunk 返回 false ⇒
// 立刻停止(用于"发现即中止")。返回值语义是 **fail-closed**:
//   true  = 整个包被完整读完(调用方的结论可信);
//   false = 打不开 / 读到半路失败 / 条目信息读不出 ⇒ error 里写明原因。
// **调用方必须把 false 当作"不能证明干净"**(不许当成"没命中")。
// 用途:云存档的凭据闸门(SPEC §B9.4)与判据 7b 的包内容扫描 —— 它必须读**解压后**的
// 字节(zip 里存的是 deflate 流,扫压缩字节什么也证明不了)。
bool scanZipEntries(const std::string& zipPath,
                    const std::function<bool(const std::string& entryName,
                                             const char* data, std::size_t len)>& onChunk,
                    std::string& error);

// 打包进度回调:percent(0-100,按文件数)、currentFile(当前文件相对路径,
// 完成时为空)。在打包工作线程触发。
using ZipProgress = std::function<void(double percent, const std::string& currentFile)>;

// **额外条目**(名字 → 字节):与目录内容**合并进同一次规范排序**后写进同一个包。
// 用途:云存档的包内清单(P3,core/CCGSLBackupManifest.h 的 kBackupManifestEntryName)——
// 它是"包里的一个文件",但**不在**被 zip 的源目录里(否则会被解压回用户的服务器目录)。
//
// 契约(三条,判据盯着):
//   ① **确定性**:额外条目走同一条排序 + 同一个固定 DOS 时间(1980-01-01),
//      且字节来自调用方(不带墙钟)⇒ "同输入同字节"这条既有契约不破;
//   ② **顺序 = 规范序**:名字参与全局排序 ⇒ 读回来仍是升序(自测 ⑥-A3 的判据不变);
//   ③ **重名响亮失败**:extra 名字与源目录里的条目重名(或两条 extra 同名)⇒
//      整个打包返回 false,**绝不**静默丢一个(丢清单 = 恢复侧读不到归属)。
struct ZipExtraEntry {
    std::string name;  // 包内条目名(UTF-8、正斜杠;不许前导 '/' 或 '..')
    std::string bytes; // 条目内容
};

// Recursively pack a directory tree into a zip (minizip zip.c writer).
// Entry names are UTF-8 with forward slashes, deflated (Z_DEFLATED +
// Z_DEFAULT_COMPRESSION). Returns false and fills nothing on failure.
bool zipDirectory(const std::string& srcDir, const std::string& destZip);

// 带进度回调的打包(备份进度条用);progress 可为空。extraEntries 见 ZipExtraEntry。
bool zipDirectoryEx(const std::string& srcDir, const std::string& destZip,
                    const ZipProgress& progress,
                    const std::vector<ZipExtraEntry>& extraEntries = {});

// 宽路径 minizip 入口(返回值即 minizip 的 unzFile / zipFile,失败为 nullptr)。
// 路径按 UTF-8 解释。**不要**直接调用 minizip 的 unzOpen64/zipOpen64:
// 它们内部用 fopen(ANSI 代码页),中文/emoji 路径下恒返回 nullptr。
void* openZipReadUtf8(const std::string& utf8ZipPath);
void* openZipWriteUtf8(const std::string& utf8ZipPath, int append);

// zip 条目名 → UTF-8:条目未置「通用位标记 11(UTF-8)」时按本地 ANSI
// (中文系统 = GBK)解码,避免外部工具打的包里中文名变乱码。
std::string zipEntryNameToUtf8(const char* rawName, unsigned long flag);

} // namespace ccgsl
