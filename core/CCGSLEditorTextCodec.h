#pragma once

#include <string>
#include <string_view>
#include <utility>

namespace ccgsl::editorText {

// RichEdit 2+ uses CR paragraph markers. The caller explicitly requests
// AllowFinalEop on the full ITextRange, so exactly ONE final CR is structural.
// User-created trailing paragraphs are content and must not be trimmed.
inline std::string normalizeNewlines(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\r') {
            if (i + 1 < value.size() && value[i + 1] == '\n') ++i;
            out += '\n';
        } else {
            out += value[i];
        }
    }
    return out;
}

inline bool fromRichEditWithFinalEop(std::string_view value, std::string& logical)
{
    logical.clear();
    if (value.empty() || value.back() != '\r') return false;
    value.remove_suffix(1);
    logical = normalizeNewlines(value);
    return true;
}

inline bool hasUtf8Bom(std::string_view value)
{
    return value.size() >= 3 && value.substr(0, 3) == "\xef\xbb\xbf";
}

inline std::string displayText(std::string_view bytes)
{
    if (hasUtf8Bom(bytes)) bytes.remove_prefix(3);
    return std::string(bytes);
}

enum class Newline { Lf, Crlf, Cr, Mixed };

inline Newline newlinePolicy(std::string_view bytes)
{
    bool lf = false, crlf = false, cr = false;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '\r') {
            if (i + 1 < bytes.size() && bytes[i + 1] == '\n') { crlf = true; ++i; }
            else cr = true;
        } else if (bytes[i] == '\n') {
            lf = true;
        }
    }
    if (static_cast<int>(lf) + static_cast<int>(crlf) + static_cast<int>(cr) > 1)
        return Newline::Mixed;
    return crlf ? Newline::Crlf : cr ? Newline::Cr : Newline::Lf;
}

enum class SaveKind { Unchanged, Write, NotLoaded, Unsupported };
struct SavePlan {
    SaveKind kind = SaveKind::NotLoaded;
    std::string logical;
    std::string bytes;
};

class SavedTextBaseline {
public:
    void load(std::string_view original, std::string editorLogical)
    {
        m_logical = std::move(editorLogical);
        m_bom = hasUtf8Bom(original);
        m_newline = newlinePolicy(original);
        m_representable = normalizeNewlines(displayText(original)) == m_logical;
        m_loaded = true;
    }

    SavePlan prepare(const std::string& logical) const
    {
        if (!m_loaded) return {};
        if (logical == m_logical) return {SaveKind::Unchanged, {}, {}};
        // Mixed newline or lossy RichEdit projection must never be guessed on
        // a real edit. Untouched files above still produce zero IO byte-exactly.
        if (!m_representable || m_newline == Newline::Mixed)
            return {SaveKind::Unsupported, {}, {}};
        SavePlan result{SaveKind::Write, logical, {}};
        result.bytes.reserve(logical.size() + (m_bom ? 3 : 0));
        if (m_bom) result.bytes += "\xef\xbb\xbf";
        for (const char c : logical) {
            if (c == '\n') {
                if (m_newline != Newline::Lf) result.bytes += '\r';
                if (m_newline != Newline::Cr) result.bytes += '\n';
            } else {
                result.bytes += c;
            }
        }
        return result;
    }

    // The disk now contains this snapshot, even if the editor was edited again
    // while IO ran. Never replace the current editor text on save completion.
    void saved(const std::string& writtenLogical) { m_logical = writtenLogical; }

private:
    bool m_loaded = false;
    bool m_bom = false;
    bool m_representable = false;
    Newline m_newline = Newline::Lf;
    std::string m_logical;
};

} // namespace ccgsl::editorText
