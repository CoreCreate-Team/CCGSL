/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:Token 落盘实现(DPAPI 密文 + 原子写 + 坏文件自清)。
 *
 * 文件布局(8 字节小端定长头 + 全 DPAPI blob;**头里没有任何可辨认的字面量**):
 *     [0..3]  格式版本(uint32 LE)
 *     [4..7]  blob 字节数(uint32 LE)
 *     [8..]   CryptProtectData 的输出(密文)
 *
 * 为什么头里不留"魔数"串:魔数唯一的作用是把"不是我们写的文件"与"我们的文件坏了"
 * 分开(纯诊断)。而它在可执行文件里会留下一个可被二进制扫描到的字面量 —— 集成阶段
 * 要能断言"构建新鲜度探针串已消失",所以这里刻意不放任何可扫描的字面量:
 * 版本 + 长度 + DPAPI 自身的完整性校验三者合起来已经能挡住垃圾文件(见 loadAccount)。
 *
 * 为什么整块 AccountState 都加密而不是"只加密 token、其余明文":
 *   phoneMasked / userId 也是用户身份信息;而且"这个文件里有没有 token"这种事
 *   不该留给审计人员逐字段判断 —— 只有一个 blob,谁都不用猜。
 *
 * 为什么坏文件要删:留着它,每次启动/每次 isLoggedIn() 都要再解一次密、再失败一次;
 * 而且用户看到的会是"登录状态时有时无"。删掉 = 干净的"未登录",重新登录即可。
 */

#include "pch.h"
#include "CCGSLCloudAccount.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>

#include <wincrypt.h>

#include "CCGSLCommon.h"     // utf8ToWide
#include "CCGSLFileUtils.h"  // dataPath / readFileEx / writeFile
#include "CCGSLJsonSafe.h"
#include "CCGSLLogger.h"

namespace ccgsl {
namespace cloud {

namespace {

// 版本只用于"格式对不对";没有魔数(见文件头注释:不留可扫描字面量)。
constexpr uint32_t kFormatVersion = 1;
constexpr size_t kHeaderBytes = 8; // 4 版本 + 4 长度

// 证书容器路径:UTF-8 + dataPath(仓库铁律:禁止 std::filesystem::path::string())。
std::string accountFilePath()
{
    return dataPath("CCGSL/cloud_account.bin");
}

std::string tempFilePath()
{
    return accountFilePath() + ".tmp";
}

// 删文件(永不抛;error_code 版本)。
void removeQuietly(const std::string& path)
{
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(utf8ToWide(path)), ec);
}

// 原子写:先写 .tmp,再改名覆盖。断电/崩溃时最坏是留下一个 .tmp,
// 绝不会出现"写了一半的密文文件"(那会被下次启动当成坏文件删掉 = 白登录一次)。
bool writeRawAtomic(const std::string& bytes)
{
    const std::string tmp = tempFilePath();
    if (!writeFile(tmp, bytes)) {
        removeQuietly(tmp);
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(std::filesystem::path(utf8ToWide(tmp)),
                           std::filesystem::path(utf8ToWide(accountFilePath())), ec);
    if (ec) {
        removeQuietly(tmp);
        return false;
    }
    return true;
}

void appendU32(std::string& out, uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

uint32_t readU32(const char* p)
{
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0]))
         | (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8)
         | (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16)
         | (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24);
}

// DPAPI 加密(当前用户范围;UI_FORBIDDEN = 绝不弹对话框)。
// 无头自测里弹一个没人点的确认框 = 自测挂死,所以这个标志是必须的。
bool dpapiProtect(const std::string& plain, std::string& out)
{
    if (plain.empty()) {
        return false;
    }
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()));
    in.cbData = static_cast<DWORD>(plain.size());
    DATA_BLOB enc{};
    if (!CryptProtectData(&in, L"CCGSL cloud account", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &enc)) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(enc.pbData), enc.cbData);
    SecureZeroMemory(enc.pbData, enc.cbData); // 密文也抹掉:释放的内存不留残留
    LocalFree(enc.pbData);
    return true;
}

// DPAPI 解密。文件被改过 / 换了用户 / 换了机器 ⇒ 这里失败(CRYPT_E_* 或
// ERROR_INVALID_DATA),调用方据此返回空并清文件。
bool dpapiUnprotect(const std::string& blob, std::string& out)
{
    if (blob.empty()) {
        return false;
    }
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(blob.data()));
    in.cbData = static_cast<DWORD>(blob.size());
    DATA_BLOB dec{};
    LPWSTR desc = nullptr;
    if (!CryptUnprotectData(&in, &desc, nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &dec)) {
        if (desc != nullptr) {
            LocalFree(desc);
        }
        return false;
    }
    if (desc != nullptr) {
        LocalFree(desc); // DPAPI 给的描述串也要释放
    }
    out.assign(reinterpret_cast<const char*>(dec.pbData), dec.cbData);
    SecureZeroMemory(dec.pbData, dec.cbData); // 明文 token 不留在这块堆内存里
    LocalFree(dec.pbData);
    return true;
}

