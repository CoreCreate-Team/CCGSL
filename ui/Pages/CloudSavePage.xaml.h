#pragma once

#include "CloudSavePage.g.h"

#include "core/CCGSLAuthClient.h" // QuotaInfo(配额/回收站占用)
#include "core/CCGSLBackupMsg.h"  // StatusGate / StatusOrigin / 恢复完成文案(P5+P7 追加项)
#include "core/CCGSLBackupTree.h" // BackupContent / BackupSelection / CardState(P5+P7)
#include "core/CCGSLCloudBackup.h"
#include "core/CCGSLCloudBackupStore.h"
#include "core/CCGSLCloudUpload.h"

#include <atomic>
#include <functional>
#include <set>
#include <memory>
#include <string>
#include <vector>

namespace winrt::CCGSL::implementation
{
    // 云存档页(主窗口一级页,导航 Tag "cloud")。
    //
    // 只调用 SPEC 第 11 节的冻结接口(core/CCGSLCloud*),不碰内核实现;所有网络
    // 调用都在 AppBus::runWorker 的后台线程上跑,回调一律经 dispatch + get_weak()
    // 存活闸门回到 UI 线程(见 ui/CardUtils.h:52-140 的口径与 uiAlive())。
    struct CloudSavePage : CloudSavePageT<CloudSavePage>
    {
        CloudSavePage();
        ~CloudSavePage();

        // 界面是否还可用(口径与 DownloadPage::uiAlive 一致:对象还活着且仍在视觉树上)。
        bool uiAlive() const { return !m_disposed.load() && IsLoaded(); }
        // Same-tag navigation reuses this page and only updates the pending UI selection.
        void ApplyPendingUploadTarget();

        void RefreshBackupsButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // P5:重新扫描服务器(目录存在性/每服务器选择/上次备份)—— 走后台线程。
        void RefreshServersButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // C-1(a):8 个开关降级成"预设",一键套用到所选服务器(落 backup_content)。
        void ApplyPresetButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                     winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void RunBackupButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CancelBackupButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                      winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // F1:常驻交接入口的两个按钮(见 CloudSavePage.xaml 的 HandoffPanel)。
        // 「补齐核心文件」= 用户显式触发(把用户带到既有「服务器安装/修复」流程);
        // 「重新扫描」= 补齐之后让判定重新跑一次(核心文件到位 ⇒ 这条自己消失)。
        void HandoffActionButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void HandoffRescanButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                       winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        // 每台服务器一张卡片的视图模型(SPEC §B7.3 建议放页内,不新增跨层公共类型)。
        // 全部字段都是**事实 + 派生结果**:卡片长相由 BuildServerCard 决定,判断不在这里。
        struct ServerCardVM {
            std::string name;
            std::string dir;      // serverDir(name)
            std::string core;     // core_file_name
            bool coreFileExists = false;  // 核心文件在不在盘上(F1:常驻入口的收起判定)
            bool environmentIncomplete = false;
            ccgsl::cloud::CloudInitPlan savedRetryPlan; // Validated protected metadata; never executes during scan.
            std::string type;     // server_type(空 ⇒ 按核心名兜底识别)
            bool running = false;
            bool external = false;
            bool dirMissing = false;
            bool dirReadable = true;
            bool hasBackup = false;
            std::string lastText;      // 已格式化的一行(时间 · 体积 · 状态)
            bool writable = true;      // false ⇒ 只读(配置读不出来/形状坏):不许回写
            // 只读的**来源**:这台服务器的配置读没读出来(卡片徽标「只读:配置读不出来」
            // 与 detail 的人话原因都只由它派生,别处不重算一遍)。
            bool configReadable = true;
            std::string configError;   // 人话原因(空 = 没有异常)
            bool canBackup = true;
            bool canEditContent = true;
            bool migrated = false;     // 从旧 auto.sel 迁移而来(尚未被用户改过)
            bool custom = false;       // 用户按目录自定义过
            // P8(§B12.6 第 3 条 / §B11 判据 9a-9d):改名归属。
            // "这台服务器的备份" = 当前名 ∪ 曾用名;两者都没命中的备份名进
            // unassignedNames(下方独立分组「未归属的备份」,**不许静默消失**)。
            std::vector<std::string> formerNames;      // extra_data.server_names[]
            std::vector<std::string> unassignedNames;  // 未归属的备份的 server 名
            int backupCount = 0;                       // 归属到这台服务器的份数
            std::vector<std::string> badges;   // CardState 的稳定 token
            std::string detail;                // 必须显示的人话原因(空 = 无异常)
            std::string summaryLine;           // 卡片上那行「备份内容概要」
            ccgsl::cloud::BackupContent content;      // 该服务器自己的 backup_content
            ccgsl::cloud::BackupSelection sel;        // 权威选择(含兜底/迁移)
            winrt::Microsoft::UI::Xaml::Controls::CheckBox box{ nullptr };
        };

