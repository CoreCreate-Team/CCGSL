#pragma once

// 控制台文本按行切分 + 回车语义(W52 单一来源)。
//
// 为什么:ServerCommandPage 有两处逐字相同的切行循环 —— AppendText(实时追加)
// 与 ColorModeToggle_Changed(切换显示风格时重放缓冲区),规则改一次要同步两处。
// 这里把规则收成一份(ConsoleLineAssembler),两处都用它。
//
// 为什么是"回车语义"而不只是"按 \n 切行"(生产反馈:「终端里打指令发送,
// 输出区回显的指令首字母重复」):
//   ConPTY 把**键入的那行指令**回显到输出流时,不是一次写成,而是
//   「先写首字符 → 发 '\r' 回到行首 → 再写整行」这种"重绘"形状(与进度条同形)。
//   旧规则只认 '\n' 分行、把裸 '\r' 原样留在行内容里 ⇒ 屏幕上渲染成
//   `ssay hi`(首字符来自重绘前那一笔,后面又跟着整行),也就是用户看到的现象。
//   真终端里 '\r' 的含义是"光标回行首,后续字符**覆盖**本行":
//     "s" + '\r' + "say hi"  →  可见内容 "say hi"(不是 "ssay hi")。
//   这里的 ConsoleLineAssembler 就是这条最小模型(顺带把 `\r` 重绘的进度条
//   也从"越堆越长"变成"原地覆盖")。
//
// 包含方式:只依赖 <cstddef>/<string>(不用 <functional> —— 回调是模板参数,
// 免得为一行切分把 std::function 拉进来)。
// 纯 std::wstring 逻辑(不碰 WinUI),所以无头自测可以直接断言它。
// **必须在文件作用域包含**(不要放进 `namespace winrt::CCGSL::implementation` 里):
// 否则会在该命名空间内声明嵌套的 ccgsl,遮蔽同 TU 后续所有 `ccgsl::xxx`
// (与 BuildListRender.h 同一个坑,实测)。

#include <cstddef>
#include <string>

namespace ccgsl::ui {

// 控制台一行的最小模型(纯逻辑):
//   '\n' → 把当前行交给 onLine,行清空、光标回 0;
//   '\r' → 光标回 0(行内容保留:后续字符覆盖,短写不回退已有尾部 —— 终端语义);
//   '\b' → 光标左移一格(不擦字符,等下一笔覆盖);
//   其它 → 写在光标处(覆盖或追加),光标右移。
// 单行长度上限是内存闸门(终端本来就会折行),超限先交行再继续。
class ConsoleLineAssembler
{
public:
    static constexpr size_t kMaxLine = 64 * 1024;

    template <typename OnLine>
    void feed(const std::wstring& text, OnLine&& onLine)
    {
        for (const wchar_t ch : text) {
            if (ch == L'\r') {
                m_col = 0;
                continue;
            }
            if (ch == L'\n') {
                onLine(m_line);
                m_line.clear();
                m_col = 0;
                continue;
            }
            if (ch == L'\b') {
                if (m_col > 0) {
                    --m_col;
                }
                continue;
            }
            if (m_col < m_line.size()) {
                m_line[m_col] = ch;
            } else {
                m_line.push_back(ch);
            }
            ++m_col;
            if (m_line.size() >= kMaxLine) {
                onLine(m_line);
                m_line.clear();
                m_col = 0;
            }
        }
    }

    // 当前未成行的**可见**内容(交出去渲染用的残余)。
    const std::wstring& pending() const { return m_line; }
    // 光标列(仅自测/诊断用)。
    size_t column() const { return m_col; }
    void reset()
    {
        m_line.clear();
        m_col = 0;
    }

private:
    std::wstring m_line;
    size_t m_col = 0;
};

// 一次性切分(重放整段缓冲区用):把 text 里每个完整行交给 onLine,
// 返回最后一个 '\n' 之后没成行的残余。空行也会交给 onLine(空行也要占一行)。
// 实时追加路径**不要**用它 —— 它每次调用都从"光标在行尾"开始,
// 跨调用的 '\r' 覆盖会丢(要跨调用保持光标就用 ConsoleLineAssembler 成员)。
template <typename OnLine>
inline std::wstring forEachConsoleLine(const std::wstring& text, OnLine&& onLine)
{
    ConsoleLineAssembler oneShot;
    oneShot.feed(text, onLine);
    return oneShot.pending();
}

// 控制台诊断日志闸门(B7/F-532 单一来源 + 每页一份)。
//
// 为什么:ServerCommandPage::AppendColoredLine 原来用**函数内** `static int
// s_lineCounter` 当闸门 —— 成员函数里的函数局部 static 是**进程级**共享状态,
// 不是本页状态。应用会给每台服务器开一个 ServerCommandPage,所有实例共用同一个
// 计数,而计数只增不减:任何一页渲染满 200 行之后,其余页面的 console: 诊断
// 日志全部静默停止("谁先打开谁把额度用光")。
//
// 现在闸门是每页一份(调用方持有 ConsoleLogGate 成员),语义与原来逐行相同:
//   if (gate.beforeLine())  → 记录 "console: line <gate.lines> ..."
//   gate.noteLineAdvanced();
//   if (gate.afterLine())   → 记录 "console: appended <gate.lines - 1>"
// 边界也和原来一致:第 200 行(下标 199)只记录前半条,后半条不再记录。
//
// 包含方式与 forEachConsoleLine 相同:纯逻辑、无 include、必须文件作用域包含。
struct ConsoleLogGate {
    static constexpr int kBudget = 200; // 每页最多记录的诊断行数
    int lines = 0;                      // 已处理行数(与原来的 s_lineCounter 同义)

    // 处理本行**之前**是否记录(原来:`s_lineCounter < 200`)。
    bool beforeLine() const { return lines < kBudget; }
    // 行数推进一(原来:`++s_lineCounter`)。
    void noteLineAdvanced() { ++lines; }
    // 处理本行**之后**是否记录(原来用自增后的值判:`s_lineCounter < 200`)。
    bool afterLine() const { return lines < kBudget; }
};

} // namespace ccgsl::ui
