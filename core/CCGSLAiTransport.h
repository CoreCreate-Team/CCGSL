#pragma once

// OpenAI-compatible URL and response framing. Pure C++: shared by the real
// client and offline regressions; it never opens a connection or reads settings.
#include "nlohmann/json.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ccgsl {

inline std::string aiTransportTrim(std::string value)
{
    const auto whitespace = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!value.empty() && whitespace(value.back())) value.pop_back();
    size_t begin = 0;
    while (begin < value.size() && whitespace(value[begin])) ++begin;
    return value.substr(begin);
}

struct AiHttpTarget {
    bool valid = false;
    bool https = false;
    std::string host; // No port, userinfo or IPv6 brackets: WinHttpConnect has a separate port argument.
    uint16_t port = 0;
    std::string authority;
    std::string pathAndQuery;
};

inline AiHttpTarget aiParseHttpTarget(const std::string& input)
{
    AiHttpTarget out;
    const std::string url = aiTransportTrim(input);
    if (url.empty() || url.find_first_of("\r\n\t \\#") != std::string::npos) return out;
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return out;
    std::string scheme = url.substr(0, schemeEnd);
    for (char& c : scheme) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (scheme != "http" && scheme != "https") return out;
    out.https = scheme == "https";
    out.port = out.https ? 443 : 80;
    const size_t authorityStart = schemeEnd + 3;
    const size_t authorityEnd = url.find_first_of("/?", authorityStart);
    out.authority = url.substr(authorityStart, authorityEnd == std::string::npos ? std::string::npos : authorityEnd - authorityStart);
    if (out.authority.empty() || out.authority.find('@') != std::string::npos) return AiHttpTarget{};
    std::string port;
    if (out.authority.front() == '[') {
        const size_t close = out.authority.find(']');
        if (close == std::string::npos || close == 1) return AiHttpTarget{};
        out.host = out.authority.substr(1, close - 1);
        if (out.host.find(':') == std::string::npos || out.host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string::npos) return AiHttpTarget{};
        if (close + 1 < out.authority.size()) {
            if (out.authority[close + 1] != ':') return AiHttpTarget{};
            port = out.authority.substr(close + 2);
            if (port.empty()) return AiHttpTarget{};
        }
    } else {
        const size_t colon = out.authority.find(':');
        out.host = out.authority.substr(0, colon);
        if (out.host.empty() || out.host.find_first_of("[]%") != std::string::npos) return AiHttpTarget{};
        if (colon != std::string::npos) {
            port = out.authority.substr(colon + 1);
            if (port.empty()) return AiHttpTarget{};
        }
    }
    if (!port.empty()) {
        unsigned int number = 0;
        for (const unsigned char c : port) {
            if (c < '0' || c > '9' || number > 6553) return AiHttpTarget{};
            number = number * 10 + c - '0';
            if (number > 65535) return AiHttpTarget{};
        }
        if (number == 0) return AiHttpTarget{};
        out.port = static_cast<uint16_t>(number);
    }
    out.pathAndQuery = authorityEnd == std::string::npos ? "/" : url.substr(authorityEnd);
    if (out.pathAndQuery.front() == '?') out.pathAndQuery.insert(out.pathAndQuery.begin(), '/');
    for (const unsigned char c : url) if (c < 0x20 || c == 0x7f) return AiHttpTarget{};
    out.valid = true;
    return out;
}

// An origin uses the normal /v1 API root. An explicit API prefix is already the
// user's chosen root; retain it instead of adding a second /v1. A full endpoint
// also remains valid. Queries stay after the endpoint and never enter logs.
inline std::string aiChatCompletionsUrl(const std::string& input)
{
    const auto target = aiParseHttpTarget(input);
    if (!target.valid) return {};
    const size_t question = target.pathAndQuery.find('?');
    std::string path = target.pathAndQuery.substr(0, question);
    const std::string query = question == std::string::npos ? std::string() : target.pathAndQuery.substr(question);
    while (!path.empty() && path.back() == '/') path.pop_back();
    constexpr std::string_view endpoint = "/chat/completions";
    if (path.empty()) path = "/v1/chat/completions";
    else if (path.size() < endpoint.size() || path.compare(path.size() - endpoint.size(), endpoint.size(), endpoint) != 0) path += endpoint;
    return std::string(target.https ? "https://" : "http://") + target.authority + path + query;
}

