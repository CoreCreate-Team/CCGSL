#include "pch.h"
#include "CCGSLAiClient.h"
#include "CCGSLAiTransport.h"

#include "CCGSLCommon.h"
#include "CCGSLConfigManager.h"
#include "CCGSLJsonSafe.h"
#include "CCGSLThreading.h"
#include "CCGSLLocalAgent.h"
#include "CCGSLI18n.h"

#include <cctype>
#include <chrono>
#include <thread>
#include <vector>

namespace ccgsl {

CCGSLAiClient &CCGSLAiClient::instance()
{
    static CCGSLAiClient client;
    return client;
}

void CCGSLAiClient::test(const std::string &baseUrl, const std::string &apiKey,
                         const std::string &model)
{
    post(baseUrl, apiKey, model, std::string(), "ping", 8, ++m_generation);
}

void CCGSLAiClient::post(const std::string &baseUrl, const std::string &apiKey, const std::string &model,
                         const std::string &prompt, const std::string &userContent, int maxTokens,
                         uint64_t generation)
{
    const std::string url = aiChatCompletionsUrl(baseUrl);
    if (url.empty()) {
        emitTestFinished(generation, false, wideToUtf8(trs(L"AI 服务地址无效，请检查设置中的 API 地址。")));
        return;
    }
    const std::string apiKeyTrimmed = trim(apiKey);

    json messages = json::array();
    if (!prompt.empty()) {
        messages.push_back(json{{"role", "system"}, {"content", prompt}});
    }
    messages.push_back(json{{"role", "user"}, {"content", userContent}});

    const json body{
        {"model", trim(model)},
        {"messages", messages},
        {"max_tokens", maxTokens},
        {"temperature", 0},
    };

    runDetached([this, url, apiKeyTrimmed, body, generation]() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        // 所有成败路径统一经 emitTestFinished 回调。
        const auto emitFinish = [this, generation](bool ok, const std::string& err) {
            emitTestFinished(generation, ok, err.empty() ? err
                : wideToUtf8(trs(utf8ToWide(err).c_str())));
        };
        try {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
            const auto waitUntil = [&deadline](auto& operation) {
                const auto remaining = deadline - std::chrono::steady_clock::now();
                if (remaining <= std::chrono::steady_clock::duration::zero()) {
                    operation.Cancel();
                    return false;
                }
                const auto waitBudget = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
                if (operation.wait_for(waitBudget) == winrt::Windows::Foundation::AsyncStatus::Started) {
                    operation.Cancel();
                    return false;
                }
                return true;
            };
            winrt::Windows::Web::Http::HttpClient client;
            winrt::Windows::Web::Http::HttpRequestMessage msg;
            msg.Method(winrt::Windows::Web::Http::HttpMethod::Post());
            msg.RequestUri(winrt::Windows::Foundation::Uri(utf8ToWide(url)));
            if (!apiKeyTrimmed.empty()) {
                msg.Headers().Append(L"Authorization", utf8ToWide("Bearer " + apiKeyTrimmed));
            }
            winrt::Windows::Web::Http::HttpStringContent content(
                utf8ToWide(body.dump()),
                winrt::Windows::Storage::Streams::UnicodeEncoding::Utf8,
                L"application/json");
            msg.Content(content);
            auto send = client.SendRequestAsync(msg, winrt::Windows::Web::Http::HttpCompletionOption::ResponseHeadersRead);
            if (!waitUntil(send)) { emitFinish(false, "连接测试超时，请检查网络或稍后重试。"); return; }
            const auto response = send.GetResults();
            auto open = response.Content().ReadAsInputStreamAsync();
            if (!waitUntil(open)) { emitFinish(false, "连接测试超时，请检查网络或稍后重试。"); return; }
            const auto stream = open.GetResults();
            std::string dataStr;
            constexpr size_t maxResponse = 1u << 20;
            for (;;) {
                winrt::Windows::Storage::Streams::Buffer buffer(65536);
                auto read = stream.ReadAsync(buffer, buffer.Capacity(),
                    winrt::Windows::Storage::Streams::InputStreamOptions::Partial);
                if (!waitUntil(read)) { emitFinish(false, "连接测试超时，请检查网络或稍后重试。"); return; }
                const auto chunk = read.GetResults();
                const auto size = chunk.Length();
                if (size == 0) break;
                if (size > maxResponse - dataStr.size()) {
                    emitFinish(false, "AI 服务返回异常，请稍后重试或检查服务商设置。");
                    return;
                }
                std::vector<uint8_t> bytes(size);
                winrt::Windows::Storage::Streams::DataReader::FromBuffer(chunk).ReadBytes(bytes);
                dataStr.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            }

            json obj;
            bool parsed = false;
            try {
                obj = json::parse(dataStr);
                parsed = obj.is_object();
            } catch (...) {
            }

            if (!response.IsSuccessStatusCode()
                || (parsed && obj.contains("error") && !obj["error"].is_null())) {
                emitFinish(false, aiUserMessageKeyForApiFailure(aiFailureCodeFromBody(dataStr),
                    static_cast<int>(response.StatusCode()), false));
                return;
            }
            if (!parsed || ccgsl::jget(obj, "choices", json::array()).empty()) {
                emitFinish(false, "服务端返回空响应");
                return;
            }
            const json choices = ccgsl::jget(obj, "choices", json::array());
            if (!(choices.is_array() && !choices.empty() && choices[0].is_object())) {
                emitFinish(false, "服务端返回异常");
                return;
            }
            const json message = ccgsl::jget(choices[0], "message", json::object());
            const json contentJson = message.is_object()
                ? ccgsl::jget(message, "content", json())
                : json();
            const json reasoning = message.is_object() ? jget(message, "reasoning_content", json()) : json();
            if (!contentJson.is_string() && !reasoning.is_string()) {
                emitFinish(false, "服务端返回无内容");
                return;
            }
            emitFinish(true, std::string());
        } catch (const winrt::hresult_error&) {
            emitFinish(false, aiUserMessageKeyForApiFailure("", 0, false));
        } catch (const std::exception&) {
            emitFinish(false, "AI 服务返回异常，请稍后重试或检查服务商设置。");
        } catch (...) {
            emitFinish(false, "AI 服务返回异常，请稍后重试或检查服务商设置。");
        }
    });
}

} // namespace ccgsl
