#include "pch.h"
#include "CCGSLZipUtils.h"
#include "CCGSLCommon.h"
#include "CCGSLFileUtils.h"

extern "C" {
#include "minizip/unzip.h"
#include "minizip/ioapi.h"
#include "minizip/zip.h"
}

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

namespace ccgsl {

namespace {

// zip 通用位标记 bit 11:声明条目名(与注释)按 UTF-8 编码。写入中文文件名
// 的备份/整合包时必须置位,否则外部工具按 CP_ACP 解析出乱码。
constexpr uLong kZipUtf8NameFlag = 0x800;

// --- minizip 的宽路径 IO 回调 ------------------------------------------------
// minizip 只接受窄字符路径并在内部用 fopen(ANSI):中文/emoji 路径下
// unzOpen64/zipOpen64 直接返回 null(这就是「能下载但解压失败」「备份 zip
// 打不开」的根因)。这里注入一套把入参按 UTF-8 解释、用 _wfopen 直开的
// zlib 文件回调,路径全程不经过 ANSI 代码页。
voidpf ZCALLBACK wideOpen64(voidpf /*opaque*/, const void* filename, int mode)
{
    if (filename == nullptr) {
        return nullptr;
    }
    const std::wstring widePath = utf8ToWide(static_cast<const char*>(filename));
    const bool wantRead = (mode & ZLIB_FILEFUNC_MODE_READ) != 0;
    const bool wantWrite = (mode & ZLIB_FILEFUNC_MODE_WRITE) != 0;
    const wchar_t* modeStr = L"rb";
    if ((mode & ZLIB_FILEFUNC_MODE_CREATE) != 0) {
        modeStr = wantRead ? L"w+b" : L"wb";
    } else if (wantWrite) {
        modeStr = wantRead ? L"r+b" : L"r+b";
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, widePath.c_str(), modeStr) != 0) {
        return nullptr;
    }
    return f;
}

uLong ZCALLBACK wideRead(voidpf /*opaque*/, voidpf stream, void* buf, uLong size)
{
    return static_cast<uLong>(fread(buf, 1, size, static_cast<FILE*>(stream)));
}

uLong ZCALLBACK wideWrite(voidpf /*opaque*/, voidpf stream, const void* buf, uLong size)
{
    return static_cast<uLong>(fwrite(buf, 1, size, static_cast<FILE*>(stream)));
}

ZPOS64_T ZCALLBACK wideTell64(voidpf /*opaque*/, voidpf stream)
{
    return static_cast<ZPOS64_T>(_ftelli64(static_cast<FILE*>(stream)));
}

long ZCALLBACK wideSeek64(voidpf /*opaque*/, voidpf stream, ZPOS64_T offset, int origin)
{
    return static_cast<long>(_fseeki64(static_cast<FILE*>(stream),
                                       static_cast<__int64>(offset), origin));
}

int ZCALLBACK wideClose(voidpf /*opaque*/, voidpf stream)
{
    return fclose(static_cast<FILE*>(stream));
}

int ZCALLBACK wideError(voidpf /*opaque*/, voidpf stream)
{
    return ferror(static_cast<FILE*>(stream));
}

zlib_filefunc64_def* wideFileFunc()
{
    static zlib_filefunc64_def funcs = [] {
        zlib_filefunc64_def d{};
        d.zopen64_file = wideOpen64;
        d.zread_file = wideRead;
        d.zwrite_file = wideWrite;
        d.ztell64_file = wideTell64;
        d.zseek64_file = wideSeek64;
        d.zclose_file = wideClose;
        d.zerror_file = wideError;
        d.opaque = nullptr;
        return d;
    }();
    return &funcs;
}

// 条目名 → UTF-8:zip 规范用「通用位标记 11(0x800)」声明条目名就是 UTF-8。
// 未声明时(Windows 自带压缩、部分老工具)名字是本地 ANSI(中文系统 = GBK),
// 直接当 UTF-8 用会得到乱码文件名(备份/解压出来的中文目录名全是问号)。
std::string entryNameToUtf8(const char* raw, uLong flag)
{
    if (raw == nullptr) {
        return std::string();
    }
    const std::string name(raw);
    if ((flag & 0x800) != 0 || name.empty()) {
        return name;
    }
    std::wstring wide;
    std::string error;
    if (utf8ToWideChecked(name, wide, error)) {
        return name; // 已是合法 UTF-8
    }
    // 非法 UTF-8 → 走 utf8ToWide 的 CP_ACP 兼容回退,再统一转回 UTF-8。
    return wideToUtf8(utf8ToWide(name));
}

// 用 UTF-8 名字定位条目(unzLocateFile 只按原始字节比较,GBK 名字的 zip 永远
// 定位不到);命中后文件指针停在目标条目上。
bool locateEntryUtf8(unzFile zip, const std::string& normalized)
{
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        return false;
    }
    std::string nameBuf(4096, '\0');
    for (;;) {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, nameBuf.data(),
                                    static_cast<uLong>(nameBuf.size()),
                                    nullptr, 0, nullptr, 0) == UNZ_OK
            && entryNameToUtf8(nameBuf.c_str(), info.flag) == normalized) {
            return true;
        }
        if (unzGoToNextFile(zip) != UNZ_OK) {
            return false;
        }
    }
}

