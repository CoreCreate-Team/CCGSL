/*
 * CCGSL - CoreCreateGameServerLauncher
 * OpenAI-compatible chat completions client (WinRT HttpClient).
 * Used by the "AI 服务器助手" settings card ("测试连接" ping test).
 */
#pragma once

#include <functional>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace ccgsl {

class CCGSLAiClient
{
public:
    static CCGSLAiClient &instance();

    // 与实际对话共用 API 地址规则；单次测试总计最多 45 秒。
    void test(const std::string &baseUrl, const std::string &apiKey,
              const std::string &model);

    // 回调(camelCase 信号名 + Callback;后台线程触发)
    void setTestFinishedCallback(std::function<void(uint64_t, bool, const std::string &)> cb)
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        ++m_generation;
        m_testFinishedCb = std::move(cb);
    }
    bool isTestCurrent(uint64_t generation) const { return generation == m_generation.load(); }

private:
    CCGSLAiClient() = default;

    void post(const std::string &baseUrl, const std::string &apiKey, const std::string &model,
              const std::string &prompt, const std::string &userContent, int maxTokens,
              uint64_t generation);

    void emitTestFinished(uint64_t generation, bool ok, const std::string &error)
    {
        std::function<void(uint64_t, bool, const std::string&)> callback;
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            if (generation != m_generation.load()) return;
            callback = m_testFinishedCb;
        }
        if (callback) callback(generation, ok, error);
    }

    std::mutex m_callbackMutex;
    std::atomic<uint64_t> m_generation{0};
    std::function<void(uint64_t, bool, const std::string &)> m_testFinishedCb;
};

} // namespace ccgsl
