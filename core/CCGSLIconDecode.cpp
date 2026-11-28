#ifdef _WIN32
#include "pch.h"
#endif
#include "CCGSLIconDecode.h"

#include "third-party/libwebp/src/webp/decode.h"
#include "third-party/zlib/zlib.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace ccgsl {
namespace {
constexpr size_t kMaxInputBytes = 4 * 1024 * 1024;
constexpr int kMaxSourceEdge = 4096;
constexpr uint64_t kMaxSourcePixels = 4 * 1024 * 1024;
constexpr int kMaxOutputEdge = 256;

void appendBigEndian(std::vector<uint8_t>& out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value >> 24));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void appendChunk(std::vector<uint8_t>& png, const char* type,
                 const std::vector<uint8_t>& data)
{
    appendBigEndian(png, static_cast<uint32_t>(data.size()));
    const size_t begin = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    const auto crc = crc32(0, png.data() + begin, static_cast<uInt>(data.size() + 4));
    appendBigEndian(png, static_cast<uint32_t>(crc));
}
} // namespace

bool iconWebpToPng(const std::vector<uint8_t>& source,
                   std::vector<uint8_t>& png) noexcept
{
    png.clear();
    try {
        if (source.size() < 12 || source.size() > kMaxInputBytes
            || std::memcmp(source.data(), "RIFF", 4) != 0
            || std::memcmp(source.data() + 8, "WEBP", 4) != 0) {
            return false;
        }
        WebPDecoderConfig config{};
        if (!WebPInitDecoderConfig(&config)
            || WebPGetFeatures(source.data(), source.size(), &config.input) != VP8_STATUS_OK) {
            return false;
        }
        const int w = config.input.width;
        const int h = config.input.height;
        if (w <= 0 || h <= 0 || w > kMaxSourceEdge || h > kMaxSourceEdge
            || static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > kMaxSourcePixels
            || config.input.has_animation) {
            return false;
        }
        const int edge = (std::max)(w, h);
        const int outW = edge > kMaxOutputEdge
            ? (std::max)(1, w * kMaxOutputEdge / edge) : w;
        const int outH = edge > kMaxOutputEdge
            ? (std::max)(1, h * kMaxOutputEdge / edge) : h;
        std::vector<uint8_t> rgba(static_cast<size_t>(outW) * outH * 4);
        config.options.use_threads = 0;
        config.options.use_scaling = edge > kMaxOutputEdge;
        config.options.scaled_width = outW;
        config.options.scaled_height = outH;
        config.output.colorspace = MODE_RGBA;
        config.output.is_external_memory = 1;
        config.output.u.RGBA.rgba = rgba.data();
        config.output.u.RGBA.stride = outW * 4;
        config.output.u.RGBA.size = rgba.size();
        const VP8StatusCode decoded = WebPDecode(source.data(), source.size(), &config);
        WebPFreeDecBuffer(&config.output);
        if (decoded != VP8_STATUS_OK) {
            return false;
        }

        // Each PNG row uses the explicit None filter; zlib and CRC are bundled.
        const size_t rowBytes = static_cast<size_t>(outW) * 4;
        std::vector<uint8_t> rows((rowBytes + 1) * outH);
        for (int y = 0; y < outH; ++y) {
            std::memcpy(rows.data() + (rowBytes + 1) * y + 1,
                        rgba.data() + rowBytes * y, rowBytes);
        }
        z_stream stream{};
        if (deflateInit(&stream, Z_BEST_SPEED) != Z_OK) {
            return false;
        }
        struct DeflateGuard {
            z_stream* stream;
            ~DeflateGuard() { deflateEnd(stream); }
        } deflateGuard{&stream};
        std::vector<uint8_t> compressed(deflateBound(&stream, static_cast<uLong>(rows.size())));
        stream.next_in = rows.data();
        stream.avail_in = static_cast<uInt>(rows.size());
        stream.next_out = compressed.data();
        stream.avail_out = static_cast<uInt>(compressed.size());
        if (deflate(&stream, Z_FINISH) != Z_STREAM_END) {
            return false;
        }
        compressed.resize(stream.total_out);
        std::vector<uint8_t> result{0x89, 'P', 'N', 'G', 13, 10, 26, 10};
        std::vector<uint8_t> header;
        appendBigEndian(header, static_cast<uint32_t>(outW));
        appendBigEndian(header, static_cast<uint32_t>(outH));
        header.insert(header.end(), {8, 6, 0, 0, 0}); // RGBA, 8 bits/channel.
        appendChunk(result, "IHDR", header);
        appendChunk(result, "IDAT", compressed);
        appendChunk(result, "IEND", {});
        png = std::move(result);
        return true;
    } catch (...) {
        png.clear();
        return false;
    }
}
} // namespace ccgsl