bool safeEntryName(const std::string& raw)
{
    // Windows 工具打包的 zip(如部分 .mcaddon/.mcpack)条目名可能用反斜杠:
    // 归一为斜杠后再做穿越检查(仍拒绝 ..、绝对路径),兼容且不降低安全性。
    std::string name = raw;
    std::replace(name.begin(), name.end(), '\\', '/');
    if (name.empty() || name.front() == '/') {
        return false;
    }
    size_t start = 0;
    for (;;) {
        const size_t pos = name.find('/', start);
        const std::string part = name.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
        if (part == "..") {
            return false;
        }
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
    return true;
}

} // namespace

void* openZipReadUtf8(const std::string& utf8ZipPath)
{
    return unzOpen2_64(utf8ZipPath.c_str(), wideFileFunc());
}

void* openZipWriteUtf8(const std::string& utf8ZipPath, int append)
{
    return zipOpen2_64(utf8ZipPath.c_str(), append, nullptr, wideFileFunc());
}

std::string zipEntryNameToUtf8(const char* rawName, unsigned long flag)
{
    return entryNameToUtf8(rawName, static_cast<uLong>(flag));
}

std::vector<ZipEntryInfo> listZipEntriesEx(const std::string& zipPath)
{
    std::vector<ZipEntryInfo> entries;
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        return entries;
    }
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        return entries;
    }
    std::string entryName(4096, '\0');
    do {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, entryName.data(),
                                    static_cast<uLong>(entryName.size()),
                                    nullptr, 0, nullptr, 0) == UNZ_OK) {
            ZipEntryInfo e;
            e.name = entryNameToUtf8(entryName.c_str(), info.flag);
            e.sizeBytes = static_cast<long long>(info.uncompressed_size);
            e.isDirectory = !e.name.empty() && e.name.back() == '/';
            entries.push_back(e);
        }
    } while (unzGoToNextFile(zip) == UNZ_OK);
    unzClose(zip);
    return entries;
}

std::vector<std::string> listZipEntries(const std::string& zipPath)
{
    std::vector<std::string> entries;
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        return entries;
    }
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        return entries;
    }
    std::string entryName(4096, '\0');
    do {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, entryName.data(),
                                    static_cast<uLong>(entryName.size()),
                                    nullptr, 0, nullptr, 0) == UNZ_OK) {
            entries.push_back(entryNameToUtf8(entryName.c_str(), info.flag));
        }
    } while (unzGoToNextFile(zip) == UNZ_OK);
    unzClose(zip);
    return entries;
}

