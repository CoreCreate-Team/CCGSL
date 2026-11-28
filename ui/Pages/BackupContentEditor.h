#pragma once

// 「按该服务器真实目录自定义备份内容」弹窗的**唯一实现**入口(SPEC P7)。
//
// 为什么是一个自由函数而不是某个页面的成员:
//   用户的话是「每台服务器都可以自定义要备份的内容(**在备份前可以选择/或者在设置
//   自动备份前选择**)」⇒ 有**两个入口**:
//     ① 云存档页的服务器卡片(备份动作之前):ui/Pages/CloudSavePageServerCards.cpp
//     ② 设置页「云存档」分节的「参与服务器」列表(自动备份之前):ui/Pages/SettingsPageBuildMisc.cpp
//   两个入口必须**编辑同一份** `extra_data.backup_content`(单一真相源:不新开
//   "手动一份/自动一份"),所以编辑器只能有一份实现 —— 两个入口都调这里。
//
// 单一真相源是怎么保证的(不是靠约定,是靠调用链):
//   本函数内部**只**走 P2 的适配层:
//     读:resolveBackupSelectionForServer()(§B8.6 的权威排序 + 一次性迁移)
//     写:saveBackupContentForServer()(读 → 改 → 写,只碰 backup_content)
//   两个入口都不自己拼 json、不自己判"改没改"。改完的落盘位置只有一个,下一次解析
//   (页面重建 / 自动备份调度 / 概览页上传)读到的就是用户那一份。
//
// 包含方式:自带 include,在**文件作用域**包含(与 ui/Pages/CoreCardChrome.h 同纪律:
// 里面有 `namespace ccgsl::ui`,别放进 XAML TU 的 winrt::CCGSL::implementation 里)。

#include <functional>
#include <string>

#include <winrt/Microsoft.UI.Xaml.h>

#include "core/CCGSLBackupTree.h" // BackupContent / SelectionResolution(P5+P7 纯逻辑层)

namespace ccgsl::ui {

struct BackupEditorHooks {
    // 一句话结果/进度(人话;由调用方决定贴到哪 —— 卡片页贴状态行,设置页贴分节状态行)。
    std::function<void(const std::wstring&)> status;
    // 用户**保存成功**之后(内容已经落盘)。调用方在这里刷新自己那边的显示。
    std::function<void(const std::string& serverName)> onSaved;
    // 点击保存且内容已可用(包括未改动),供本次自定义上传继续下一台。
    std::function<void(const std::string&, const ccgsl::cloud::BackupContent&)> onAccepted;
    std::function<void()> onCancelled;
};

// 打开编辑器。root 是调用方的 XamlRoot(弹窗挂在哪里);**存活判定由调用方在 hooks
// 里自己做**(页面侧一律 get_weak()/uiAlive() 口径 —— 编辑器不替调用方持有页面)。
// 返回 false = 参数不合法(空服务器名 / 空 XamlRoot)。
//
// 行为要点(每条都有对应判据):
//   · 配置读不出来 / backup_content 形状坏 ⇒ **只读弹窗**(能看不能改,并说出原因);
//   · 用户只是打开看了一眼就点保存 ⇒ **一个字节都不写**(backupContentChanged);
//   · 勾选树由**这台服务器真实存在的目录**构建(不是预制选项),子目录可展开、
//     可勾/取消、可全选/全不选;内置排除项**不可勾选**并给出**规则原文**的原因;
//     "额外包含/额外排除"通道仍然可用(§C-7 的双向判据)。
bool showBackupContentEditor(const winrt::Microsoft::UI::Xaml::XamlRoot& root,
                             const std::string& serverName, const BackupEditorHooks& hooks);

// Same controls with caller-supplied fixture data; never reads/writes server files or uploads.
// Isolated UI tests use onAccepted to inspect the selected model.
bool showBackupContentEditorPreview(const winrt::Microsoft::UI::Xaml::XamlRoot& root,
                                    const std::vector<ccgsl::cloud::TreeInputEntry>& entries,
                                    const ccgsl::cloud::BackupContent& content,
                                    const BackupEditorHooks& hooks);

} // namespace ccgsl::ui
