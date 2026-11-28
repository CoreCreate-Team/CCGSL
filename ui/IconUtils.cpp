#include "pch.h"
#include "IconUtils.h"

#include "core/CCGSLCommon.h"
#include "core/CCGSLFileUtils.h"
#include "core/CCGSLJsonSafe.h"
#include "core/CCGSLServerManager.h"
#include "core/CCGSLSteamService.h"

#include "nlohmann/json.hpp"

#include <vector>
#include <wincodec.h>

using json = nlohmann::json;

namespace ccgsl::ui {

std::string appLogoPath()
{
    // MSIX 打包后安装目录只读,资源按绝对路径从安装根读取。
    const std::string path = ccgsl::assetPath("CCGSL/CoreLogos/CCGSL.png");
    return ccgsl::fileExists(path) ? path : std::string();
}

std::string coreKeyOf(const std::string& coreName)
{
    std::string key = ccgsl::toLower(ccgsl::trim(coreName));
    for (char& c : key) {
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) {
            c = '_';
        }
    }
    return key;
}

std::string coreLogoPath(const std::string& coreType)
{
    if (coreType.empty()) {
        return std::string();
    }
    const std::string path =
        ccgsl::assetPath("CCGSL/CoreLogos/" + coreKeyOf(coreType) + ".png");
    return ccgsl::fileExists(path) ? path : std::string();
}

namespace {

// Steam 服务器:游戏图标(本地 steam_<appid>.jpg 优先,仓库次之)。
std::string steamIconPathFor(const json& entry, const std::string& serverName)
{
    const json extra = ccgsl::jget(entry, "extra_data", json::object());
    const std::string appid = ccgsl::jget(extra, "appid", std::string());
    const std::string srvIcon =
        ccgsl::serverRootDir() + "/" + serverName + "/steam_" + appid + ".jpg";
    std::string iconPath;
    if (ccgsl::fileExists(srvIcon)) {
        iconPath = srvIcon;
    } else {
        const std::string gameKey = ccgsl::jget(extra, "game_key", std::string());
        const std::string repoIcon =
            ccgsl::CCGSLSteamService::instance().localIconPath(appid, gameKey);
        if (!repoIcon.empty() && ccgsl::fileExists(repoIcon)) {
            iconPath = repoIcon;
        }
    }
    return iconPath;
}

// 核心名/类型键 → 已存在的核心 Logo 路径(未命中返回空)。
std::string matchCoreIconKey(const json& entry)
{
    // 服务器配置的 icon 字段优先(基岩版使用 Bedrock_Edition_icon_2.png)。
    const std::string iconField = ccgsl::jget(entry, "icon", std::string());
    if (!iconField.empty()) {
        const std::string candidate = ccgsl::assetPath("CCGSL/CoreLogos/" + iconField);
        if (ccgsl::fileExists(candidate)) {
            return candidate;
        }
    }
    const std::string core = ccgsl::jget(entry, "core_file_name", std::string());
    const std::string type = ccgsl::jget(entry, "server_type", std::string());
    std::string iconPath;
    // Logo 键匹配(与服务器管理页卡片共用单一实现)。
    const std::string key = ccgsl::matchCoreLogoKey(core, type);
    if (!key.empty()) {
        const std::string candidate = ccgsl::assetPath("CCGSL/CoreLogos/" + key + ".png");
        if (ccgsl::fileExists(candidate)) {
            iconPath = candidate;
        }
    }
    return iconPath;
}

// MC 服务器:核心 Logo(与服务器管理页卡片同一套匹配规则)。
std::string mcIconPathFor(const json& entry)
{
    return matchCoreIconKey(entry);
}

// WIC 解码 → 32bpp BGRA DIB 段 → 像素拷贝。成功时输出 hbmColor 与尺寸;
// 失败(含尺寸为 0 / DIB 创建失败 / 像素拷贝失败)返回 false。
bool decodeWicBitmap(const std::string& path, int size, HBITMAP& outColor, UINT& outW, UINT& outH)
{
    winrt::com_ptr<IWICImagingFactory> factory;
    winrt::check_hresult(CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        winrt::guid_of<IWICImagingFactory>(), factory.put_void()));

    winrt::com_ptr<IWICBitmapDecoder> decoder;
    winrt::check_hresult(factory->CreateDecoderFromFilename(
        ccgsl::utf8ToWide(path).c_str(), nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnDemand, decoder.put()));

    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    winrt::check_hresult(decoder->GetFrame(0, frame.put()));