// 坏文件统一出口:删掉 + 记一行**不含秘密**的日志(只写原因,不写内容)。
void dropCorruptFile(const char* reason)
{
    removeQuietly(accountFilePath());
    removeQuietly(tempFilePath());
    try {
        // 只写原因,不写文件内容(那里面即使解不开也可能是用户数据)。
        CCGSLLogger::instance().warning(std::string("cloud: 本地凭据文件已丢弃(") + reason + ")");
    } catch (...) {
        // 日志失败不影响"返回空 + 文件已删"这个契约;本函数在 catch 块里被调用,
        // 绝不能有异常从这里逃出去。
    }
}

} // namespace

AccountState loadAccount()
{
    AccountState st;
    try {
        std::string raw;
        if (!readFileEx(accountFilePath(), raw)) {
            return st; // 没有文件 = 未登录(正常路径,不是错误)
        }
        if (raw.size() < kHeaderBytes) {
            dropCorruptFile("文件太短,连头都不完整");
            return st;
        }
        if (readU32(raw.data()) != kFormatVersion) {
            dropCorruptFile("格式版本不支持");
            return st;
        }
        const uint32_t blobBytes = readU32(raw.data() + 4);
        if (raw.size() != kHeaderBytes + static_cast<size_t>(blobBytes)) {
            dropCorruptFile("长度与实际不符");
            return st;
        }
        std::string plain;
        if (!dpapiUnprotect(raw.substr(kHeaderBytes), plain)) {
            dropCorruptFile("密文解不开(被改过或换了用户/机器)");
            return st;
        }
        const json j = json::parse(plain, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            dropCorruptFile("解密后的内容不是 JSON 对象");
            return st;
        }
        st.token = jget(j, "token", std::string());
        st.userId = jget(j, "userId", std::string());
        st.phoneMasked = jget(j, "phoneMasked", std::string());
        st.expiresAtMs = jget(j, "expiresAtMs", static_cast<long long>(0));
        if (st.token.empty()) {
            dropCorruptFile("密文里没有 token");
            return AccountState{};
        }
        return st;
    } catch (const winrt::hresult_error&) {
        // 本函数不碰 WinRT,但不留任何"万一"的逃生口:自测/UI 都假定它不抛。
        dropCorruptFile("读取异常");
        return AccountState{};
    } catch (const std::exception&) {
        dropCorruptFile("读取异常");
        return AccountState{};
    } catch (...) {
        dropCorruptFile("读取未知异常");
        return AccountState{};
    }
}

bool saveAccount(const AccountState& state)
{
    try {
        if (state.token.empty()) {
            return false; // 空 token 落盘等于"假装登录",不如让调用方知道没存成
        }
        const json j = {
            { "token", state.token },
            { "userId", state.userId },
            { "phoneMasked", state.phoneMasked },
            { "expiresAtMs", state.expiresAtMs },
        };
        std::string blob;
        if (!dpapiProtect(j.dump(), blob)) {
            CCGSLLogger::instance().warning("cloud: 凭据加密失败(CryptProtectData)");
            return false;
        }
        std::string bytes;
        bytes.reserve(kHeaderBytes + blob.size());
        appendU32(bytes, kFormatVersion);
        appendU32(bytes, static_cast<uint32_t>(blob.size()));
        bytes += blob;
        const bool ok = writeRawAtomic(bytes);
        if (!ok) {
            CCGSLLogger::instance().warning("cloud: 凭据写盘失败");
        }
        return ok;
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

bool clearAccount()
{
    removeQuietly(tempFilePath()); // 半成品一起清:下次 save 不会被它干扰
    removeQuietly(accountFilePath());
    std::error_code ec;
    return !std::filesystem::exists(std::filesystem::path(utf8ToWide(accountFilePath())), ec);
}

bool isLoggedIn()
{
    const AccountState st = loadAccount();
    if (st.token.empty()) {
        return false;
    }
    if (st.expiresAtMs <= 0) {
        return true; // 到期时间未知:本地持有凭据就算登录(服务端 401 时再走刷新)
    }
    const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();
    return st.expiresAtMs > nowMs;
}

} // namespace cloud
} // namespace ccgsl