        // ---- 构建(三段各自可重入:登录态变化后整段重建) ----
        void BuildSections();        void BuildLoginSection();
        void BuildBackupListSection();
        // F-4:列表提示句的单一实现(基线句 + 仅在已知 trashedBytes>0 时追加回收站句)。
        // ApplyQuota() 之后要再调一次:否则首屏渲染时 /me 还没回来,提示里就永远看不到
        // 回收站那半句(实测发现)。
        void RefreshBackupsHint();
        void BuildBackupNowSection();

        // ---- 账号 ----
        // 浏览器登录(SPEC §17.1):应用内**没有任何**发码入口 —— 登录在系统浏览器里
        // 由站点页面完成(手机号 + 短信验证码都在浏览器里输),本机只等回环回调。
        // 服务端地址**没有**页内入口:官方域名由 core/CCGSLCloudConfig.h 的两个
        // kOfficial* 常量编译期兜底(运行期配置 / .local.h 仍可覆盖,通道不露 UI)。
        void OnBrowserLogin();     // 起回环监听 + 打开浏览器 + 等回调 + 兑换
        void OnCancelLogin();      // 用户主动取消(只置一个 atomic)
        bool FinishBrowserLogin(const std::shared_ptr<std::atomic<bool>>& attempt);
        void DetachBrowserLogin();
        void OnLogout();           // logout(本地凭据在内核里无条件清)
        void OnRefreshQuota();     // fetchMe

        // ---- 备份列表 / 立即备份 ----
        // origin:「列表已更新」这类**信息性**进度行用 BackgroundRefresh(它盖不动
        // 粘在状态行上的安全拒绝消息);用户动作的结果用 UserAction(默认)。
        void RefreshBackups(ccgsl::cloud::StatusOrigin origin
                            = ccgsl::cloud::StatusOrigin::UserAction);
        void RenderBackups();      // UI 线程:重建列表
        void StartBackupAll();     // 入口①:备份前的确认(见 ShowBackupPreflight)
        struct UploadSelectionSnapshot {
            std::string server;
            ccgsl::cloud::BackupSelection selection;
        };
        void StartBackupNow(std::vector<UploadSelectionSnapshot> snapshots);
        void ShowBackupPreflight(std::vector<std::string> servers);
        void PrepareModeUpload(std::vector<std::string> servers, ccgsl::cloud::CloudUploadMode mode);
        void EditCustomUpload(std::vector<std::string> servers, size_t index,
                              std::vector<UploadSelectionSnapshot> snapshots);
        std::vector<std::string> SelectedServers() const;
        ccgsl::cloud::BackupSelection CurrentSelection() const;
        std::vector<std::string> LocalServerNames() const;

        // ---- P5:服务器卡片 / P7:按目录自定义勾选 ----
        void BuildServerCardList();                                    // 只摆控件骨架(不碰文件系统)
        void RefreshServerCards();                                     // 后台扫描 + 解析(含一次性迁移)
        void RenderServerCards(std::vector<ServerCardVM> cards);       // UI 线程:重建卡片
        winrt::Microsoft::UI::Xaml::FrameworkElement BuildServerCard(size_t index);
        // 编辑器入口:**唯一实现**在 ui/Pages/BackupContentEditor.h(另一个入口是设置页
        // 的自动备份列表 —— 两个入口编辑同一份 backup_content)。
        void OpenBackupContentDialog(size_t index);
        void ApplyPresetToSelected();                                  // 8 开关 → 所选服务器

        // ---- 通用后台任务(忙闸门 + 进度 + 取消 + 存活闸门,单一实现) ----
        using CloudOp = std::function<bool(std::string& error,
                                          const ccgsl::cloud::CloudProgress& progress,
                                          const std::atomic<bool>* cancel)>;
        void runCloudTask(const std::wstring& startText, bool withCancel, const CloudOp& op,
                          const std::function<void(bool, const std::string&)>& done);
        ccgsl::cloud::CloudProgress MakeProgressForwarder();

