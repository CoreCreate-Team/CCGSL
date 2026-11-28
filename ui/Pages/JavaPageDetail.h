#pragma once

// JavaPage 内部小工具(JDK 探测/下载/环境配置)。
// 仅在 JavaPage 相关 cpp 的 implementation 命名空间内包含。

namespace {

    #include "PageHelpers.h"   // H()/lookupBrush() 单一来源

    bool hasError(const json& v)
    {
        return v.is_object() && v.contains("__error");
    }

    bool safeJavaInstallPath(const std::filesystem::path& path)
    {
        auto current = std::filesystem::absolute(path).lexically_normal();
        for (; !current.empty(); current = current.parent_path()) {
            const DWORD attributes = GetFileAttributesW(current.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
            if (current == current.root_path()) break;
        }
        return true;
    }

    // Only inspect this installation's fresh extraction directory. Reuse the
    // cloud provider's unambiguous JDK/JRE-root selector, never directory order.
    std::string findJavaExeInDir(const std::wstring& jdkDirW)
    {
        const std::filesystem::path base(jdkDirW);
        if (!safeJavaInstallPath(base)) return {};
        std::vector<::ccgsl::cloud::CloudJavaRootCandidate> roots;
        const auto addRoot = [&](const std::filesystem::path& root, const std::string& relative) {
            if (safeJavaInstallPath(root / L"bin" / L"java.exe")
                && ccgsl::fileExists(ccgsl::fsPathUtf8(root / L"bin" / L"java.exe"))) {
                roots.push_back({relative, ccgsl::fileExists(ccgsl::fsPathUtf8(root / L"bin" / L"javac.exe"))});
            }
        };
        addRoot(base, {});
        std::error_code ec2;
        for (const auto& sub :
             std::filesystem::directory_iterator(base, ec2)) {
            if (sub.is_directory() && safeJavaInstallPath(sub.path()))
                addRoot(sub.path(), ccgsl::fsFileNameUtf8(sub.path()));
        }
        std::string selected;
        if (ec2 || !::ccgsl::cloud::chooseCloudJavaRoot(roots, selected)) return {};
        const auto root = selected.empty() ? base : base / ccgsl::utf8ToWide(selected);
        return ccgsl::fsPathUtf8(root / L"bin" / L"java.exe");
    }

    // 从 OpenList 目录名(如 "jdk-8"、"jdk-17u")解析版本号字符串。
    std::string openlistVersion(const std::string& dirName)
    {
        const size_t dash = dirName.find('-');
        const std::string tail = dash == std::string::npos ? dirName : dirName.substr(dash + 1);
        std::string num;
        for (const char ch : tail) {
            if (ch >= '0' && ch <= '9') {
                num += ch;
            } else if (!num.empty()) {
                break;
            }
        }
        return num;
    }

    // 检测本机 CPU 架构(用于自动选择对应平台的 JDK 包)。
    std::string detectArch()
    {
        SYSTEM_INFO si{};
        GetNativeSystemInfo(&si);
        switch (si.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_ARM64:
            return "arm64";
        case PROCESSOR_ARCHITECTURE_INTEL:
            return "x86";
        case PROCESSOR_ARCHITECTURE_AMD64:
        default:
            return "x64";
        }
    }

    std::wstring lowerW(std::wstring s)
    {
        for (auto& c : s) {
            c = static_cast<wchar_t>(towlower(c));
        }
        return s;
    }

    // 配置用户级 JAVA_HOME 与 PATH(追加 %JAVA_HOME%\bin,无需管理员权限)。
    // 返回给用户的说明文字。
    struct JavaPathConfiguration {
        bool ok = false;
        std::wstring note;
    };
    JavaPathConfiguration configureJavaPath(const std::wstring& javaExe)
    {
        JavaPathConfiguration result;
        auto& note = result.note;
        bool homeReady = false, pathReady = false;
        // JAVA_HOME 必须为绝对路径(解压目录基于工作目录的相对路径)。
        const std::wstring jdkDir = std::filesystem::absolute(
            std::filesystem::path(javaExe).parent_path().parent_path()).wstring();
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_READ | KEY_WRITE, &key)
            != ERROR_SUCCESS) {
            result.note = L"无法打开用户环境变量";
            return result;
        }
        if (RegSetValueExW(key, L"JAVA_HOME", 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(jdkDir.c_str()),
                           static_cast<DWORD>((jdkDir.size() + 1) * sizeof(wchar_t)))
            == ERROR_SUCCESS) {
            note += L"JAVA_HOME 已设置";
            homeReady = true;
        } else {
            note += L"JAVA_HOME 设置失败";
        }
        // 用户 PATH 缺省时追加 %JAVA_HOME%\bin(不重复追加)。
        DWORD type = 0;
        std::wstring path;
        {
            std::vector<wchar_t> buf(32768);
            DWORD size = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
            if (RegQueryValueExW(key, L"Path", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(buf.data()), &size)
                    == ERROR_SUCCESS
                && (type == REG_EXPAND_SZ || type == REG_SZ)) {
                size_t len = size / sizeof(wchar_t);
                if (len > 0 && buf[len - 1] == 0) {
                    --len;
                }
                path.assign(buf.data(), len);
            }
        }
        const std::wstring token = L"%JAVA_HOME%\\bin";
        const std::wstring dirToken = jdkDir + L"\\bin";
        const bool hasToken = lowerW(path).find(lowerW(token)) != std::wstring::npos;
        const bool hasDir = lowerW(path).find(lowerW(dirToken)) != std::wstring::npos;
        if (!hasToken && !hasDir) {
            if (!path.empty() && path.back() != L';') {
                path += L';';
            }
            path += token;
            const DWORD writeType = (type == REG_SZ) ? REG_SZ : REG_EXPAND_SZ;
            if (RegSetValueExW(key, L"Path", 0, writeType,
                               reinterpret_cast<const BYTE*>(path.c_str()),
                               static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t)))
                == ERROR_SUCCESS) {
                note += L",已把 %JAVA_HOME%\\bin 加进你的 PATH";
                pathReady = true;
            } else {
                note += L",PATH 追加失败";
            }
        } else {
            note += L",你的 PATH 里已经有这个 JDK";
            pathReady = true;
        }
        RegCloseKey(key);
        // 通知系统环境变量已变化(Explorer / 新进程)。
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                            reinterpret_cast<LPARAM>(L"Environment"),
                            SMTO_ABORTIFHUNG, 1000, nullptr);
        result.ok = homeReady && pathReady;
        return result;
    }

    // JDK 下载进度状态:下载循环、进度定时器与取消按钮共享。
    struct JdkDownloadState {
        std::atomic<int64_t> received{ 0 };
        std::atomic<int64_t> total{ -1 };
        std::atomic<bool> done{ false };
        std::atomic<bool> ok{ false };
        std::atomic<bool> cancel{ false };
        std::mutex mutex;
        std::string error;
    };

    template<class AsyncOperation>
    auto waitJdkOperation(const AsyncOperation& operation, const std::shared_ptr<JdkDownloadState>& state)
        -> decltype(operation.GetResults())
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        for (;;) {
            if (state->cancel.load()) {
                try { operation.Cancel(); } catch (...) {}
                throw std::runtime_error(ccgsl::kDownloadCancelledError);
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                try { operation.Cancel(); } catch (...) {}
                throw std::runtime_error("网络请求超时");
            }
            // WinRT allows only one Completed delegate; wait_for cannot be repeated.
            // Status polling leaves that single waiter unassigned and preserves
            // GetResults propagation for Error/Canceled terminal states.
            if (operation.Status() != winrt::Windows::Foundation::AsyncStatus::Started)
                return operation.GetResults();
            Sleep(50);
        }
    }

    // This worker owns one new archive. Failure/cancellation retains it for
    // diagnosis and never deletes or overwrites another installation's file.
    bool runJdkDownload(const std::string& url, const std::wstring& zipW, long long knownSize,
                        const std::shared_ptr<JdkDownloadState>& st)
    {
        bool ok = false;
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            winrt::Windows::Web::Http::HttpClient client;
            client.DefaultRequestHeaders().UserAgent().TryParseAdd(ccgsl::kHttpUserAgent);
            winrt::Windows::Foundation::Uri uri(ccgsl::utf8ToWide(url));
            if (uri.SchemeName() != L"https") throw std::runtime_error("Java 下载必须使用 HTTPS");
            winrt::Windows::Web::Http::HttpResponseMessage response{ nullptr };
            {
                ::ccgsl::ProbeScope probeHttpGet("java runJdkDownload HTTP worker wait");
                response = waitJdkOperation(client.GetAsync(
                    uri, winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead), st);
            }
            if (!response.IsSuccessStatusCode())
                throw std::runtime_error("HTTP " + std::to_string(static_cast<int>(response.StatusCode())));
            uint64_t total = 0;
            try { response.Content().TryComputeLength(total); } catch (...) {}
            if (total > 4ULL * 1024 * 1024 * 1024) throw std::runtime_error("Java 安装包过大");
            st->total = total > 0 ? static_cast<int64_t>(total) : knownSize;
            const auto stream = waitJdkOperation(response.Content().ReadAsInputStreamAsync(), st);
            FILE* raw = nullptr;
            if (_wfopen_s(&raw, std::filesystem::path(zipW).c_str(), L"wb") != 0 || !raw)
                throw std::runtime_error("无法写入文件");
            const auto closeFile = [](FILE* file) { ccgsl::file_close(file); };
            std::unique_ptr<FILE, decltype(closeFile)> out(raw, closeFile);
            winrt::Windows::Storage::Streams::Buffer buffer(256 * 1024);
            for (;;) {
                if (st->cancel.load()) throw std::runtime_error(ccgsl::kDownloadCancelledError);
                const auto chunk = waitJdkOperation(stream.ReadAsync(buffer, buffer.Capacity(),
                    winrt::Windows::Storage::Streams::InputStreamOptions::Partial), st);
                if (chunk.Length() == 0) break;
                if (st->received.load() > 4LL * 1024 * 1024 * 1024 - chunk.Length())
                    throw std::runtime_error("Java 安装包过大");
                if (!ccgsl::file_write(raw, reinterpret_cast<const char*>(chunk.data()), chunk.Length()))
                    throw std::runtime_error("无法写入文件");
                st->received += chunk.Length();
            }
            if (st->cancel.load()) throw std::runtime_error(ccgsl::kDownloadCancelledError);
            if ((total > 0 && st->received.load() != static_cast<int64_t>(total))
                || (knownSize > 0 && st->received.load() != knownSize))
                throw std::runtime_error("Java 安装包下载不完整");
            if (fflush(raw) != 0) throw std::runtime_error("无法写入文件");
            out.reset();
            ok = true;
        } catch (const winrt::hresult_error& error) {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->error = st->cancel.load() ? ccgsl::kDownloadCancelledError
                : "网络请求失败 (HRESULT " + std::to_string(error.code().value) + ")";
        } catch (const std::exception& error) {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->error = error.what();
        } catch (...) {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->error = "下载失败";
        }
        st->ok = ok;
        st->done = true;
        return ok;
    }

} // namespace

