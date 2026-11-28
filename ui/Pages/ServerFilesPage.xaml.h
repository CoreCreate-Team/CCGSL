#pragma once

#include "ServerFilesPage.g.h"
#include "ui/ServerDetailContext.h"
#include "core/CCGSLEditorTextCodec.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace winrt::CCGSL::implementation
{
    struct ServerFilesPage : ServerFilesPageT<ServerFilesPage>
    {
        ServerFilesPage();
        explicit ServerFilesPage(ccgsl::ui::ServerDetailContextPtr owner);
        ~ServerFilesPage();

        void RefreshButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                 winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpenFolderButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                                    winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void FileList_ItemInvoked(winrt::Microsoft::UI::Xaml::Controls::TreeView const& sender,
                                  winrt::Microsoft::UI::Xaml::Controls::TreeViewItemInvokedEventArgs const& e);
        void FileList_Expanding(winrt::Microsoft::UI::Xaml::Controls::TreeView const& sender,
                                winrt::Microsoft::UI::Xaml::Controls::TreeViewExpandingEventArgs const& e);
        void SaveButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void UndoButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void RedoButton_Click(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void RefreshFiles();
        void Save();
        bool ReadEditorLogical(std::string& logical);
        void LoadFile(const std::string& path);
        void EditorBox_TextChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                   winrt::Microsoft::UI::Xaml::RoutedEventArgs const& e);
        // #15 目录树懒加载:展开时才挂载该目录的子节点。
        struct DirEntry {
            std::string name;
            bool isDir = false;
        };
        void AppendDirChildren(const winrt::Microsoft::UI::Xaml::Controls::TreeViewNode& parent,
                               const std::string& dirPath);
        std::string nodeRelativePath(const winrt::Microsoft::UI::Xaml::Controls::TreeViewNode& node);

        ccgsl::ui::ServerDetailContextPtr m_owner;
        std::vector<std::string> m_files;
        std::map<std::string, std::vector<DirEntry>> m_dirIndex;
        std::set<std::string> m_loadedDirs;
        std::string m_currentFile;
        std::string m_pendingFile;
        char m_currentMode = 0;
        bool m_loading = false;
        // 程序化着色期间置位。着色改的是 CharacterFormat,那会触发 TextChanged;
        // 若不屏蔽,就会"着色 → TextChanged → 再着色"无限循环,把 UI 线程彻底烧死
        // (症状:点开一个文件/文件夹后 UI 线程长期 Running、CPU 稳定 20% 不降、
        //  界面点不动,应用自带看门狗同时报 ui-stall)。
        bool m_highlighting = false;
        // Compare actual logical text, not length: same-length edits are real,
        // while delayed formatting-only TextChanged events must stay inert.
        std::string m_lastObservedLogical;
        bool m_hasObservedLogical = false;
        ccgsl::editorText::SavedTextBaseline m_textBaseline;
        uint64_t m_documentSeq = 0;
        uint64_t m_saveSeq = 0;
        bool m_saveBusy = false;
        uint64_t m_editSeq = 0;
        // 异步加载防抖:连续点击只加载最后一次;序号回比较丢弃过期结果。
        uint64_t m_loadSeq = 0;
        bool m_fileBusy = false;
        uint64_t m_ownerRevisionSeen = 0;
        // 预览被截断的标记:截断过的内容**禁止保存** —— 否则会把用户原文件
        // 开头 2MB 的内容写回去,等于毁掉文件。
        bool m_truncated = false;
        std::thread m_autoSaveThread;
        std::atomic<bool> m_autoSaveStop{ false };
        // 自动保存线程用条件变量等待:析构时 notify 立即唤醒,
        // join 不再把 UI 线程卡住将近 1 秒(快速切换页面时的卡顿来源之一)。
        std::mutex m_autoSaveMutex;
        std::condition_variable m_autoSaveCv;
    };
}

namespace winrt::CCGSL::factory_implementation
{
    struct ServerFilesPage : ServerFilesPageT<ServerFilesPage, implementation::ServerFilesPage>
    {
    };
}
