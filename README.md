# CCGSL for Windows

CCGSL（CoreCreateGameServerLauncher）是 Windows 游戏服务器管理工具，提供核心与 Java 下载、创建与导入、模组/插件管理、控制台、备份和 AI 助手。公开源码位于 [GitHub 主仓](https://github.com/CoreCreate-Team/CCGSL) 和 [Gitee 镜像](https://gitee.com/shanghai-xinchuang-and-network/ccgsl)；安装器与 ZIP 请到 [Gitee 发行版](https://gitee.com/shanghai-xinchuang-and-network/ccgsl/releases)下载。日常开发以 GitHub 为主，软件内更新仍从 Gitee 获取。

当前源码版本：**1.0.0.360 Preview**。普通用户可先阅读“安装与使用”，开发者可直接阅读“代码结构与开发”。

## 安装与使用

### 运行要求

- Windows 10 / 11，x64。工程声明的最低系统版本为 Windows 10 1809（10.0.17763）。
- 为游戏服务器预留足够的内存与磁盘；需求取决于核心、模组、地图、游戏和同时运行的服务器数量。
- 下载核心、Java、模组、Steam 文件以及使用云存档、在线 AI 时需要网络连接。
- Java 版 Minecraft 需要与核心匹配的 Java；可在软件内下载安装，无须先为所有服务器配置同一套 Java。
- 不同 Steam 游戏可能另需运行库、正版授权或本人登录；请以该游戏的要求为准。

### 选择安装器或 ZIP

| 方式 | 使用方法 | 适合场景 |
| --- | --- | --- |
| 安装器 | 下载 `CCGSL-1.0.0.360-x64-setup.exe`，按向导安装，再启动 CCGSL。 | 希望通过安装向导管理程序。 |
| ZIP | 下载 `CCGSL-1.0.0.360-x64.zip`，完整解压到可写目录，运行 `CCGSL.exe`。 | 自行选择程序目录、便于整体备份与迁移。 |

ZIP 中的 DLL、PRI、XBF、语言资源和子目录都是程序的一部分，请一起保留。不要在压缩包内直接运行，也不要只复制 `CCGSL.exe`。

升级或卸载前，先正常停止服务器并备份重要数据。卸载向导若询问是否删除用户数据，请根据自己的需要选择。

侧边导航栏底部的“芯创云”按钮会在默认浏览器打开 [www.coreyun.net](https://www.coreyun.net)，并保留软件当前页面。

### 第一次创建服务器

1. 打开“新建”，选择适合的游戏/核心和版本；已有服务端可使用导入模式。
2. 选择或安装匹配的 Java，填写服务器名称，设置目录与内存。
3. 检查配置后创建服务器，在“管理”中打开对应服务器窗口。
4. 首次启动 Minecraft 时，由你本人阅读并确认 EULA。
5. 查看控制台是否完成启动；结束使用时先通过服务器的停止操作正常停服。

软件提供新手、进阶、导入等创建入口，也支持整合包转换和基岩版相关配置。导入已有文件夹主要登记其位置与启动设置，不应把“导入”当成一份额外的数据备份。

### 核心与 Java

“下载 → 核心下载”提供核心版本浏览、下载队列和下载记录；创云镜像地址为 [www.coremirrors.com](https://www.coremirrors.com)。部分下载也可使用界面提供的其他来源或自定义链接。

“下载 → Java 下载”提供 Adoptium Temurin 与 Microsoft OpenJDK。安装后返回服务器配置，选择适合该核心的 Java。核心版本、加载器版本和 Java 主版本需要相互兼容，不能仅凭“电脑已经装了 Java”判断环境完整。

### 模组与插件

1. 打开“下载 → 模组/插件”，搜索 Modrinth、CurseForge 或 Hangar 上的资源。点卡片上的“模组详情”或“插件详情”可在浏览器中打开发布页。旁边的下拉菜单可打开已关联的 MC 百科条目，或按名称搜索。
2. 将想安装的资源逐个“加入队列”。可以继续翻页、搜索或切换平台。打开“安装队列”，选择要安装到的服务器。默认按服务器的游戏版本和加载器匹配文件，也可以为单项点“选版本”。
3. 点“开始安装”。CCGSL 检查目标服务器已有的文件，按发布平台声明的依赖关系补齐必需前置。共享的前置只安装一份。遇到版本冲突会提示原因并保留队列，处理好后可重试。
4. 安装完成后，按资源要求重启服务器，到控制台确认加载结果。CurseForge 官方接口需要可用的 API 配置，作者也可能限制第三方下载。

### 管理、监控与计划任务

“管理”集中显示已登记服务器。服务器窗口提供概览、文件、终端、计划任务、AI 分析和设置；“监控”用于集中查看控制台与资源占用，“任务中心”汇总下载、安装、部署等任务进度。

关闭主窗口时可选择退出或最小化到系统托盘。最小化到托盘后软件继续运行；退出软件会影响它托管的服务器，因此应先正常停服。托盘图标可用于恢复窗口。

### Steam 游戏服务器

在“Steam 游戏”中选择游戏，按页面填写名称、目录、分支及游戏参数后部署。SteamCMD 类型先安装 SteamCMD；部分资源采用直链下载，不经过 SteamCMD。

游戏库还提供自定义 AppID 等入口。列表中出现某款游戏，只表示有对应部署配置，不代表当前电脑已经具备其全部运行条件。

匿名下载取决于游戏/AppID 的授权策略。需要账号时，请本人在 SteamCMD 的相应流程完成登录和 SteamGuard；不支持匿名的项目不能通过反复匿名下载解决。部署完成后仍要检查启动命令、运行库与实际开服日志。

### 云存档：上传与恢复

云存档使用 CCGSL 通行证。登录时软件打开系统浏览器，完成后回到正在运行的 CCGSL；回调地址为本机临时监听，超时或软件已退出时应重新从软件发起登录。

手动上传先选择方式：

| 上传方式 | 备份内容与用途 |
| --- | --- |
| 智能上传 | 面向支持的 Minecraft Java 环境，保存世界、模组、插件与必要配置，并记录环境信息；恢复时补齐核心和 Java。 |
| 全量上传 | 同时包含规则允许的核心和依赖文件，适合需要保留较完整服务器文件的情况。 |
| 自定义 | 按服务器实际目录选择要备份的内容，保存选择后上传。 |

全量与自定义也会应用程序的排除、路径和凭据处理规则，不等于把磁盘中的所有文件原样上传。上传前请核对选中内容、可用空间和账户配额。

智能备份中的 `CCGSL-CLOUD-INIT.json` 记录核心类型、Minecraft/核心版本、来源信息、Java 和可恢复的启动配置。它是环境重建清单，不是任意脚本执行入口。

恢复时先核对备份与目标服务器，再选择：

- **智能恢复**：依据有效清单获取原核心，准备兼容 Java，并配置启动方式。
- **手动配置**：先恢复数据，再由你选择核心、Java 和启动设置。
- **取消**：返回检查，不开始此次恢复。

缺少有效清单、不支持的环境或原版本无法获取时，需要手动配置。智能恢复依赖镜像和上游资源可用，不保证任意历史版本都能重建；恢复完成也不代表已经自动开服。

恢复可能覆盖目标中的同名文件。重要世界应另外备份；“立即删除文件”用于删除选中的云端备份，操作前请确认对象。

### AI：官方服务与自有服务商

“AI 开服”支持自然语言沟通、方案确认与工具执行；服务器窗口中的 AI 页面用于分析服务器问题和日志。首次使用官方 AI 时，请阅读应用内条款并自行决定是否接受。

官方服务由账户服务下发凭据与额度状态；未登录时是否提供共享额度、登录后的可用额度和刷新规则，以服务端及界面当时显示为准。

自有服务商在“设置 → AI 服务器助手”中配置 OpenAI 兼容接口地址、模型名和 API Key，再使用“测试连接”。服务商的兼容程度、模型工具调用能力、额度和网络状况都会影响结果。

AI 方案涉及下载、改配置或启动服务器时，应先检查方案与目标。反馈问题时可提供脱敏报错和日志，不要公开 API Key、通行证令牌、登录回调中的一次性授权码或配置文件原文。

### 本地 MCP

“设置 → MCP 服务”用于控制本地 HTTP 服务，默认地址形态为 `http://127.0.0.1:8700/mcp`，端口可配置；修改开关或端口后重启软件。

需要 stdio 的 MCP 客户端可启动：

```text
CCGSL.exe --mcp-stdio
```

该模式不创建主窗口，通过标准输入/输出交换逐行 JSON-RPC，关闭标准输入后结束会话。MCP 提供核心、Java、服务器、模组/插件、Steam 等本机管理工具，请只向自己信任的客户端配置访问。

### 数据位置与备份

安装器/ZIP 使用的无包身份程序，以 `CCGSL.exe` 所在目录作为数据根。若自行构建 MSIX，数据根改为当前用户的应用数据位置。具体路径由 [CCGSLFileUtils.cpp](core/CCGSLFileUtils.cpp) 统一解析。

| 相对数据根的位置 | 内容 |
| --- | --- |
| `CCGSL/CCGSL_Config.json` | 软件设置；可能包含自有服务商等本地配置。 |
| `CCGSL/CCGSL_ServerList.json` | 已登记服务器列表。 |
| `serverconfig/<服务器名>/` | 每台服务器的管理配置。 |
| `Servers/` 或设置的开服目录 | 游戏文件、世界、模组与插件；导入目录也可能位于应用外部。 |
| `CCGSL/Downloads/`、`CCGSL/Logs/` | 下载记录、缓存与诊断日志。 |
| `CCGSL/cloud_backups.json` | 云备份历史与自动备份状态。 |

迁移前正常停服并退出 CCGSL，备份应用状态、`serverconfig/` 和每台服务器的真实目录。若服务器位于自定义/外部目录，单独复制应用文件夹并不包含那些世界文件。

通行证与官方 AI 凭据由 Windows DPAPI 保护，直接复制凭据文件不能保证跨用户或跨机器可用；迁移后可重新登录。不要把整个个人数据目录提交到源码仓库或作为问题附件公开上传。

### 更新与 Preview 边界

软件内“设置 → 关于 → 检查更新”仍读取 [Gitee 发行版](https://gitee.com/shanghai-xinchuang-and-network/ccgsl/releases)。也可手动下载完整安装器或 ZIP。更新前停止服务器并正常退出，不要混用不同版本的 EXE、运行时和资源文件。

更新器区分程序文件与受保护数据目录，并检查三个 CCGSL 可执行文件的发布者签名。该检查不等于对 ZIP 内全部 DLL、PRI、XBF 的完整签名清单验证，实际实现见 [UpdateTrust.h](updater/UpdateTrust.h)。

当前为 Preview：第三方下载源、云服务、AI、Steam 授权及游戏运行环境可能影响功能；旧备份也可能需要手动补齐环境。本文描述现有能力与使用方式，不声明所有游戏、核心、历史版本或异常组合已全部验收。

## 代码结构与开发

### 技术与执行链路

客户端使用 **C++20、C++/WinRT、WinUI 3/XAML**，通过 Windows 原生 API 管理子进程、终端、文件和网络。它是桌面客户端；账户站、云存档后端和镜像服务由独立服务提供，不在本仓库中部署。

```text
App / MainWindow / 页面
        ↓ 用户操作与界面状态
ui/AppBus、AppEvents、AppTasks
        ↓ 后台任务、回调与事件
core/ 下载、开服、云存档、AI、Steam 等服务
        ↓
Windows API / 本机目录 / 外部服务
```

页面主要负责控件与交互；业务服务位于 `core/`。后台回调通过应用总线回到 UI，避免在工作线程直接操作 XAML 控件。服务器子窗口携带各自的上下文，避免把当前选中的服务器误当成所有窗口的操作目标。

### 启动、窗口和资源入口

| 文件 | 职责 |
| --- | --- |
| [App.xaml.cpp](App.xaml.cpp)、[AppInit.cpp](AppInit.cpp) | 应用启动、核心服务初始化、窗口创建与桥接。 |
| [AppCommandLine.cpp](AppCommandLine.cpp) | 独立的 MCP stdio 启动入口。 |
| [AppCrashDetail.cpp](AppCrashDetail.cpp)、[CCGSLCrashReporter.cpp](core/CCGSLCrashReporter.cpp) | 异常处理、崩溃报告和 UI 停顿诊断。 |
| [MainWindow.xaml](MainWindow.xaml)、[MainWindow.xaml.cpp](MainWindow.xaml.cpp) | 主窗口布局、导航容器和界面初始化。 |
| [MainWindowNavigation.cpp](MainWindowNavigation.cpp)、[MainWindowClose.cpp](MainWindowClose.cpp)、[MainWindowTray.cpp](MainWindowTray.cpp) | 页面切换、关闭策略、系统托盘与窗口恢复。 |
| [MainWindowTour.cpp](MainWindowTour.cpp)、[MainWindowBadge.cpp](MainWindowBadge.cpp)、[MainWindowChangelog.cpp](MainWindowChangelog.cpp) | 首次引导、任务徽标和更新说明展示。 |
| [CCGSL.rc](CCGSL.rc)、[CCGSLVersionGenerated.h](core/CCGSLVersionGenerated.h)、[app.manifest](app.manifest) | 版本资源、版本常量和 Windows 兼容/DPI 声明。 |

### `core/` 业务服务地图

以下按职责分组；同名前缀的 `*Phases.cpp`、`*Detail.h` 通常是该模块的阶段实现或共享内部实现。

| 模块与入口 | 代码负责什么 |
| --- | --- |
| [CCGSLFileUtils](core/CCGSLFileUtils.h)、[CCGSLServerPaths](core/CCGSLServerPaths.h) | 数据根、文件读写、路径与历史目录迁移。 |
| [CCGSLConfigManager](core/CCGSLConfigManager.h)、[CCGSLConfigDefaults](core/CCGSLConfigDefaults.cpp) | 全局设置的加载、保存与默认值。 |
| [CCGSLServerManager](core/CCGSLServerManager.h)、[CCGSLServerConfigLoad](core/CCGSLServerConfigLoad.h) | 服务器登记、配置读写、导入信息与损坏配置的回退判定。 |
| [CCGSLServerProcess](core/CCGSLServerProcess.h)、[CCGSLChildProcess](core/CCGSLChildProcess.h)、[CCGSLOwnedProcessTree](core/CCGSLOwnedProcessTree.h) | 服务器启动、输出、状态查询、停止与子进程生命周期。 |
| [CCGSLConPty](core/CCGSLConPty.h)、[CCGSLRconClient](core/CCGSLRconClient.h) | 伪终端与 RCON 通信。 |
| [CCGSLResourceMonitor](core/CCGSLResourceMonitor.h)、[CCGSLServerErrorHandler](core/CCGSLServerErrorHandler.h) | 资源占用、错误识别与诊断提示。 |
| [CCGSLScheduler](core/CCGSLScheduler.h)、[CCGSLCron](core/CCGSLCron.h) | 服务器计划任务、Cron 时间匹配与输出触发。 |
| [CCGSLCoreCatalog](core/CCGSLCoreCatalog.h)、[CCGSLCoreProfile](core/CCGSLCoreProfile.h)、[CCGSLCoreRules](core/CCGSLCoreRules.h) | 核心目录、类型识别、能力与版本兼容规则。 |
| [CCGSLDownloadApi](core/CCGSLDownloadApi.h)、[CCGSLCoreMirrors](core/CCGSLCoreMirrors.h) | 创云镜像/FastMirror 等下载源与镜像地址。 |
| [CCGSLDownloadTask](core/CCGSLDownloadTask.h)、[CCGSLDownloadEntries](core/CCGSLDownloadEntries.h) | 下载任务、队列执行阶段和本地下载登记。 |
| [CCGSLJavaDetector](core/CCGSLJavaDetector.h)、[CCGSLJavaInstallPolicy](core/CCGSLJavaInstallPolicy.h)、[CCGSLJavaRegistration](core/CCGSLJavaRegistration.h) | Java 探测、安装互斥、目标校验与登记。 |
| [CCGSLForgeInstaller](core/CCGSLForgeInstaller.h)、[CCGSLFabricInstaller](core/CCGSLFabricInstaller.h)、[CCGSLQuiltDistribution](core/CCGSLQuiltDistribution.h) | 加载器下载、安装及其版本分发处理。 |
| [CCGSLFolderImport](core/CCGSLFolderImport.h)、[CCGSLModpackConverter](core/CCGSLModpackConverter.h)、[CCGSLBedrock](core/CCGSLBedrock.h) | 既有目录识别、整合包转换与基岩版服务端处理。 |
| [CCGSLModInfo](core/CCGSLModInfo.h)、[CCGSLIconCache](core/CCGSLIconCache.h)、[CCGSLIconDecode](core/CCGSLIconDecode.h) | 模组信息、图标缓存与受限 WebP 静态图标解码。 |
| [CCGSLSteamEgg](core/CCGSLSteamEgg.h)、[CCGSLAssetRepo](core/CCGSLAssetRepo.h)、[CCGSLSteamServerRegistry](core/CCGSLSteamServerRegistry.h) | 游戏部署配置解析、远端资源目录与服务器登记。 |
| [CCGSLSteamService](core/CCGSLSteamService.h) 及 `Install/Deploy/Direct/Status` 实现 | SteamCMD 安装、自更新、游戏部署、直链处理和状态回调。 |
| [CCGSLBrowserLogin](core/CCGSLBrowserLogin.h)、[CCGSLLoopbackAuth](core/CCGSLLoopbackAuth.h)、[CCGSLAuthClient](core/CCGSLAuthClient.h) | 浏览器 PKCE 登录、本机回调、令牌兑换与账户 API。 |
| [CCGSLCloudAccount](core/CCGSLCloudAccount.h)、[CCGSLCloudConfig](core/CCGSLCloudConfig.h) | 通行证凭据存取、账户/传输域解析与旧地址迁移。 |
| [CCGSLBackupFilter](core/CCGSLBackupFilter.h)、[CCGSLBackupTree](core/CCGSLBackupTree.h)、[CCGSLConfigWhitelist](core/CCGSLConfigWhitelist.h) | 内容选择、排除与凭据处理、目录勾选树及配置备份白名单。 |
| [CCGSLCloudBackup](core/CCGSLCloudBackup.h)、[CCGSLCloudParts](core/CCGSLCloudParts.h)、[CCGSLBackupManifest](core/CCGSLBackupManifest.h) | 收集、打包、分卷、临时空间规划与包内内容清单。 |
| [CCGSLCloudUpload](core/CCGSLCloudUpload.h)、[CCGSLCloudBackupStore](core/CCGSLCloudBackupStore.h)、[CCGSLCloudScheduler](core/CCGSLCloudScheduler.h) | 分片传输、续传、远端记录、本地历史与自动备份。 |
| [CCGSLRestoreFlow](core/CCGSLRestoreFlow.h)、[CCGSLCloudInit](core/CCGSLCloudInit.h)、[CCGSLCloudProvision](core/CCGSLCloudProvision.h) | 恢复状态、环境清单校验和核心/Java/启动环境补齐。 |
| [CCGSLAiAccount](core/CCGSLAiAccount.h)、[CCGSLAiClient](core/CCGSLAiClient.h)、[CCGSLAiTransport](core/CCGSLAiTransport.h) | 官方 AI 凭据、连接测试、接口与响应处理。 |
| [CCGSLLocalAgent](core/CCGSLLocalAgent.h)、[CCGSLAiSession](core/CCGSLAiSession.h)、[CCGSLAiTaskStore](core/CCGSLAiTaskStore.h) | 对话与工具循环、会话、AI 任务记录。 |
| [CCGSLSkills](core/CCGSLSkills.h)、[CCGSLMcSearch](core/CCGSLMcSearch.h) | 按需读取内置技能、检索 Minecraft 相关资料。 |
| [CCGSLMcpServer](core/CCGSLMcpServer.h)、[CCGSLMcpServerTransports](core/CCGSLMcpServerTransports.cpp)、[CCGSLMcpHttpGuard](core/CCGSLMcpHttpGuard.h) | MCP 协议、HTTP/stdio、工具分发和本机 HTTP 请求准入。 |
| [CCGSLHttpPolicy](core/CCGSLHttpPolicy.h)、[CCGSLSyncHttp](core/CCGSLSyncHttp.h)、[CCGSLThreadApartment](core/CCGSLThreadApartment.h) | 请求归属、同步 HTTP 和工作线程公寓初始化。 |
| [CCGSLUpdateService](core/CCGSLUpdateService.h)、[CCGSLUpdateSources](core/CCGSLUpdateSources.h)、[CCGSLChangelog](core/CCGSLChangelog.h) | 发行版解析、更新下载/暂存与更新说明。 |
| [CCGSLI18n](core/CCGSLI18n.h)、[CCGSLEncoding](core/CCGSLEncoding.h)、[CCGSLLogger](core/CCGSLLogger.h) | 文案翻译、字符编码与日志。 |

### `ui/` 交互与页面地图

[PageRegistry.cpp](ui/PageRegistry.cpp) 集中登记主页面和服务器子页面；[ServerWindow.xaml.cpp](ui/ServerWindow.xaml.cpp) 管理服务器窗口，[ServerDetailContext.h](ui/ServerDetailContext.h) 绑定其目标。

| 页面入口 | 职责 |
| --- | --- |
| [HomePage](ui/Pages/HomePage.xaml.cpp)、[AiServerPage](ui/Pages/AiServerPage.xaml.cpp) | 首页快捷入口、AI 对话与开服方案交互。 |
| [ConfigurePage](ui/Pages/ConfigurePage.xaml.cpp) | 新建、进阶配置、目录导入、整合包转换与基岩版创建；具体流程拆分在同名前缀实现文件中。 |
| [ServerManagerPage](ui/Pages/ServerManagerPage.xaml.cpp) | 服务器卡片、选择和管理入口。 |
| [DownloadPage](ui/Pages/DownloadPage.xaml.cpp)、[JavaPage](ui/Pages/JavaPage.xaml.cpp) | 核心下载源、版本/队列/记录，以及 Java 下载与安装。 |
| [ModPage](ui/Pages/ModPage.xaml.cpp) | 资源搜索、版本检测、卡片展示和模组/插件安装交互。 |
| [SteamPage](ui/Pages/SteamPage.xaml.cpp) | 游戏列表、部署参数、SteamCMD 安装及部署结果展示。 |
| [ConsoleCenterPage](ui/Pages/ConsoleCenterPage.xaml.cpp)、[TaskCenterPage](ui/Pages/TaskCenterPage.xaml.cpp) | 集中监控与任务状态。 |
| [CloudSavePage](ui/Pages/CloudSavePage.xaml.cpp)、[CloudUploadModeDialog](ui/Pages/CloudUploadModeDialog.h)、[CloudRestoreConfirmDialog](ui/Pages/CloudRestoreConfirmDialog.h) | 云端列表、上传方式选择、目标确认与恢复交互。 |
| [SettingsPage](ui/Pages/SettingsPage.xaml.cpp) | 下载、终端、Steam、MCP、AI、外观语言、更新等全局设置。 |
| [ServerOverviewPage](ui/Pages/ServerOverviewPage.xaml.cpp)、[ServerSettingsPage](ui/Pages/ServerSettingsPage.xaml.cpp) | 单服运行概览、备份和启动/服务端设置。 |
| [ServerFilesPage](ui/Pages/ServerFilesPage.xaml.cpp)、[ServerCommandPage](ui/Pages/ServerCommandPage.xaml.cpp) | 文件编辑、终端输出与命令输入。 |
| [ServerSchedulerPage](ui/Pages/ServerSchedulerPage.xaml.cpp)、[ServerAiPage](ui/Pages/ServerAiPage.xaml.cpp) | 单服计划任务与 AI 分析入口。 |

通用交互由 [AppBus](ui/AppBus.h)、[AppEvents](ui/AppEvents.h)、[AppTasks](ui/AppTasks.h) 连接；[ActionGuard](ui/ActionGuard.h) 处理 UI 动作异常，[AiTaskRunner](ui/AiTaskRunner.h) 执行用户确认的方案/操作卡，[AiTerms](ui/AiTerms.cpp) 提供官方 AI 条款。

卡片、对话框、主题、图标和 Markdown 渲染分别集中在 [CardUtils](ui/CardUtils.h)、[DialogUtils](ui/DialogUtils.h)、[ThemeBrush](ui/ThemeBrush.h)、[IconUtils](ui/IconUtils.h)、[MdRenderer](ui/MdRenderer.h)，避免各页面复制一套基础控件逻辑。

### 更新器的两个组件

| 文件/工程 | 职责 |
| --- | --- |
| [CCGSLUpdater.vcxproj](updater/CCGSLUpdater.vcxproj)、[UpdaterApp.xaml.cpp](updater/UpdaterApp.xaml.cpp) | 更新协调与进度窗口，等待主程序退出并衔接更新执行体。 |
| [CCGSLApply.vcxproj](updater/apply/CCGSLApply.vcxproj)、[ApplyCore.cpp](updater/apply/ApplyCore.cpp) | 从新包暂存目录执行文件替换、校验与重启，减少安装目录运行时被自身占用的问题。 |
| [UpdateProtectedPaths.h](updater/UpdateProtectedPaths.h)、[UpdateExitCodes.h](updater/UpdateExitCodes.h) | 两组件共用的数据保护目录与退出码定义。 |
| [UpdateTrust.h](updater/UpdateTrust.h) | Windows 发布者签名验证；只覆盖三个自有 EXE，使用本地证书存储/缓存，不声称取得最新在线吊销状态。 |

不要把更新器当成普通入口单独双击，也不要用旧 helper 配新主程序。修改共享更新规则后，应重新构建相关工程并核对完整发行载荷。

### 构建依赖与工程文件

需要提供 **MSVC v145** 的 Visual Studio C++ 桌面构建工具、Windows SDK **10.0.26100.0**、NuGet/MSBuild 与相应 Windows 桌面组件。三个工程均使用 C++20、x64；包版本以各 `.vcxproj` 的 `PackageReference` 为准，目前包括：

- `Microsoft.Windows.CppWinRT`：`2.0.250303.1`。
- `Microsoft.WindowsAppSDK`：`2.4.0`，工程采用 self-contained Windows App SDK。

[CCGSL.vcxproj](CCGSL.vcxproj) 构建主程序；[updater/CCGSLUpdater.vcxproj](updater/CCGSLUpdater.vcxproj) 与 [updater/apply/CCGSLApply.vcxproj](updater/apply/CCGSLApply.vcxproj) 分别构建 helper。本仓库直接提供这些项目文件，无需依赖额外的解决方案文件。

[CCGSL.XamlNative.targets](CCGSL.XamlNative.targets) 补齐原生 XAML 的编译次序、生成源文件和 WinMD 引用处理。`GeneratedFilesDir`、`XamlGeneratedOutputPath`、`IntDir` 与 NuGet 的 `MSBuildProjectExtensionsPath` 必须保持项目间隔离，不能把三个项目的生成文件都写进同一个输出目录。

在仓库根目录打开 x64 Developer PowerShell，下面的命令将构建产物放入本地 `build/`，不会签名或发布。首次恢复 NuGet 包需要可用的包源或完整本地缓存。

```powershell
$buildRoot = Join-Path $PWD.Path 'build'
$common = @('/restore', '/t:Build', '/p:Configuration=Release', '/p:Platform=x64',
            '/p:BuildMsix=false', '/p:AppxPackageSigningEnabled=false', '/nr:false')
function Get-BuildPaths([string]$name) {
    @("/p:OutDir=$buildRoot/$name/",
      "/p:BaseIntermediateOutputPath=$buildRoot/obj/$name/",
      "/p:IntDir=$buildRoot/obj/$name/Release/",
      "/p:IntermediateOutputPath=$buildRoot/obj/$name/Release/",
      "/p:GeneratedFilesDir=$buildRoot/generated/$name/",
      "/p:XamlGeneratedOutputPath=$buildRoot/xaml/$name/",
      "/p:MSBuildProjectExtensionsPath=$buildRoot/nuget/$name/")
}

$mainPaths = Get-BuildPaths 'main'
msbuild .\CCGSL.vcxproj @common @mainPaths
if ($LASTEXITCODE) { throw '主程序构建失败，请查看构建输出' }

$updaterPaths = Get-BuildPaths 'updater'
msbuild .\updater\CCGSLUpdater.vcxproj @common @updaterPaths
if ($LASTEXITCODE) { throw '更新器构建失败，请查看构建输出' }

$applyPaths = Get-BuildPaths 'apply'
msbuild .\updater\apply\CCGSLApply.vcxproj @common @applyPaths
if ($LASTEXITCODE) { throw '更新执行体构建失败，请查看构建输出' }
```

上述示例产出三个独立目录，不是最终发行包。运行主程序需要配套运行时、PRI/XBF、图标、技能和许可等资源；制作发行包时需合并各项目必要载荷，检查重复资源的归属，并按正式发布流程签名和验证。未签名开发构建不能冒充正式签名发行版，也可能被应用的更新信任检查拒绝。

### 本地可选配置与仓库边界

[CCGSLCurseForgeKey.cpp](core/CCGSLCurseForgeKey.cpp) 可读取本地 `core/CCGSLCurseForgeKey.local.h`，用于构建时提供 CurseForge 相关配置；用户设置中的配置具有相应优先级。[CCGSLCloudConfig.cpp](core/CCGSLCloudConfig.cpp) 可读取本地 `core/CCGSLCloudConfig.local.h`，为部署提供账户/传输端点和 AppKey，未提供地址时使用官方常量。

这些头文件是可选的本机构建输入，不应提交真实值。缺少配置时，对应在线能力可能不可用；不要为让构建通过而把个人或生产凭据写回公开源码。通行证令牌、AI Key、签名私钥和个人 NuGet 配置也不属于仓库内容。

仓库保留产品源码、必要资源、构建项目与许可证。测试脚本、QA 环境、个人 IDE/环境配置、下载缓存、运行数据、签名材料和编译产物由本地工作区或发布流程管理，不随源码提交；规则见 [.gitignore](.gitignore)。

### 第三方、资源与许可证

| 目录/文件 | 职责 |
| --- | --- |
| [third-party/nlohmann](third-party/nlohmann/) | JSON 处理的单头库。 |
| [third-party/zlib](third-party/zlib/) | 压缩相关基础实现。 |
| [third-party/libwebp](third-party/libwebp/) | WebP 解码实现；来源信息见 [SOURCE.json](third-party/libwebp/SOURCE.json)，许可见其 `COPYING`、`PATENTS`、`NOTICES`。 |
| [assets/CoreLogos](assets/CoreLogos/) | 程序与核心图标；主项目在构建后复制到输出资源目录。 |
| [skills](skills/) | AI 按需读取的技能正文和参考资料；其中带有 testing、CI 等名称的技能也是产品运行数据。 |
| [LICENSE](LICENSE) | 本项目仓库所附 GNU GPL v3 许可证文本；第三方代码与资源同时遵循各自许可。 |

修改代码时，优先沿现有服务边界接入，使用统一的数据路径、进程生命周期和 UI 派发入口。涉及下载来源、云存档格式、启动命令或更新保护规则的变更，应同时核对调用方与兼容行为；实际发布情况和验证范围以对应发行说明为准。