// 逐条目流式扫描(见头文件:fail-closed 语义)。读的是**解压后**的字节。
bool scanZipEntries(const std::string& zipPath,
                    const std::function<bool(const std::string& entryName,
                                             const char* data, std::size_t len)>& onChunk,
                    std::string& error)
{
    error.clear();
    unzFile zip = openZipReadUtf8(zipPath);
    if (zip == nullptr) {
        error = "zip open failed: " + zipPath;
        return false;
    }
    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        error = "zip has no entry";
        return false;
    }
    std::string entryName(4096, '\0');
    std::string buffer(256 * 1024, '\0');
    bool ok = true;
    do {
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, entryName.data(),
                                    static_cast<uLong>(entryName.size()),
                                    nullptr, 0, nullptr, 0) != UNZ_OK) {
            error = "zip entry info failed";
            ok = false;
            break;
        }
        const std::string name = entryNameToUtf8(entryName.c_str(), info.flag);
        // 目录项(以 '/' 结尾)没有内容,跳过;但仍然通知一次(空块),
        // 让调用方有机会按名字记账。
        const bool isDir = (!name.empty() && name.back() == '/') || (info.external_fa & 0x10) != 0;
        if (isDir) {
            if (!onChunk(name, nullptr, 0)) {
                break;
            }
            continue;
        }
        if (unzOpenCurrentFile(zip) != UNZ_OK) {
            error = "zip entry open failed: " + name;
            ok = false;
            break;
        }
        int n = 0;
        bool stop = false;
        while ((n = unzReadCurrentFile(zip, buffer.data(),
                                       static_cast<unsigned>(buffer.size()))) > 0) {
            if (!onChunk(name, buffer.data(), static_cast<std::size_t>(n))) {
                stop = true;
                break;
            }
        }
        if (n < 0) {
            error = "zip entry read failed: " + name;
            ok = false;
        }
        unzCloseCurrentFile(zip);
        if (!ok || stop) {
            break;
        }
    } while (unzGoToNextFile(zip) == UNZ_OK);
    unzClose(zip);
    return ok;
}

ZipExtractResult extractZip(const std::string& zipPath, const std::string& destDir,
                            bool liftSingleSubdir, const std::function<bool()>& shouldCancel)
{
    ZipExtractResult result;
    const auto canceled = [&] { return shouldCancel && shouldCancel(); };
    if (canceled()) { result.error = "已取消解压"; return result; }
    std::error_code ec;
    std::filesystem::create_directories(fsPath(destDir), ec);

    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        result.error = "压缩包读取失败(文件不存在或路径无法解析): " + zipPath;
        return result;
    }

    if (unzGoToFirstFile(zip) != UNZ_OK) {
        unzClose(zip);
        result.error = "压缩包为空";
        return result;
    }

    std::string entryName(4096, '\0');
    std::string buffer(256 * 1024, '\0');
    int nextResult = UNZ_OK;

    do {
        if (canceled()) {
            unzClose(zip);
            result.error = "已取消解压";
            return result;
        }
        unz_file_info64 info;
        if (unzGetCurrentFileInfo64(zip, &info, entryName.data(),
                                    static_cast<uLong>(entryName.size()),
                                    nullptr, 0, nullptr, 0) != UNZ_OK) {
            unzClose(zip);
            result.error = "读取压缩包条目失败";
            return result;
        }
        const std::string name = entryNameToUtf8(entryName.c_str(), info.flag);
        if (!safeEntryName(name)) {
            unzClose(zip);
            result.error = "压缩包包含不安全路径: " + name;
            return result;
        }

        const std::string targetPath = destDir + "/" + name;
        const bool isDir = !name.empty() && name.back() == '/' || (info.external_fa & 0x10) != 0;

        if (isDir) {
            std::filesystem::create_directories(std::filesystem::path(utf8ToWide(targetPath)), ec);
        } else {
            std::filesystem::create_directories(
                std::filesystem::path(utf8ToWide(targetPath)).parent_path(), ec);
            if (unzOpenCurrentFile(zip) != UNZ_OK) {
                unzClose(zip);
                result.error = "打开压缩包条目失败: " + name;
                return result;
            }
            // 宽路径直开(路径含 emoji 等字符时窄路径会按 ANSI 代码页写错)。
            FILE* out = nullptr;
            if (_wfopen_s(&out, utf8ToWide(targetPath).c_str(), L"wb") != 0 || out == nullptr) {
                unzCloseCurrentFile(zip);
                unzClose(zip);
                result.error = "写入文件失败: " + targetPath;
                return result;
            }
            int n = 0;
            bool writeOk = true;
            while ((n = unzReadCurrentFile(zip, buffer.data(),
                                           static_cast<unsigned>(buffer.size()))) > 0) {
                if (canceled()) { writeOk = false; result.error = "已取消解压"; break; }
                if (!file_write(out, buffer.data(), static_cast<size_t>(n))) {
                    writeOk = false; result.error = "写入文件失败: " + name; break;
                }
            }
            if (fflush(out) != 0) { writeOk = false; result.error = "写入文件失败: " + name; }
            file_close(out);
            const int closeResult = unzCloseCurrentFile(zip);
            if (!writeOk || n < 0 || closeResult != UNZ_OK || canceled()) {
                unzClose(zip);
                if (result.error.empty()) result.error = canceled() ? "已取消解压" : "压缩包校验失败: " + name;
                return result;
            }
        }
    } while ((nextResult = unzGoToNextFile(zip)) == UNZ_OK);
    unzClose(zip);
    if (nextResult != UNZ_END_OF_LIST_OF_FILE) {
        result.error = "读取压缩包目录失败";
        return result;
    }
    if (canceled()) { result.error = "已取消解压"; return result; }

    // if there is exactly one subdirectory and no root files, lift its
    // contents up one level.
    std::vector<std::filesystem::path> subDirs;
    bool hasFile = false;
    for (const auto& e : std::filesystem::directory_iterator(
             std::filesystem::path(utf8ToWide(destDir)), ec)) {
        if (ec) {
            break;
        }
        if (e.is_directory()) {
            subDirs.push_back(e.path());
        } else {
            hasFile = true;
        }
    }
    if (liftSingleSubdir && subDirs.size() == 1 && !hasFile) {
        const std::filesystem::path sub = subDirs[0];
        const std::filesystem::path destW(utf8ToWide(destDir));
        for (const auto& e : std::filesystem::directory_iterator(sub, ec)) {
            if (ec) {
                break;
            }
            std::filesystem::rename(e.path(), destW / e.path().filename(), ec);
        }
        std::filesystem::remove(sub, ec);
    }

    // Collect root-level jars.
    for (const auto& e : std::filesystem::directory_iterator(
             std::filesystem::path(utf8ToWide(destDir)), ec)) {
        if (ec) {
            break;
        }
        if (e.is_regular_file()) {
            const std::string fn = fsFileNameUtf8(e.path());
            if (endsWith(toLower(fn), ".jar")) {
                result.jarFiles.push_back(fn);
            }
        }
    }

    result.ok = true;
    return result;
}