struct AiDecodedResponse {
    std::string content;
    std::string reasoning;
    std::string finish;
    nlohmann::json toolCalls = nlohmann::json::array();
    std::string errorBody;
    std::string streamError; // Controlled machine code, never provider prose.
    bool parseOk = true;
    bool transportComplete = false;
};

// The preview stops at a control block, even if its opener spans SSE events.
// Once the response finishes, the normal card parser owns the entire text.
inline std::string_view aiVisiblePreviewPrefix(std::string_view text)
{
    constexpr size_t maxPreviewBytes = 16u << 10;
    size_t size = (std::min)(text.size(), maxPreviewBytes);
    while (size != 0 && size < text.size() && (static_cast<unsigned char>(text[size]) & 0xc0u) == 0x80u)
        --size; // JSON has already validated this UTF-8 string.
    text = text.substr(0, size);

    constexpr std::string_view tags[] = {"[ccgsl_plan]", "[ccgsl_op]", "[/ccgsl_plan]", "[/ccgsl_op]"};
    for (size_t marker = text.find('['); marker != std::string_view::npos; marker = text.find('[', marker + 1)) {
        const auto suffix = text.substr(marker);
        for (const auto tag : tags) {
            const auto candidate = suffix.substr(0, tag.size());
            const auto equalAscii = [](char c, char lower) {
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                return c == lower;
            };
            if (std::equal(candidate.begin(), candidate.end(), tag.begin(), equalAscii))
                return text.substr(0, marker);
        }
    }
    return text;
}

class AiResponseDecoder {
public:
    explicit AiResponseDecoder(size_t maxBytes = 32u << 20) : m_maxBytes(maxBytes) {}

    void feed(std::string_view bytes)
    {
        if (stopped()) return;
        if (bytes.size() > m_maxBytes - m_received) { fail("response_too_large"); return; }
        m_received += bytes.size();
        if (m_mode == Mode::Undecided) {
            m_probe.append(bytes);
            size_t begin = 0;
            // UTF-8 BOM can itself cross transport chunks.
            if (!m_probe.empty() && static_cast<unsigned char>(m_probe[0]) == 0xef) {
                if (m_probe.size() < 3) return;
                if (m_probe.compare(0, 3, "\xef\xbb\xbf") == 0) begin = 3;
            }
            while (begin < m_probe.size() && (m_probe[begin] == ' ' || m_probe[begin] == '\t' || m_probe[begin] == '\r' || m_probe[begin] == '\n')) ++begin;
            if (begin == m_probe.size()) return;
            m_mode = m_probe[begin] == '{' ? Mode::Json : Mode::Sse;
            std::string buffered = std::move(m_probe);
            m_probe.clear();
            if (buffered.compare(0, 3, "\xef\xbb\xbf") == 0) buffered.erase(0, 3);
            consume(buffered);
        } else consume(bytes);
    }