        // ---- 配额显示(B3 的条件化文案也要读这里的 trashedBytes) ----
        void ApplyQuota(const ccgsl::cloud::QuotaInfo& q);
        // P2:「继续上传」——后台 worker 调 resumeBackupUpload(阻塞式),完成后刷列表+配额。
        void ResumeBackupUpload(const std::string& id);

        // 删除/放弃成功后的结果文案:① 服务端 note 原话 → ② 删后刷一次 /me,
        // trashedBytes>0 才追加回收站文案 → ③ 都不满足就只说账本已释放。
        void ShowDeleteResult(bool abandoned, const ccgsl::cloud::CloudDeleteReceipt& receipt);

        // ---- 进度 / 状态显示 ----
        void ShowProgress(bool visible, bool withCancel);
        void RenderProgress(const std::string& phase, int percent, const std::string& detail);
        void SetStatus(const std::wstring& text);
        // 状态行的**唯一入口**:过一遍粘性闸门(core/CCGSLBackupMsg.h)——
        // 被凭据闸门拦下的消息不许被无关的后台刷新盖掉(真机实测只活 67~75 ms)。
        void SetStatusEx(const std::wstring& text, ccgsl::cloud::StatusOrigin origin);
        void RefreshFilterSummary();
        // 页面还在就弹页内弹窗;已撕就走全局弹窗出口(不静默)。
        void ShowMessage(const std::wstring& title, const std::wstring& body);