std::string readZipEntry(const std::string& zipPath, const std::string& entryName)
{
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) {
        return std::string();
    }
    std::string normalized = entryName;
    while (!normalized.empty() && normalized.front() == '/') {
        normalized.erase(0, 1);
    }
    // 按 UTF-8 名字自建定位(unzLocateFile 只比原始字节,GBK 名字的 zip
    // 永远定位不到;imports 的 mods.toml/manifest 读取因此静默失败)。
    if (!locateEntryUtf8(zip, normalized)
        || unzOpenCurrentFile(zip) != UNZ_OK) {
        unzClose(zip);
        return std::string();
    }
    std::string result;
    std::string buffer(256 * 1024, '\0');
    int n = 0;
    while ((n = unzReadCurrentFile(zip, buffer.data(),
                                   static_cast<unsigned>(buffer.size()))) > 0) {
        result.append(buffer.data(), n);
    }
    unzCloseCurrentFile(zip);
    unzClose(zip);
    return result;
}


std::string readZipEntryBounded(const std::string& zipPath, const std::string& entryName,
                                std::size_t maxBytes)
{
    unzFile zip = unzOpen2_64(zipPath.c_str(), wideFileFunc());
    if (zip == nullptr) return {};
    if (!locateEntryUtf8(zip, entryName)) { unzClose(zip); return {}; }
    unz_file_info64 info{};
    if (unzGetCurrentFileInfo64(zip, &info, nullptr, 0, nullptr, 0, nullptr, 0) != UNZ_OK
        || info.uncompressed_size > maxBytes || unzOpenCurrentFile(zip) != UNZ_OK) {
        unzClose(zip); return {};
    }
    std::string result;
    std::string buffer(32 * 1024, '\0');
    int count = 0;
    bool ok = true;
    while ((count = unzReadCurrentFile(zip, buffer.data(), static_cast<unsigned>(buffer.size()))) > 0) {
        if (static_cast<std::size_t>(count) > maxBytes - result.size()) { ok = false; break; }
        result.append(buffer.data(), static_cast<std::size_t>(count));
    }
    if (count < 0) ok = false;
    if (unzCloseCurrentFile(zip) != UNZ_OK) ok = false;
    unzClose(zip);
    return ok ? result : std::string();
}

bool zipDirectory(const std::string& srcDir, const std::string& destZip)
{
    return zipDirectoryEx(srcDir, destZip, nullptr);
}