    void finish(bool cleanEof)
    {
        if (!m_result.parseOk) return;
        if (m_done) { m_result.transportComplete = validateCalls(); return; }
        if (!cleanEof) { fail("incomplete_stream"); return; }
        if (m_mode == Mode::Json) {
            const auto object = nlohmann::json::parse(m_json, nullptr, false);
            if (!object.is_object()) { fail("invalid_response"); return; }
            if (providerError(object, m_json)) return;
            const auto choices = object.find("choices");
            if (choices == object.end() || !choices->is_array() || choices->empty() || !(*choices)[0].is_object()) { fail("invalid_response"); return; }
            const auto& choice = (*choices)[0];
            const auto message = choice.find("message");
            if (message == choice.end() || !message->is_object()) { fail("invalid_response"); return; }
            nlohmann::json delta = *message;
            if (auto calls = delta.find("tool_calls"); calls != delta.end() && calls->is_array()) {
                for (size_t index = 0; index < calls->size(); ++index) {
                    if (!(*calls)[index].is_object()) { fail("invalid_response"); return; }
                    (*calls)[index]["index"] = index;
                }
            }
            nlohmann::json chunk = {{"choices", nlohmann::json::array({{{"delta", delta}}})}};
            if (const auto reason = choice.find("finish_reason"); reason != choice.end()) chunk["choices"][0]["finish_reason"] = *reason;
            accumulate(chunk);
            m_result.transportComplete = m_result.parseOk && validateCalls();
            return;
        }
        // EOF does not dispatch an unfinished SSE data event. A provider may
        // close cleanly after a finish_reason without adding the [DONE] marker.
        const bool pendingData = m_dataSeen || m_line.rfind("data:", 0) == 0;
        if (m_mode == Mode::Sse && !m_result.finish.empty() && !pendingData) m_result.transportComplete = validateCalls();
        else fail("incomplete_stream");
    }

    bool stopped() const { return m_done || !m_result.parseOk; }
    const AiDecodedResponse& result() const { return m_result; }
    std::string_view contentPreview() const
    {
        if (m_mode != Mode::Sse || !m_result.parseOk || !m_result.toolCalls.empty()) return {};
        return aiVisiblePreviewPrefix(m_result.content);
    }

private:
    enum class Mode { Undecided, Json, Sse };
    Mode m_mode = Mode::Undecided;
    size_t m_maxBytes;
    size_t m_received = 0;
    bool m_previousCr = false;
    bool m_dataSeen = false;
    bool m_done = false;
    std::string m_probe, m_json, m_line, m_data;
    AiDecodedResponse m_result;

    void fail(const char* code) { m_result.parseOk = false; m_result.transportComplete = false; m_result.streamError = code; }

    bool validateCalls()
    {
        for (const auto& call : m_result.toolCalls) {
            const auto id = call.find("id");
            const auto function = call.find("function");
            if (id == call.end() || !id->is_string() || id->get_ref<const std::string&>().empty()
                || function == call.end() || !function->is_object()) { fail("invalid_response"); return false; }
            const auto name = function->find("name");
            const auto arguments = function->find("arguments");
            if (name == function->end() || !name->is_string() || name->get_ref<const std::string&>().empty()
                || arguments == function->end() || !arguments->is_string()
                || !nlohmann::json::parse(arguments->get_ref<const std::string&>(), nullptr, false).is_object()) {
                fail("invalid_response"); return false;
            }
        }
        return true;
    }

    bool providerError(const nlohmann::json& object, const std::string& body)
    {
        const auto error = object.find("error");
        if (error == object.end() || error->is_null()) return false;
        m_result.errorBody = body;
        fail("upstream_error");
        return true;
    }

    void consume(std::string_view bytes)
    {
        if (m_mode == Mode::Json) { m_json.append(bytes); return; }
        for (const char c : bytes) {
            if (stopped()) break;
            if (m_previousCr) { m_previousCr = false; if (c == '\n') continue; }
            if (c == '\r') { line(); m_previousCr = true; }
            else if (c == '\n') line();
            else m_line += c;
        }
    }

    void line()
    {
        if (m_line.empty()) { event(); return; }
        if (m_line.front() != ':') {
            const size_t colon = m_line.find(':');
            if (m_line.substr(0, colon) == "data") {
                std::string value = colon == std::string::npos ? std::string() : m_line.substr(colon + 1);
                if (!value.empty() && value.front() == ' ') value.erase(value.begin());
                if (m_dataSeen) m_data += '\n';
                m_data += value;
                m_dataSeen = true;
            }
        }
        m_line.clear();
    }

