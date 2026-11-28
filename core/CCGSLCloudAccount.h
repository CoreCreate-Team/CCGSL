/*
 * CCGSL - CoreCreateGameServerLauncher
 * 云存档:Token 安全落盘(DPAPI 密文,签名见 SPEC 第 11 节,不得改)。
 *
 *     struct AccountState { std::string token, userId, phoneMasked; long long expiresAtMs=0; };
 *     AccountState loadAccount();
 *     bool saveAccount(const AccountState&);
 *     bool clearAccount();
 *     bool isLoggedIn();
 *
 * 落盘位置:dataPath("CCGSL/cloud_account.bin")(解压版=exe 目录;MSIX=%LOCALAPPDATA%\CCGSL)。
 * 落盘内容:**只有密文**。整个 AccountState(含 token)先序列化成 JSON,再经
 * CryptProtectData 加密;文件 = 8 字节魔数 + 版本/长度头 + DPAPI blob。
 * 明文 token 在磁盘上不存在(自测 --dev-cloudauth 用例 D 直接读文件断言)。
 *
 * 安全边界与"不暴露"规则(SPEC 第 7 节):
 *   - DPAPI 用当前用户凭据加密(CRYPTPROTECT_UI_FORBIDDEN,无交互弹窗);
 *     拿到文件的人换个用户/换台机器都解不开 —— 这正是我们要的"不暴露"。
 *   - 文件被改坏/不是我们写的/解不开 ⇒ loadAccount() 返回**空**(不崩,不抛),
 *     并把坏文件删掉(留着它只会让每次启动都失败一次)。
 *   - clearAccount() 登出即删(logout() 里无条件调用,见 CCGSLAuthClient.cpp)。
 *
 * 路径铁律:一律 UTF-8 std::string + dataPath()/utf8ToWide(),**禁止 path::string()**。
 */
#pragma once

#include <string>

namespace ccgsl {
namespace cloud {

struct AccountState {
    std::string token;
    std::string userId;
    std::string phoneMasked;
    long long expiresAtMs = 0;
};

// 读不出/解不开/被改过 ⇒ 返回空结构并清掉坏文件(永不抛异常)。
AccountState loadAccount();

// 原子写(临时文件 + 改名);失败返回 false。
bool saveAccount(const AccountState& state);

// 删掉本地密文(不存在也算成功 —— 幂等)。
bool clearAccount();

// 本地是否持有凭据:token 非空,且到期时间未知(0)或尚未到期。
bool isLoggedIn();

} // namespace cloud
} // namespace ccgsl