        // ---- 列表行与行内操作(Cards.cpp) ----
        void AppendBackupRow(const ccgsl::cloud::CloudBackupRecord& rec);
        void OpenRenameDialog(const ccgsl::cloud::CloudBackupRecord& rec);
        void OpenDeleteConfirm(const ccgsl::cloud::CloudBackupRecord& rec);
        void OpenRestoreDialog(const ccgsl::cloud::CloudBackupRecord& rec);
        void RenameBackup(const std::string& id, const std::string& newName);
        void DeleteBackup(const std::string& id, const std::string& displayName,
                          bool abandoned);
        void RestoreBackupNow(const std::string& id, const std::string& targetServer);
        // ---- P4:恢复流程(七步;SPEC §B10.4 + §B12.3)------------------------
        // 阶段一(下载 + 逐卷校验 + 读包内清单逐条核对 + 算"将要恢复什么"):
        // **目标目录一个字节都不动**,连新服务器的目录都还没建。
        void StartRestorePrepare(const std::string& id, const std::string& targetServer,
                                 bool targetIsNewServer);
        // §B12.3 步骤 5:展示"将要恢复什么" + 第 2 层的**可确认/可改写**启动前清单。
        void ShowRestoreConfirmDialog();
        // 阶段二(登记 → 落地 → 配置 → 记录):第 2 层的决定由确认界面给。
        void StartRestoreApply(const ccgsl::cloud::RestoreChecklist& decided,
                               ccgsl::cloud::RestoreEnvironmentMode environmentMode);
        // 缺失核心文件的响亮报告 + 交接入口(可见、可取消、**由用户显式触发**)。
        // includeCompletionRecord=true ⇒ 这一次正是"恢复完成"那一刻(同一个对话框里
        // 一次给全:三段记录 + 交接 + 启动前清单);false ⇒ 用户从**常驻入口**回来
        // (只给交接 + 启动前清单)。两条路读**同一份** outcome,不许各拼一套文案。
        void ShowCoreFileHandoffDialog(const ccgsl::cloud::RestoreOutcome& outcome,
                                       bool includeCompletionRecord = false);
        // ---- F1:交接入口的"常驻"形态(错过对话框也能回来)----
        // 只记状态 + 渲染那一条;不弹窗、不下载、不触发任何动作。
        void ShowHandoffEntry(const ccgsl::cloud::RestoreOutcome& outcome);
        void RenderHandoffEntry();
        // 交接动作的**唯一实现**(对话框主按钮与常驻入口按钮读同一份):显式触发
        // 之后把用户带到既有「服务器安装/修复」流程;不触发就什么都不会发生。
        void TriggerCoreFileHandoff(const std::string& serverName);
        // 重新扫描回来之后:目标服务器的核心文件已经在盘上 ⇒ 这条入口自己消失
        // (不是"永久挂着";判定用与启动前置校验同一份"核心文件在不在"的事实)。
        void ClearHandoffEntryIfCorePresent(bool corePresent);
        // ---- 状态 ----
        // 未登录分支:一个主按钮「登录 / 注册」+ 一个「取消登录」+ F1 的手工 URL 框。
        // (**曾**有一个未配置分支的 m_endpointBox/m_transferEndpointBox/m_endpointSaveButton
        //  与相应的 OnSaveEndpoint(),随地址 UI 一起删掉了 —— 官方域名是编译期兜底。)
        winrt::Microsoft::UI::Xaml::Controls::Button m_loginButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::Button m_cancelLoginButton{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBox m_manualUrlBox{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::TextBlock m_quotaText{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::ProgressBar m_quotaBar{ nullptr };
        // P5+P7:每台服务器一张卡片。控件句柄挂在 VM 上(卡片重建时一起换掉);
        // 旧实现的两个并行数组(m_serverBoxes/m_serverNames)已被它取代 ——
        // 名字与勾选状态必须永远对齐,两个数组迟早会错位。
        std::vector<ServerCardVM> m_cards;
        // 状态行的粘性闸门(安全拒绝消息的持久化;单一实现见 CCGSLBackupMsg.h)。
        ccgsl::cloud::StatusGate m_statusGate;
        // 服务器卡片扫描的代次守卫:晚到的旧扫描结果不许覆盖新结果。
        int m_cardEpoch = 0;
        bool m_cardScanInFlight = false; // UI thread; pending quick targets wait for the latest scan
        // 卡片列宽自适应只挂**一次** SizeChanged(同一页面重建时不许叠处理器)。
        bool m_cardColumnsHooked = false;
        // 备份选项(缺省值 = SPEC 第 11 节 BackupSelection 的契约值)。
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optWorlds{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optMods{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optPlugins{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optConfig{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optLibraries{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optVersions{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optCoreJar{ nullptr };
        winrt::Microsoft::UI::Xaml::Controls::CheckBox m_optRunningData{ nullptr };
        // 最近一次 /me 的回收站占用(SPEC §11 增量)。0 = 拿不到或确实为 0,
        // 两种情况都**不显示**回收站文案(宁可不提,也不说假话)。
        long long m_trashedBytes = 0;
        // P2:续传"不可能"的备份 id(裁决 §7-M3:本地无清单/清单不符)。命中后该行
        // 只保留「放弃并删除」,不再给「继续上传」——避免用户反复点同一个必败动作。
        std::set<std::string> m_resumeUnavailable;
        std::atomic<bool> m_disposed{ false };
        std::atomic<bool> m_busy{ false };       // 同一时刻只允许一个云存档任务
        bool m_uploadChoosing = false;          // UI线程:模式/逐台目录选择尚未确认
        std::shared_ptr<std::atomic<bool>> m_cancelSource; // 传给 runBackup/restoreBackup
        // P4:阶段一(下载 + 逐卷校验 + 清单核对)的产物,阶段二复用它 —— 两阶段之间
        // 就是 §B12.3 步骤 5 的"展示 + 要求确认"(用户可取消 ⇒ discardPreparedRestore)。
        ccgsl::cloud::RestorePreview m_pendingRestore;
        // P4/F1:最近一次恢复结果里"还缺核心游戏文件"那一份事实。为什么留在页面上:
        //   "必须由用户显式触发"这条要求与"只弹一次、错过就没了"天然不匹配 ——
        //   缺核心文件时页面上留一条**常驻入口**(CloudSavePage.xaml 的 HandoffPanel),
        //   关掉对话框/点「稍后」之后用户仍然回得来;入口与对话框读**同一份** outcome。
        struct HandoffEntry {
            bool active = false;
            ccgsl::cloud::RestoreOutcome outcome;
        };
        HandoffEntry m_handoff;
        // UI-thread login owner. Workers retain and may read its cancellation flag.
        std::shared_ptr<std::atomic<bool>> m_loginAttempt;
        bool m_refreshLoginOnLoad = false;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct CloudSavePage : CloudSavePageT<CloudSavePage, implementation::CloudSavePage>
    {
    };
}