    void event()
    {
        if (!m_dataSeen) return;
        std::string data = std::move(m_data);
        m_data.clear();
        m_dataSeen = false;
        if (data == "[DONE]") { m_done = true; m_result.transportComplete = true; return; }
        // Empty data messages/heartbeats have no AI payload.
        if (data.empty()) return;
        const auto object = nlohmann::json::parse(data, nullptr, false);
        if (!object.is_object()) { fail("invalid_response"); return; }
        if (!providerError(object, data)) accumulate(object);
    }

    void accumulate(const nlohmann::json& object)
    {
        const auto choices = object.find("choices");
        // Usage-only final frames are valid OpenAI stream messages.
        if (choices == object.end()) return;
        if (!choices->is_array()) { fail("invalid_response"); return; }
        if (choices->empty()) return;
        const auto& choice = (*choices)[0];
        if (!choice.is_object()) { fail("invalid_response"); return; }
        if (const auto reason = choice.find("finish_reason"); reason != choice.end() && !reason->is_null()) {
            if (!reason->is_string()) { fail("invalid_response"); return; }
            if (!reason->get_ref<const std::string&>().empty()) m_result.finish = reason->get<std::string>();
        }
        const auto delta = choice.find("delta");
        if (delta == choice.end()) return;
        if (!delta->is_object()) { fail("invalid_response"); return; }
        const auto append = [&](const char* field, std::string& value) {
            const auto found = delta->find(field);
            if (found == delta->end() || found->is_null()) return;
            if (!found->is_string()) { fail("invalid_response"); return; }
            value += found->get_ref<const std::string&>();
        };
        append("content", m_result.content);
        if (delta->contains("reasoning_content")) append("reasoning_content", m_result.reasoning);
        else append("reasoning", m_result.reasoning);
        const auto calls = delta->find("tool_calls");
        if (calls == delta->end() || calls->is_null()) return;
        if (!calls->is_array()) { fail("invalid_response"); return; }
        for (const auto& call : *calls) {
            if (!call.is_object()) { fail("invalid_response"); return; }
            const auto index = call.find("index");
            if (index == call.end() || !index->is_number_integer()) { fail("invalid_response"); return; }
            const auto slotIndex = index->get<int64_t>();
            if (slotIndex < 0 || slotIndex >= 128) { fail("invalid_response"); return; }
            while (m_result.toolCalls.size() <= static_cast<size_t>(slotIndex)) m_result.toolCalls.push_back(nlohmann::json::object());
            auto& slot = m_result.toolCalls[static_cast<size_t>(slotIndex)];
            slot["type"] = "function";
            if (const auto id = call.find("id"); id != call.end() && !id->is_null()) {
                if (!id->is_string()) { fail("invalid_response"); return; }
                slot["id"] = *id;
            }
            const auto function = call.find("function");
            if (function == call.end()) continue;
            if (!function->is_object()) { fail("invalid_response"); return; }
            if (!slot.contains("function")) slot["function"] = nlohmann::json::object();
            for (const char* field : {"name", "arguments"}) {
                const auto value = function->find(field);
                if (value == function->end() || value->is_null()) continue;
                if (!value->is_string()) { fail("invalid_response"); return; }
                if (field[0] == 'n') slot["function"][field] = slot["function"].value(field, std::string()) + value->get_ref<const std::string&>();
                else slot["function"][field] = slot["function"].value(field, std::string()) + value->get_ref<const std::string&>();
            }
        }
    }
};

// One instance per HTTP attempt. Input is an append-only SSE snapshot, or
// empty when a round is discarded. Never emit more than 20 updates/sec.
class AiPreviewUpdates {
public:
    using Clock = std::chrono::steady_clock;

    std::optional<std::string_view> next(std::string_view preview, Clock::time_point now)
    {
        if (preview.size() == m_size) return std::nullopt;
        if (m_size != 0 && !preview.empty() && now - m_last < std::chrono::milliseconds(50))
            return std::nullopt;
        m_size = preview.size();
        m_last = now;
        return preview;
    }

private:
    size_t m_size = 0;
    Clock::time_point m_last{};
};

} // namespace ccgsl
