#pragma once

// 受保护目录清单 —— 更新器(CCGSLUpdater)与更新执行体(CCGSLApply)**唯一来源**。
//
// 为什么抽出来(smell-check B6 / F-631):这份清单原来在两个子工程里各写一遍 ——
//   updater/UpdaterApp.xaml.cpp  isProtectedTop(自己小写化)
//   updater/apply/ApplyCore.cpp  isProtectedTop(要求调用方已小写)
// 两份的值当时恰好一致,但**漏改一份的后果是删用户数据**:更新包误带
// Servers/ 或 serverconfig/ 时,执行体会把用户服务器目录当成"旧版残留"覆盖或清理。
// 所以清单只留一份,两处都引用这里。
//
// 语义与抽取前逐条相同:
//   - 取相对路径的第一段(按 '\' 或 '/' 切 —— 与原来 find_first_of 一致);
//   - 比较前一律小写化(原来是"调用方先小写化"或"函数内部小写化";两个调用点
//     传进来的要么已经是小写、要么由这里小写,所以判定结果逐条不变);
//   - 清单值一字未改:ccgsl / servers / serversconfig / serverconfig / .update。
// 契约上唯一的变化:直接传混合大小写时现在会**更保守**(判为受保护),
// 原来是"按调用方是否小写化"而两处不同。
//
// 注意:改动本清单后必须重新构建三个工程 —— 两个子工程各自把本头文件登记在
// vcxproj 的 ClInclude 里,否则 MSBuild 不会因本头变化而重编对应 TU。

#include <string>

namespace ccgsl_update {

// 受保护的顶层目录名(必须全小写)。加/删条目 = 更新器与执行体同时生效。
inline constexpr const wchar_t* kProtectedTopDirs[] = {
    L"ccgsl",         // 应用数据(配置/日志/备份)
    L"servers",       // 用户服务器目录
    L"serversconfig", // 旧版每服务器配置目录(迁移前)
    L"serverconfig",  // 每服务器配置(唯一权威位置)
    L".update",       // 更新暂存目录(执行体自己就住在这里)
};

// 相对路径的第一段(小写化)。空路径返回空串。
inline std::wstring firstSegmentLower(const std::wstring& rel)
{
    const size_t pos = rel.find_first_of(L"\\/");
    std::wstring first = rel.substr(0, pos);
    for (auto& c : first) {
        if (c >= L'A' && c <= L'Z') {
            c = c - L'A' + L'a';
        }
    }
    return first;
}

// 该相对路径的顶层目录是否受保护(更新与清理都不得触碰)。
inline bool isProtectedTop(const std::wstring& rel)
{
    const std::wstring first = firstSegmentLower(rel);
    for (const wchar_t* name : kProtectedTopDirs) {
        if (first == name) {
            return true;
        }
    }
    return false;
}

} // namespace ccgsl_update