bool zipDirectoryEx(const std::string& srcDir, const std::string& destZip,
                    const ZipProgress& progress,
                    const std::vector<ZipExtraEntry>& extraEntries)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(fsPath(srcDir), ec)) {
        return false;
    }
    // 目标路径含非 ASCII(中文/emoji)时先写应用数据目录下的临时文件,成功后
    // 经宽字符 copy_file 落位(minizip 侧已注入宽路径回调,这里顺带避免
    // 「目标 zip 位于源目录内」时把正在写入的 zip 也打进包里)。
    bool useTemp = false;
    for (const unsigned char ch : destZip) {
        if (ch >= 0x80) {
            useTemp = true;
            break;
        }
    }
    std::string realDest = destZip;
    std::string tempDest;
    if (useTemp) {
        // 临时件落在 CloudBackupTemp/ 下(启动清理按白名单+age 兜底),而不是散落在
        // 数据根目录 —— 那里没人扫,一旦早退/崩溃就永久留一份 .tmp_zip_*.zip。
        const std::string tempDir = dataPath("CCGSL/CloudBackupTemp");
        std::error_code ecDir;
        std::filesystem::create_directories(std::filesystem::path(utf8ToWide(tempDir)), ecDir);
        tempDest = tempDir + "/.tmp_zip_" + std::to_string(GetTickCount64()) + ".zip";
        realDest = tempDest;
    }

    zipFile zip = zipOpen2_64(realDest.c_str(), APPEND_STATUS_CREATE, nullptr, wideFileFunc());
    if (zip == nullptr) {
        // 早退也要删临时件:zipOpen2_64 可能已经建了空文件(实测泄漏点)
        if (useTemp) {
            std::error_code e2;
            std::filesystem::remove(std::filesystem::path(utf8ToWide(tempDest)), e2);
        }
        return false;
    }

    const std::filesystem::path root(utf8ToWide(srcDir));
    // 预扫描统计文件数(进度分母;大存档备份需要进度反馈,生产反馈 #9)。
    size_t totalFiles = 0;
    size_t doneFiles = 0;
    if (progress) {
        std::error_code ec2;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec2)) {
            if (ec2) {
                break;
            }
            if (entry.is_regular_file(ec2)) {
                ++totalFiles;
            }
        }
    }
    std::string buffer(256 * 1024, '\0');
    bool ok = true;

    // ★★ 条目顺序**必须确定**(第 12 次构建):旧实现直接遍历 recursive_directory_iterator
    // ⇒ 顺序 = 文件系统的枚举顺序(NTFS 不保证稳定;目录刚被重建时尤其不可依赖)。
    // 后果不是"包大小变了"(总字节数与顺序无关),而是"**同样的内容两次打包 ≠ 同样的字节**"
    // —— sha256/逐字节内容与顺序有关 ⇒ 续传的包身份比对、秒传(同一内容不重传)、去重全部
    // 建立在一条不成立的前提上(真机实测:同一卷两次打包 700815 vs 700816)。
    // 判据:先把条目收齐、按**相对路径(正斜杠)**排序再写;rel 同时就是 zip 里的条目名
    // ⇒ 排序键与包内名字一一对应(目录条目 "data/" 排在其子项之前:'/'=0x2F 小于多数名字字符)。
    // 内存:只多存一份 (相对路径, 绝对路径) 列表;真正的内容仍是一卷一卷流式写。
    //
    // ★ P3:额外条目(包内清单)**与目录内容合并进同一次排序**(extraIndex >= 0 的那些),
    //   这样"条目顺序 = 规范序"这条既有判据(自测 ⑥-A3)对含清单的包仍然成立 ——
    //   否则清单只能追加在最后,读回来的顺序立刻变降序。内容来自调用方内存
    //   (不读文件、不带墙钟)⇒ 确定性不受影响。
    struct SortedItem {
        std::wstring name;
        std::filesystem::path path; // extraIndex >= 0 时为空
        int extraIndex = -1;
    };
    std::vector<SortedItem> entries;
    {
        std::error_code itEc;
        // ⚠ 第 13 次构建的编译失败点(C3531):**`auto` 的每一个声明符都必须自带初始化器** ——
        //    `for (auto it = X(root, ec), end; …)` 里 `end` 没有 ⇒ 类型推不出 ⇒ `it != end` 解析不了
        //    (C2593)。同一句里写成**具体类型**(`recursive_directory_iterator it(root, ec), end;`)
        //    本来是合法的,坑在"照 for 循环惯例同时写 auto 与 end"。
        //    修法(两件事一起做,避免再次踩):
        //      ① 哨兵 `itEnd` 用**具体类型**单独声明,循环里只留**一个** `auto`(带初始化器);
        //      ② 机械闸门 `fix-resumedecl/auto-lint.py` 把这一类("auto 的后续声明符缺初始化器")
        //         变成可判定的判据(带自检真值表:本行原文必须 FAIL、合法形态必须 OK)。
        const std::filesystem::recursive_directory_iterator itEnd;
        for (auto it = std::filesystem::recursive_directory_iterator(root, itEc);
             !itEc && it != itEnd; it.increment(itEc)) {
            std::error_code relEc;
            const std::filesystem::path relPath =
                std::filesystem::relative(it->path(), root, relEc);
            if (relEc) {
                // 相对路径算不出来(权限/IO)⇒ 与旧实现同语义:**整体失败**,绝不静默漏条目。
                ok = false;
                break;
            }
            if (relPath.empty()) {
                continue; // 根目录自身(recursive_directory_iterator 不会产出它,防御性保留)
            }
            SortedItem si;
            si.name = relPath.generic_wstring();
            si.path = it->path();
            entries.push_back(si);
        }
        if (itEc) {
            ok = false; // 构造或 increment 报错 ⇒ 与旧实现同语义(不再写任何条目)
        }
        // 额外条目:先校验名字(相对路径、不许 '..'/前导 '/'),再并进同一个排序序列。
        for (std::size_t i = 0; i < extraEntries.size(); ++i) {
            const std::string& nm = extraEntries[i].name;
            const bool bad = nm.empty() || nm.front() == '/' || nm.front() == '\\'
                || nm.find("..") != std::string::npos || nm.back() == '/';
            if (bad) {
                ok = false;
                break;
            }
            SortedItem si;
            si.name = utf8ToWide(nm);
            si.extraIndex = static_cast<int>(i);
            entries.push_back(si);
        }
        std::sort(entries.begin(), entries.end(),
                  [](const SortedItem& a, const SortedItem& b) { return a.name < b.name; });
        // 重名侦测(源目录条目 vs extra、extra vs extra):**响亮失败**,绝不静默丢一个
        // (丢的若是包内清单,恢复侧就再也读不到"这包属于哪台服务器")。
        for (std::size_t i = 1; i < entries.size(); ++i) {
            if (entries[i].name == entries[i - 1].name) {
                ok = false;
                break;
            }
        }
    }

    // ★★ 第 15 次构建:条目头里的 DOS 日期/时间必须写**固定值**(根因见下)。
    //   `third-party/zlib/minizip/zip.c` 的 `zi_dos_date(zipfi)`:当 `zipfi == NULL` 时**回退到
    //   `time(NULL)`/`localtime`,把"打包那一刻的本地时间"写进每条目的 local header(偏移 10/12)
    //   与中央目录 ⇒ **同一份内容、两次打包只要跨过 DOS 时间的 2 秒栅格(秒字段 = 秒/2),字节就不同,
    //   而总字节数一模一样**。真机实测(第 14 次构建,6 次里 1 次):
    //     `⑥-C③ … part_content_changed … sha 72aaa09252c2 vs ff37f9b7c59d,两次打包的字节数相同 1024665`
    //   Mac 侧 `model/ziptime` 可按需复现:同一目录相隔 2.2 s 打两次 ⇒ 字节不同、大小相同;
    //   换成下面的固定日期 ⇒ 逐字节相同。判据(写进 ⑥-D + judge J19):
    //     **同一输入、两次打包跨过 DOS 时间栅格 ⇒ 仍逐字节相同**。
    //   取 1980-01-01 00:00:00(dosDate=0x210000、dosTime=0)= "Zip 里不写时间"的通行做法;
    //   external_attr 仍取 0(zipfi->external_fa=0,与改前 nullptr 的取值一致 ⇒ 不引入额外差异)。
    zip_fileinfo fixedDate{};
    fixedDate.dosDate = 0x210000; // (1980-1980)<<25 | 1<<21 | 1<<16;低 16 位 = 时间 = 0

    for (const auto& item : entries) {
        if (!ok) {
            break; // 收集阶段就出错(目录遍历失败/重名)⇒ 与旧实现同语义:不再写任何条目
        }
        // ---- 额外条目(内存内容;P3 的包内清单)。同一个 fixedDate ⇒ 确定性不变。----
        if (item.extraIndex >= 0) {
            const ZipExtraEntry& ex = extraEntries[static_cast<std::size_t>(item.extraIndex)];
            const std::string& body = ex.bytes;
            if (zipOpenNewFileInZip4_64(zip, ex.name.c_str(), &fixedDate, nullptr, 0, nullptr, 0,
                                        nullptr, Z_DEFLATED, Z_DEFAULT_COMPRESSION, 0, -MAX_WBITS,
                                        DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, nullptr, 0, 0,
                                        kZipUtf8NameFlag, 1) != ZIP_OK) {
                ok = false;
                break;
            }
            if (!body.empty()
                && zipWriteInFileInZip(zip, body.data(), static_cast<unsigned>(body.size()))
                       != ZIP_OK) {
                ok = false;
                break;
            }
            if (zipCloseFileInZip(zip) != ZIP_OK) {
                ok = false;
                break;
            }
            continue;
        }
        const std::filesystem::path& path = item.path;
        const std::string rel = wideToUtf8(item.name);
        if (std::filesystem::is_directory(path, ec)) {
            if (rel.empty()) {
                continue; // the root itself
            }
            const std::string dirName = rel + "/";
            if (zipOpenNewFileInZip4_64(zip, dirName.c_str(), &fixedDate, nullptr, 0, nullptr, 0, nullptr,
                                        Z_DEFLATED, Z_DEFAULT_COMPRESSION, 0, -MAX_WBITS,
                                        DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, nullptr, 0, 0,
                                        kZipUtf8NameFlag, 1) != ZIP_OK
                || zipCloseFileInZip(zip) != ZIP_OK) {
                ok = false;
                break;
            }
            continue;
        }
        if (std::filesystem::is_regular_file(path, ec)) {
            // 宽路径直开:std::ifstream 会把宽路径按 ANSI 代码页转窄,
            // 文件名含 emoji 等字符时抛 "No mapping for the Unicode character..."。
            FILE* in = nullptr;
            if (_wfopen_s(&in, path.c_str(), L"rb") != 0 || in == nullptr) {
                ok = false;
                break;
            }
            // 用 ...InZip4_64 并置「通用位标记 11」,声明条目名是 UTF-8:
            // 否则中文文件名在 Windows 资源管理器/服务端解压时全变乱码。
            if (zipOpenNewFileInZip4_64(zip, rel.c_str(), &fixedDate, nullptr, 0, nullptr, 0, nullptr,
                                        Z_DEFLATED, Z_DEFAULT_COMPRESSION, 0, -MAX_WBITS,
                                        DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, nullptr, 0, 0,
                                        kZipUtf8NameFlag, 1) != ZIP_OK) {
                file_close(in);
                ok = false;
                break;
            }
            size_t n = 0;
            while ((n = fread(buffer.data(), 1, buffer.size(), in)) > 0) {
                if (zipWriteInFileInZip(zip, buffer.data(), static_cast<unsigned>(n)) != ZIP_OK) {
                    ok = false;
                    break;
                }
            }
            file_close(in);
            if (!ok || zipCloseFileInZip(zip) != ZIP_OK) {
                ok = false;
                break;
            }
            ++doneFiles;
            if (progress && totalFiles > 0) {
                try {
                    progress(static_cast<double>(doneFiles) * 100.0 / static_cast<double>(totalFiles), rel);
                } catch (...) {
                }
            }
        }
    }

    if (zipClose(zip, nullptr) != ZIP_OK) {
        ok = false;
    }
    if (ok && useTemp) {
        ec.clear();
        std::filesystem::copy_file(utf8ToWide(tempDest), utf8ToWide(destZip),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        ok = !ec;
    }
    if (useTemp) {
        std::error_code e2;
        std::filesystem::remove(utf8ToWide(tempDest), e2);
    }
    if (progress && ok) {
        try {
            progress(100.0, "");
        } catch (...) {
        }
    }
    return ok;
}

} // namespace ccgsl