    winrt::com_ptr<IWICBitmapScaler> scaler;
    winrt::check_hresult(factory->CreateBitmapScaler(scaler.put()));
    winrt::check_hresult(scaler->Initialize(
        frame.get(), static_cast<UINT>(size), static_cast<UINT>(size),
        WICBitmapInterpolationModeFant));

    winrt::com_ptr<IWICBitmapSource> src;
    winrt::check_hresult(WICConvertBitmapSource(
        GUID_WICPixelFormat32bppBGRA, scaler.get(), src.put()));

    UINT w = 0;
    UINT h = 0;
    winrt::check_hresult(src->GetSize(&w, &h));
    if (w == 0 || h == 0) {
        return false;
    }

    // 32bpp BGRA 自顶向下 DIB 段;alpha 掩码与内存字节序一致。
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = static_cast<LONG>(w);
    bi.bV5Height = -static_cast<LONG>(h);
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    HDC hdc = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP hbmColor = CreateDIBSection(
        hdc, reinterpret_cast<const BITMAPINFO*>(&bi), DIB_RGB_COLORS,
        &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hbmColor) {
        return false;
    }

    WICRect rc{ 0, 0, static_cast<INT>(w), static_cast<INT>(h) };
    const HRESULT hr = src->CopyPixels(
        &rc, w * 4, w * h * 4, static_cast<BYTE*>(bits));
    if (FAILED(hr)) {
        DeleteObject(hbmColor);
        return false;
    }

    outColor = hbmColor;
    outW = w;
    outH = h;
    return true;
}

// DIB 段 → HICON:全 0 alpha 掩码 + CreateIconIndirect;hbmColor 所有权转交。
HICON hiconFromDib(HBITMAP hbmColor, UINT w, UINT h)
{
    // 全 0 掩码:完全按 hbmColor 的 alpha 通道绘制。
    const size_t maskBytes = (static_cast<size_t>(w) * h + 7) / 8;
    std::vector<uint8_t> maskBuf(maskBytes, 0x00);
    HBITMAP hbmMask = CreateBitmap(
        static_cast<int>(w), static_cast<int>(h), 1, 1, maskBuf.data());

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = hbmColor;
    ii.hbmMask = hbmMask;
    HICON hicon = CreateIconIndirect(&ii);
    DeleteObject(hbmColor);
    if (hbmMask) {
        DeleteObject(hbmMask);
    }
    return hicon;
}

} // namespace

std::string serverIconPathFor(const std::string& serverName)
{
    // 在服务器列表里找到同名服务器的配置(type/core/extra_data)。
    json entry = json::object();
    try {
        const json list = ccgsl::CCGSLServerManager::instance().serverList();
        if (list.is_array()) {
            for (const auto& s : list) {
                if (s.is_object() && s.value("name", "") == serverName) {
                    entry = s;
                    break;
                }
            }
        }
    } catch (...) {
    }

    const std::string type = ccgsl::jget(entry, "server_type", std::string());
    std::string iconPath;
    if (type == "steam") {
        iconPath = steamIconPathFor(entry, serverName);
    } else {
        iconPath = mcIconPathFor(entry);
    }

    // 兜底:软件 Logo。
    if (iconPath.empty()) {
        iconPath = appLogoPath();
    }
    return iconPath;
}

void* iconHandleFromImageFile(const std::string& path, int size)
{
    if (path.empty() || size <= 0) {
        return nullptr;
    }
    try {
        HBITMAP hbmColor = nullptr;
        UINT w = 0;
        UINT h = 0;
        if (!decodeWicBitmap(path, size, hbmColor, w, h)) {
            return nullptr;
        }
        return hiconFromDib(hbmColor, w, h);
    } catch (...) {
        return nullptr;
    }
}

void applyHwndIcon(void* hwnd, const std::string& imagePath, int size)
{
    if (!hwnd || imagePath.empty() || size <= 0) {
        return;
    }
    HICON big = static_cast<HICON>(iconHandleFromImageFile(imagePath, size));
    if (big) {
        SendMessageW(static_cast<HWND>(hwnd), WM_SETICON, ICON_BIG,
                     reinterpret_cast<LPARAM>(big));
    }
    HICON smallIcon = static_cast<HICON>(
        iconHandleFromImageFile(imagePath, size > 16 ? 16 : size));
    if (smallIcon) {
        SendMessageW(static_cast<HWND>(hwnd), WM_SETICON, ICON_SMALL,
                     reinterpret_cast<LPARAM>(smallIcon));
    }
    // 图标随窗口存活到进程结束(窗口不接管所有权),不在此销毁,
    // 避免窗口销毁后句柄失效的竞态;进程退出时由系统回收。
}

} // namespace ccgsl::ui
