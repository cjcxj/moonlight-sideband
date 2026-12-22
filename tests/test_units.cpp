/**
 * 与平台无关的纯逻辑单元测试
 *
 * 只覆盖不依赖 Windows API 的部分：JSON 字段读取、协议包构造。
 * 这两块是最容易出"静默错误"的地方 —— 解析错一个字段不会崩，
 * 只会让功能诡异地不工作，而它们又完全不需要真机就能验证。
 *
 * 构建：
 *   cmake -S . -B build -DSIDEBAND_BUILD_TESTS=ON
 *   cmake --build build --target sideband_tests
 */

#include "Json.hpp"
#include "SidebandProtocol.hpp"
#include "MouseModeLogic.hpp"
#include "TouchpadLogic.hpp"
#include "cursor/CaretLogic.hpp"

#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        ++g_checks;                                                        \
        if (!(cond)) {                                                     \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);  \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

#define CHECK_EQ_STR(actual, expected)                                     \
    do {                                                                   \
        ++g_checks;                                                        \
        std::string a_ = (actual);                                         \
        std::string e_ = (expected);                                       \
        if (a_ != e_) {                                                    \
            std::printf("  FAIL %s:%d  got \"%s\", want \"%s\"\n",         \
                        __FILE__, __LINE__, a_.c_str(), e_.c_str());       \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

#define CHECK_EQ_INT(actual, expected)                                     \
    do {                                                                   \
        ++g_checks;                                                        \
        long long a_ = (long long)(actual);                                \
        long long e_ = (long long)(expected);                              \
        if (a_ != e_) {                                                    \
            std::printf("  FAIL %s:%d  got %lld, want %lld\n",             \
                        __FILE__, __LINE__, a_, e_);                       \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

static void TestJsonBasics()
{
    std::printf("Json 基本读取\n");

    const std::string j = R"({"display_id":"\\\\.\\DISPLAY1#4352","w":2560,"h":1440,"refresh":59})";

    // 反转义后应还原成真实的 GDI 名 + targetId
    CHECK_EQ_STR(Json::GetString(j, "display_id"), "\\\\.\\DISPLAY1#4352");
    CHECK_EQ_INT(Json::GetInt(j, "w"), 2560);
    CHECK_EQ_INT(Json::GetInt(j, "h"), 1440);
    CHECK_EQ_INT(Json::GetInt(j, "refresh"), 59);

    // 缺失字段走默认值
    CHECK_EQ_INT(Json::GetInt(j, "scale", -1), -1);
    CHECK_EQ_STR(Json::GetString(j, "nope", "fallback"), "fallback");

    bool found = true;
    Json::GetInt(j, "nope", 0, &found);
    CHECK(!found);

    Json::GetInt(j, "w", 0, &found);
    CHECK(found);
}

static void TestJsonKeyInsideValue()
{
    std::printf("Json 值内部出现键名时仍应定位到真正的键\n");

    // 说明：旧的 find("\"key\"") 实现在这几种情况下其实也能给出正确答案 ——
    // 因为 JSON 转义会把值内部的引号写成 \"，字面量 "key" 反而不会出现。
    // 这里保留为回归用例：新实现是结构化扫描而非字符串查找，行为不应退化。
    const std::string j =
        R"({"msg":"display_id: missing","display_id":"REAL","w":100})";
    CHECK_EQ_STR(Json::GetString(j, "display_id"), "REAL");
    CHECK_EQ_INT(Json::GetInt(j, "w"), 100);

    // 值里带转义引号也不能干扰后续字段定位
    const std::string j2 = R"({"name":"He said \"w\":9999 loudly","w":7})";
    CHECK_EQ_INT(Json::GetInt(j2, "w"), 7);
    CHECK_EQ_STR(Json::GetString(j2, "name"), "He said \"w\":9999 loudly");

    // 键出现在数组元素里（是值而非键）
    const std::string j3 = R"({"tags":["w","h"],"w":42})";
    CHECK_EQ_INT(Json::GetInt(j3, "w"), 42);
}

static void TestJsonNumbers()
{
    std::printf("Json 数字边界\n");

    CHECK_EQ_INT(Json::GetInt(R"({"v":-1500})", "v"), -1500);
    CHECK_EQ_INT(Json::GetInt(R"({ "v" : 25 })", "v"), 25);   // 冒号周围空白
    CHECK_EQ_INT(Json::GetInt(R"({"v":0})", "v", -7), 0);

    // 溢出必须退回默认值，而不是回绕成一个看起来合理的垃圾数。
    // 这是相对旧实现的**实质性**修复：旧版直接 v = v*10 + d 累加到 int，
    // 有符号溢出是未定义行为，实测会返回 276447231 这种值 ——
    // 如果它落在 DISPLAY_MODE_SET 的 w/h 上，就是一次莫名其妙的分辨率设置。
    CHECK_EQ_INT(Json::GetInt(R"({"v":99999999999999})", "v", -1), -1);
    CHECK_EQ_INT(Json::GetInt(R"({"v":-99999999999999})", "v", -1), -1);
    CHECK_EQ_INT(Json::GetInt(R"({"v":2147483648})", "v", -1), -1);   // INT_MAX+1
    CHECK_EQ_INT(Json::GetInt(R"({"v":2147483647})", "v", -1), 2147483647);

    // 非数字
    CHECK_EQ_INT(Json::GetInt(R"({"v":"abc"})", "v", -1), -1);

    // 布尔
    CHECK(Json::GetBool(R"({"ok":true})", "ok") == true);
    CHECK(Json::GetBool(R"({"ok":false})", "ok", true) == false);

    // found：区分"键不存在"与"值为 false"。AUDIO_MUTE_SET 靠它把
    // {"device_id":"x"} 判成 invalid_payload，而不是当成"取消静音"执行下去。
    bool found = true;
    CHECK(Json::GetBool(R"({"muted":false})", "muted", true, &found) == false && found);
    found = true;
    CHECK(Json::GetBool(R"({"device_id":"x"})", "muted", true, &found) == true && !found);
    found = true;
    CHECK(Json::GetBool(R"({"muted":"false"})", "muted", false, &found) == false && !found);

    // 值内部出现的键名不能被当成键（音频端点 ID 里就是大括号+点号这种形状）
    CHECK_EQ_STR(Json::GetString(R"({"msg":"device_id bad","device_id":"{0.0.0.00000000}.{ab}"})",
                                 "device_id"),
                 "{0.0.0.00000000}.{ab}");
    CHECK_EQ_INT(Json::GetInt(R"({"name":"volume 3","volume":70})", "volume"), 70);
}

static void TestJsonEscape()
{
    std::printf("Json 转义与往返\n");

    CHECK_EQ_STR(Json::Escape("a\"b"), "a\\\"b");
    CHECK_EQ_STR(Json::Escape("C:\\path"), "C:\\\\path");
    CHECK_EQ_STR(Json::Escape("line\n"), "line\\n");

    // Escape -> 解析 应还原原文（含 Windows GDI 设备名这种反斜杠密集的情况）
    const std::string raw = "\\\\.\\DISPLAY1#4353";
    const std::string doc = "{\"id\":\"" + Json::Escape(raw) + "\"}";
    CHECK_EQ_STR(Json::GetString(doc, "id"), raw);

    const std::string weird = "quote\" back\\ tab\t";
    const std::string doc2 = "{\"k\":\"" + Json::Escape(weird) + "\"}";
    CHECK_EQ_STR(Json::GetString(doc2, "k"), weird);
}

static void TestJsonMalformed()
{
    std::printf("Json 畸形输入不应崩溃\n");

    CHECK_EQ_STR(Json::GetString("", "k", "d"), "d");
    CHECK_EQ_STR(Json::GetString("{", "k", "d"), "d");
    CHECK_EQ_STR(Json::GetString(R"({"k":)", "k", "d"), "d");
    CHECK_EQ_STR(Json::GetString(R"({"unterminated)", "k", "d"), "d");
    CHECK_EQ_STR(Json::GetString(R"({"k":"unterminated)", "k", "d"), "d");
    CHECK_EQ_INT(Json::GetInt(R"({"k":)", "k", -1), -1);
    // 反斜杠结尾截断
    CHECK_EQ_STR(Json::GetString("{\"k\":\"abc\\", "k", "d"), "d");
}

static uint32_t ReadU32(const std::vector<uint8_t> &b, size_t off)
{
    uint32_t v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}

static void TestProtocolPackets()
{
    std::printf("协议包构造\n");

    using namespace SidebandProtocol;

    // 控制指令包: [BodyLen][Hash][CmdID][ReqID][PayloadLen][Payload]
    const std::string payload = R"({"token":"abc"})";
    std::vector<uint8_t> p(payload.begin(), payload.end());
    auto pkt = BuildCommandPacket(Cmd::AUTH_REQ, 77, p);

    CHECK_EQ_INT(pkt.size(), 4 + COMMAND_HEADER_SIZE + payload.size());
    CHECK_EQ_INT(ReadU32(pkt, 0), COMMAND_HEADER_SIZE + payload.size());
    CHECK_EQ_INT(ReadU32(pkt, 4), MAGIC_HASH);
    CHECK_EQ_INT(ReadU32(pkt, 8), Cmd::AUTH_REQ);
    CHECK_EQ_INT(ReadU32(pkt, 12), 77);
    CHECK_EQ_INT(ReadU32(pkt, 16), payload.size());
    CHECK(std::memcmp(pkt.data() + 20, payload.data(), payload.size()) == 0);

    // 声明长度必须与实际 body 自洽，否则接收端会丢弃整包
    CHECK_EQ_INT(ReadU32(pkt, 0), pkt.size() - 4);

    // 空 payload
    auto hb = BuildCommandPacket(Cmd::HEARTBEAT, 1, nullptr, 0);
    CHECK_EQ_INT(hb.size(), 4 + COMMAND_HEADER_SIZE);
    CHECK_EQ_INT(ReadU32(hb, 16), 0);

    // 光标全量包
    std::vector<uint8_t> png = {1, 2, 3, 4, 5};
    auto cur = BuildCursorPacket(0xDEADBEEF, 3, 4, 1, 0, png);
    CHECK_EQ_INT(cur.size(), 4 + CURSOR_HEADER_SIZE + png.size());
    CHECK_EQ_INT(ReadU32(cur, 0), CURSOR_HEADER_SIZE + png.size());
    CHECK_EQ_INT(ReadU32(cur, 4), 0xDEADBEEF);

    // 缓存命中短包：只有头，没有 PNG
    auto cached = BuildCachedCursorPacket(0xDEADBEEF, 3, 4, 1, 0);
    CHECK_EQ_INT(cached.size(), 4 + CURSOR_HEADER_SIZE);
    CHECK_EQ_INT(ReadU32(cached, 0), CURSOR_HEADER_SIZE);

    // 老格式文本光标包必须恰好 24 字节，否则老客户端会解析错位
    auto txt = BuildTextCursorPacket(5000);
    CHECK_EQ_INT(txt.size(), TEXT_CURSOR_PACKET_SIZE);
    CHECK_EQ_INT(ReadU32(txt, 4), MAGIC_HASH);
    CHECK_EQ_INT(ReadU32(txt, 8), 2);
    CHECK_EQ_INT(ReadU32(txt, 12), 5000);
    // 包尾两个保留字段：老语义保持 0/0（默认参数），不破坏老客户端
    CHECK_EQ_INT(ReadU32(txt, 16), 0);
    CHECK_EQ_INT(ReadU32(txt, 20), 0);

    // 新语义：保留字段填插入符高度 + 来源标记，包长与老格式一致
    auto txt2 = BuildTextCursorPacket(1234, 22, CARET_SOURCE_WIN32);
    CHECK_EQ_INT(txt2.size(), TEXT_CURSOR_PACKET_SIZE);
    CHECK_EQ_INT(ReadU32(txt2, 16), 22);
    CHECK_EQ_INT(ReadU32(txt2, 20), CARET_SOURCE_WIN32);
}

static void TestAuthPayloadRoundTrip()
{
    std::printf("认证负载往返\n");

    // 服务端读 token 用的正是 Json::GetString，这里确认含特殊字符的令牌也没问题
    const std::string token = "a1b2c3d4e5f60718";
    const std::string doc = "{\"token\":\"" + Json::Escape(token) + "\"}";
    CHECK_EQ_STR(Json::GetString(doc, "token"), token);

    // 缺 token 字段时应得到空串（服务端据此判定失败）
    CHECK_EQ_STR(Json::GetString(R"({"nope":1})", "token"), "");
}

static void TestCaretSanityAndClassFilters()
{
    std::printf("Caret 假光标过滤与窗口类名分类\n");

    using namespace Caret;
    CHECK(IsBrowserOrWebViewClass(L"Chrome_WidgetWin_1"));
    CHECK(IsBrowserOrWebViewClass(L"Chrome_RenderWidgetHostHWND"));
    CHECK(IsBrowserOrWebViewClass(L"MozillaWindowClass"));
    CHECK(IsKnownSelfDrawnHostClass(L"Qt5152QWindowIcon"));
    CHECK(IsKnownSelfDrawnHostClass(L"UnityWndClass"));
    CHECK(IsScintillaClass(L"Scintilla"));
    CHECK(IsClassicEditClass(L"RICHEDIT50W"));

    // 惰性无障碍树唤醒范围：浏览器/WebView 之外还含 Qt 宿主（Qt 不主动建 UIA 树）
    CHECK(IsLazyAccessibilityClass(L"Qt5152QWindowIcon"));
    CHECK(IsLazyAccessibilityClass(L"Chrome_WidgetWin_1"));
    CHECK(!IsLazyAccessibilityClass(L"Edit"));
    CHECK(!IsLazyAccessibilityClass(L"WindowsForms10.EDIT.app12"));

    // EM_POSFROMCHAR 可问坐标的控件类：标准 Edit / RichEdit 变体 / WinForms 子类化 EDIT
    CHECK(IsEditMessageHostClass(L"Edit"));
    CHECK(IsEditMessageHostClass(L"RICHEDIT50W"));
    CHECK(IsEditMessageHostClass(L"RichEdit50W"));
    CHECK(IsEditMessageHostClass(L"WindowsForms10.EDIT.app12"));
    CHECK(!IsEditMessageHostClass(L"ComboLBox"));          // 列表框，不认 EM_POSFROMCHAR
    CHECK(!IsEditMessageHostClass(L"WindowsForms10.STATIC.app12"));
    CHECK(!IsEditMessageHostClass(L"Chrome_WidgetWin_1"));
    CHECK(IsWindowsTerminalClass(L"CASCADIA_HOSTING_WINDOW_CLASS"));
    CHECK(!IsBrowserOrWebViewClass(L"Notepad"));

    const PixelRect client{0, 0, 1200, 800};

    // 1x1 占位哑光标（在 0,0 附近）必须被过滤
    CHECK(IsDummyWin32Caret(PixelRect{0, 0, 1, 1}, client, false));
    CHECK(IsDummyWin32Caret(PixelRect{2, 2, 3, 5}, client, false));

    // 自绘宿主里的 (0,0) 2x16 小光标也应判定为哑光标
    CHECK(IsDummyWin32Caret(PixelRect{0, 0, 2, 16}, client, true));

    // 正常文本插入符（比如 2x20，即使在 (0, 200) 或正常输入区）必须放行
    CHECK(!IsDummyWin32Caret(PixelRect{100, 200, 102, 220}, client, false));
    // 零宽高行矩形（如部分控件）也要放行
    CHECK(!IsDummyWin32Caret(PixelRect{50, 100, 50, 120}, client, false));
    // 超出窗口可视客户区纵向范围的异常坐标必须过滤
    CHECK(IsDummyWin32Caret(PixelRect{50, 900, 52, 920}, client, false));

    // 屏幕/窗口范围校验
    const PixelRect win{100, 100, 1100, 900};
    const PixelRect mon{0, 0, 2560, 1440};
    CHECK(IsCaretRectReasonable(PixelRect{200, 300, 202, 322}, win, mon, false));
    CHECK(!IsCaretRectReasonable(PixelRect{200, 1500, 202, 1522}, win, mon, false));
    CHECK(!IsCaretRectReasonable(PixelRect{200, 300, 202, 302}, win, mon, false)); // 太矮
    // IME 锚点允许落在紧凑窗口底边下方一定范围内（常规光标准则不允许）
    CHECK(!IsCaretRectReasonable(PixelRect{200, 980, 202, 1004}, win, mon, false, false));
    CHECK(IsCaretRectReasonable(PixelRect{200, 980, 202, 1004}, win, mon, false, true));
}

static void TestWin32BlinkGrace()
{
    std::printf("Win32 闪烁暗灭期宽限状态机\n");

    using namespace Caret;
    Win32BlinkTracker tracker;
    const PixelRect client{0, 0, 800, 600};
    const PixelRect caretRc{120, 200, 122, 220};
    PixelRect out{};

    // 亮起期命中
    CHECK(tracker.Evaluate(true, 100, 101, 102, caretRc, client, false, 1000, 800, false, out));
    CHECK_EQ_INT(out.bottom, 220);

    // 暗灭期但在 800ms 宽限内，且三句柄一致 -> 保持有效
    CHECK(tracker.Evaluate(false, 100, 101, 102, caretRc, client, false, 1500, 800, false, out));
    CHECK_EQ_INT(out.bottom, 220);

    // 焦点窗口切换 -> 即使在宽限时间内也立刻失效
    CHECK(!tracker.Evaluate(false, 100, 999, 102, caretRc, client, false, 1600, 800, false, out));

    // 超出宽限时间 -> 失效
    CHECK(tracker.Evaluate(true, 100, 101, 102, caretRc, client, false, 2000, 800, false, out));
    CHECK(!tracker.Evaluate(false, 100, 101, 102, caretRc, client, false, 2900, 800, false, out));
}

static void TestNewlineAndAffinityCache()
{
    std::printf("行尾换行调整与亲和度/熔断缓存\n");

    using namespace Caret;
    PixelRect newLine{};
    // 前字符是 '\n' -> 光标应该落在下一行左缘
    CHECK(AdjustLineEndAfterNewline(PixelRect{300, 100, 310, 124}, 40, true, L'\n', newLine));
    CHECK_EQ_INT(newLine.top, 124);
    CHECK_EQ_INT(newLine.bottom, 148);
    CHECK_EQ_INT(newLine.left, 40);

    // 非换行符不应触发换行调整
    CHECK(!AdjustLineEndAfterNewline(PixelRect{300, 100, 310, 124}, 40, true, L'a', newLine));

    CaretAffinityCache cache;
    auto &e = cache.GetOrCreate(CaretAffinityCache::Key{1234, 5678, L"Chrome_WidgetWin_1"});
    CaretAffinityCache::RecordSuccess(e, ProviderId::UIA);
    CHECK(e.hasPreferred);
    CHECK(e.preferred == ProviderId::UIA);

    // 连续 3 次硬失败触发 2000ms 冷却并清除偏好
    CaretAffinityCache::RecordHardFailure(e, ProviderId::UIA, 1000, 3, 2000);
    CHECK(!CaretAffinityCache::IsInCooldown(e, ProviderId::UIA, 1000));
    CaretAffinityCache::RecordHardFailure(e, ProviderId::UIA, 1100, 3, 2000);
    CaretAffinityCache::RecordHardFailure(e, ProviderId::UIA, 1200, 3, 2000);
    CHECK(CaretAffinityCache::IsInCooldown(e, ProviderId::UIA, 2000));
    CHECK(!CaretAffinityCache::IsInCooldown(e, ProviderId::UIA, 3201));
    CHECK(!e.hasPreferred);

    // 合理性复核失败只冷却，不永久拉黑：过窗后必须重新可用（单帧滚动/动画不该杀掉精确路径）
    CaretAffinityCache::RecordSanityMiss(e, ProviderId::Win32, 5000, 2000);
    CHECK(CaretAffinityCache::IsInCooldown(e, ProviderId::Win32, 6000));
    CHECK(!CaretAffinityCache::IsInCooldown(e, ProviderId::Win32, 7001));

    // 冷却期间又取到一次合法坐标 -> 立即解除冷却
    CaretAffinityCache::RecordSanityMiss(e, ProviderId::Win32, 8000, 2000);
    CaretAffinityCache::RecordSuccess(e, ProviderId::Win32);
    CHECK(!CaretAffinityCache::IsInCooldown(e, ProviderId::Win32, 8500));
}

static void TestCaretPublishAndProtocol()
{
    std::printf("显示器 YPercent 换算、节流与扩展协议\n");

    using namespace Caret;
    using namespace SidebandProtocol;

    // 副屏（y: 1440..2880，高 1440），底边在 2160 -> 恰好 5000 (50.00%)
    const PixelRect mon2{0, 1440, 2560, 2880};
    CHECK_EQ_INT(ComputeMonitorPercent(2160, mon2.top, mon2.Height()), 5000);

    CaretOptions opts;
    opts.allowImeFallback = true;
    opts.allowControlBoxForLegacy = false;

    CaretPublishTracker pub;
    CaretResult r;
    r.valid = true;
    r.rect = PixelRect{500, 2136, 502, 2160};
    r.controlRect = PixelRect{400, 2120, 900, 2180};
    r.hasControlRect = true;
    r.source = CARET_SOURCE_UIA;
    r.confidence = CaretConfidence::Exact;

    auto d1 = pub.Evaluate(r, mon2, false, opts);
    CHECK(d1.sendLegacy);
    CHECK_EQ_INT(d1.legacy.yPercent, 5000);
    CHECK_EQ_INT(d1.legacy.height, 24);
    CHECK_EQ_INT(d1.legacy.source, CARET_SOURCE_UIA);
    CHECK(d1.sendExt);
    CHECK_EQ_INT(d1.extY, 5000);

    // 1px 微小抖动（在 0.15% 死区内）不应触发广播
    r.rect.bottom = 2161;
    auto d2 = pub.Evaluate(r, mon2, false, opts);
    CHECK(!d2.sendLegacy);
    CHECK(!d2.sendExt);

    // 仅有 ControlBox 时：默认开启透传（覆盖 PasswordBox / Avalonia TextBox 等单行控件）
    CaretResult box;
    box.valid = true;
    box.rect = PixelRect{400, 2120, 900, 2180};
    box.controlRect = box.rect;
    box.hasControlRect = true;
    box.isPassword = true;
    box.source = CARET_SOURCE_CONTROL_BOX;
    box.confidence = CaretConfidence::Estimated;

    CaretOptions optsBoxOn = opts;
    optsBoxOn.allowControlBoxForLegacy = true;
    auto d3On = pub.Evaluate(box, mon2, false, optsBoxOn);
    CHECK(d3On.sendLegacy);
    CHECK_EQ_INT(d3On.legacy.yPercent, ComputeMonitorPercent(2180, mon2.top, mon2.Height()));
    CHECK_EQ_INT(d3On.legacy.source, CARET_SOURCE_CONTROL_BOX);

    // 当显式关闭老客户端 ControlBox 时：老协议拦截为 -1，扩展协议仍下发 Estimated
    pub.Reset();
    pub.Evaluate(r, mon2, false, opts);
    auto d3 = pub.Evaluate(box, mon2, false, opts);
    CHECK(d3.sendLegacy);
    CHECK_EQ_INT(d3.legacy.yPercent, -1);
    CHECK(d3.sendExt);
    CHECK_EQ_INT(d3.extY, ComputeMonitorPercent(2180, mon2.top, mon2.Height()));

    std::string extJson = BuildTextCursorExtJson(box, d3.extY, d3.extX, d3.extCtrlBottom);
    CHECK_EQ_INT(Json::GetInt(extJson, "src"), CARET_SOURCE_CONTROL_BOX);
    CHECK_EQ_INT(Json::GetInt(extJson, "conf"), static_cast<int>(CaretConfidence::Estimated));
    CHECK(Json::GetBool(extJson, "comp", true) == false);
    CHECK(Json::GetBool(extJson, "pwd", false) == true);

    // HELLO 能力协商字段解析
    CHECK(Json::GetBool(R"({"proto_ver":1,"caret_ext":true})", "caret_ext", false) == true);
    CHECK(Json::GetBool(R"({"proto_ver":1})", "caret_ext", false) == false);
}

static void TestUiaFocusResolutionAndValidationBounds()
{
    using namespace Caret;

    // Avalonia 类名归入自绘宿主与懒加载无障碍唤醒集合
    CHECK(IsLazyAccessibilityClass(L"Avalonia-abc123"));
    CHECK(IsKnownSelfDrawnHostClass(L"Avalonia-abc123"));

    // 内部 Text / 无 Pattern 的 Custom 应触发向上查 1 层父控件
    CHECK(ShouldProbeUiaParent(UiaIds::Text, false, false, false, false));
    CHECK(!ShouldProbeUiaParent(UiaIds::Text, false, true, false, false));
    CHECK(ShouldProbeUiaParent(UiaIds::Custom, false, false, false, false));
    CHECK(!ShouldProbeUiaParent(UiaIds::Custom, true, false, false, false));
    CHECK(!ShouldProbeUiaParent(UiaIds::Edit, false, false, false, false));

    // 容器（Window / Pane / 无 Pattern 的 Custom）应触发向下找聚焦输入子节点
    CHECK(ShouldSearchUiaFocusedDescendant(UiaIds::Window, false, false, false, false));
    CHECK(ShouldSearchUiaFocusedDescendant(UiaIds::Pane, false, false, false, false));
    CHECK(ShouldSearchUiaFocusedDescendant(UiaIds::Custom, false, false, false, false));
    CHECK(!ShouldSearchUiaFocusedDescendant(UiaIds::Custom, true, false, false, false));
    CHECK(!ShouldSearchUiaFocusedDescendant(UiaIds::Edit, false, false, false, false));

    // ControlBox 类型判定
    CHECK(IsUiaEditableControlBoxType(UiaIds::Edit, false, false, true, false, false, false));
    CHECK(!IsUiaEditableControlBoxType(UiaIds::Edit, false, false, false, false, false, false));
    CHECK(IsUiaEditableControlBoxType(UiaIds::Custom, false, false, true, true, false, false));
    CHECK(IsUiaEditableControlBoxType(UiaIds::Custom, false, false, true, false, true, false));
    CHECK(!IsUiaEditableControlBoxType(UiaIds::Custom, true, false, true, true, false, false));
    CHECK(!IsUiaEditableControlBoxType(UiaIds::Custom, false, true, true, true, false, false));

    // 1x1 helper focusWindowRect 不得把有效前景窗口矩形盖掉
    PixelRect tinyHelper{0, 0, 1, 1};
    PixelRect fgRect{200, 150, 900, 750};
    PixelRect boxRect{350, 420, 720, 452};
    PixelRect chosen = SelectValidationWindowBound(tinyHelper, fgRect, boxRect);
    CHECK(chosen.left == fgRect.left && chosen.top == fgRect.top &&
          chosen.right == fgRect.right && chosen.bottom == fgRect.bottom);

    // 若 focusWindowRect 与 candidate 不相交而 fgRect 包含 candidate，应回退 fgRect
    PixelRect subPane{210, 160, 400, 300};
    chosen = SelectValidationWindowBound(subPane, fgRect, boxRect);
    CHECK(chosen.left == fgRect.left && chosen.top == fgRect.top &&
          chosen.right == fgRect.right && chosen.bottom == fgRect.bottom);
}

static void TestCandidateWindowRectValidation()
{
    using namespace Caret;

    // 过小窗口（如隐藏占位/1x1）拒绝
    CHECK(!IsCandidateWindowRectValid(PixelRect{100, 100, 110, 120}, 1920, 1080));
    CHECK(!IsCandidateWindowRectValid(PixelRect{100, 100, 300, 110}, 1920, 1080));

    // 全屏 TextInputHost CoreWindow 透明覆盖层必须拒绝
    CHECK(!IsCandidateWindowRectValid(PixelRect{0, 0, 1920, 1080}, 1920, 1080));
    CHECK(!IsCandidateWindowRectValid(PixelRect{0, 0, 2560, 1440}, 2560, 1440));

    // 过高窗口（如表情面板/虚拟键盘）拒绝
    CHECK(!IsCandidateWindowRectValid(PixelRect{400, 300, 900, 820}, 1920, 1080));

    // Win11 7 候选高 DPI 横条（宽度 > 900px，之前被硬编码 >900 误杀）必须放行
    CHECK(IsCandidateWindowRectValid(PixelRect{200, 180, 1180, 236}, 1920, 1080));
    CHECK(IsCandidateWindowRectValid(PixelRect{350, 420, 1630, 484}, 2560, 1440));

    // PixelRect CenterX/CenterY 一致性检查
    PixelRect r{100, 200, 300, 260};
    CHECK(r.CenterX() == 200);
    CHECK(r.CenterY() == 230);
}

static void TestMouseModeLogic()
{
    using namespace MouseModeLogic;

    std::printf("鼠标绝对/相对模式判定\n");

    // 桌面常规状态 -> 绝对
    {
        Decision d = Decide({});
        CHECK(d.mode == Mode::Absolute);
        CHECK(d.reason == Reason::None);
        CHECK_EQ_STR(ModeName(d.mode), "absolute");
        CHECK_EQ_STR(ReasonName(d.reason), "desktop");
    }

    // 光标可见且未被裁剪 -> 绝对，即使 QUNS 报全屏（任务视图/游戏内菜单误报）
    {
        Signals s;
        s.cursorStateKnown = true;
        s.fullscreenApp = true;
        Decision d = Decide(s);
        CHECK(d.mode == Mode::Absolute);
        CHECK(d.reason == Reason::None);
        CHECK_EQ_STR(ModeName(d.mode), "absolute");
        CHECK_EQ_STR(ReasonName(d.reason), "desktop");
    }

    // 光标状态读不到时，全屏标志才作数
    {
        Signals s;
        s.fullscreenApp = true;
        Decision d = Decide(s);
        CHECK(d.mode == Mode::Relative);
        CHECK(d.reason == Reason::Fullscreen);
        CHECK_EQ_STR(ModeName(d.mode), "relative");
        CHECK_EQ_STR(ReasonName(d.reason), "fullscreen");
    }

    // 全屏应用隐藏光标 -> 相对（游戏捕获指针的典型行为）
    {
        Signals s;
        s.cursorStateKnown = true;
        s.fullscreenApp = true;
        s.cursorHidden = true;
        Decision d = Decide(s);
        CHECK(d.mode == Mode::Relative);
        CHECK(d.reason == Reason::CursorHidden);
        CHECK_EQ_STR(ReasonName(d.reason), "cursor_hidden");
    }

    // 非全屏环境隐藏光标（Windows"键入时隐藏指针"）-> 绝对，不能暂停本地光标
    {
        Signals s;
        s.cursorStateKnown = true;
        s.cursorHidden = true;
        Decision d = Decide(s);
        CHECK(d.mode == Mode::Absolute);
        CHECK(d.reason == Reason::None);
    }

    // 光标裁剪 -> 相对，不需要全屏（窗口化游戏锁指针）
    {
        Signals s;
        s.cursorStateKnown = true;
        s.cursorClipped = true;
        Decision d = Decide(s);
        CHECK(d.mode == Mode::Relative);
        CHECK(d.reason == Reason::CursorClipped);
        CHECK_EQ_STR(ReasonName(d.reason), "cursor_clipped");
    }

    // 非全屏隐藏 + 裁剪 -> 仍是相对（裁剪优先）
    {
        Signals s;
        s.cursorStateKnown = true;
        s.cursorHidden = true;
        s.cursorClipped = true;
        CHECK(Decide(s).reason == Reason::CursorClipped);
    }

    // 窗口化 3D 游戏：光标隐藏 + 指针被限制在前台窗口内 -> 相对。
    // 原因复用 cursor_clipped，客户端枚举与协议不变。
    {
        Signals s;
        s.cursorStateKnown = true;
        s.cursorHidden = true;
        s.cursorCapturedWindow = true;
        Decision d = Decide(s);
        CHECK(d.mode == Mode::Relative);
        CHECK(d.reason == Reason::CursorClipped);
        CHECK_EQ_STR(ReasonName(d.reason), "cursor_clipped");
    }

    // 同样的窗口捕获证据但光标可见（拖动窗口/滚动条）-> 绝对，不能误切
    {
        Signals s;
        s.cursorStateKnown = true;
        s.cursorCapturedWindow = true;
        Decision d = Decide(s);
        CHECK(d.mode == Mode::Absolute);
        CHECK(d.reason == Reason::None);
    }

    // 光标状态未知时窗口捕获不算数（该信号以"光标隐藏"为前提）
    {
        Signals s;
        s.cursorCapturedWindow = true;
        CHECK(Decide(s).mode == Mode::Absolute);
    }

    // 优先级：全屏+隐藏 > 窗口捕获
    {
        Signals s;
        s.cursorStateKnown = true;
        s.cursorHidden = true;
        s.fullscreenApp = true;
        s.cursorCapturedWindow = true;
        CHECK(Decide(s).reason == Reason::CursorHidden);
    }

    // 优先级：全屏+隐藏 > 裁剪 > 全屏兜底
    {
        Signals s;
        s.cursorStateKnown = true;
        s.fullscreenApp = true;
        s.cursorHidden = true;
        s.cursorClipped = true;
        CHECK(Decide(s).reason == Reason::CursorHidden);
    }
    {
        Signals s;
        s.cursorStateKnown = true;
        s.fullscreenApp = true;
        s.cursorClipped = true;
        CHECK(Decide(s).reason == Reason::CursorClipped);
    }

    // 裁剪阈值：全屏/只差任务栏不算裁剪，明显更小才算
    CHECK(!IsClipSignificantlySmaller(1920, 1080, 1920, 1080));
    CHECK(!IsClipSignificantlySmaller(1920, 1040, 1920, 1080));  // 96% 面积
    CHECK(!IsClipSignificantlySmaller(1900, 1080, 1920, 1080));  // 98.9%
    CHECK(IsClipSignificantlySmaller(1280, 720, 1920, 1080));    // 44%
    CHECK(IsClipSignificantlySmaller(1500, 900, 1920, 1080));    // 65%
    CHECK(!IsClipSignificantlySmaller(0, 0, 1920, 1080));
    CHECK(!IsClipSignificantlySmaller(-1, 720, 1920, 1080));
    CHECK(!IsClipSignificantlySmaller(1280, 720, 0, 1080));
}

static void TestMouseModeDebouncer()
{
    using namespace MouseModeLogic;

    std::printf("鼠标模式推送去抖\n");

    using Clock = Debouncer::Clock;
    using std::chrono::milliseconds;
    const auto t0 = Clock::time_point{} + std::chrono::hours(1);
    constexpr int kAbs = (int)Mode::Absolute;
    constexpr int kRel = (int)Mode::Relative;

    // 尚未推送过：也要等确认窗口（40ms），force 立即推
    {
        Debouncer d;
        CHECK(!d.Update(t0, kAbs, false, false));
        CHECK(!d.Update(t0 + milliseconds(20), kAbs, false, false));
        CHECK(d.Update(t0 + milliseconds(50), kAbs, false, false));
        CHECK(d.pushedMode == kAbs);
    }
    {
        Debouncer d;
        CHECK(d.Update(t0, kRel, false, true));
        CHECK(d.pushedMode == kRel);
        // 相同模式不再重复推送
        CHECK(!d.Update(t0 + milliseconds(5000), kRel, false, false));
    }

    // 前台变化是强证据：40ms 确认
    {
        Debouncer d;
        CHECK(d.Update(t0, kAbs, false, true));
        CHECK(!d.Update(t0 + milliseconds(1000), kRel, true, false));
        CHECK(!d.Update(t0 + milliseconds(1020), kRel, false, false)); // 20ms
        CHECK(d.Update(t0 + milliseconds(1050), kRel, false, false));  // 50ms（前台窗口期内仍按强证据）
        CHECK(d.pushedMode == kRel);
    }

    // 进入捕获（绝对 -> 相对）：60ms（一个采样节拍）即可
    {
        Debouncer d;
        CHECK(d.Update(t0, kAbs, false, true));
        CHECK(!d.Update(t0 + milliseconds(10000), kRel, false, false)); // 等前台窗口期过去
        CHECK(!d.Update(t0 + milliseconds(10040), kRel, false, false)); // 40ms
        CHECK(d.Update(t0 + milliseconds(10070), kRel, false, false));  // 70ms
    }

    // 短促闪动（40ms 周期交替）达不到确认时长，永远不切
    {
        Debouncer d;
        CHECK(d.Update(t0, kRel, false, true)); // 游戏内相对
        bool everPushed = false;
        for (int i = 1; i <= 50 && !everPushed; ++i)
        {
            const int mode = (i % 2 == 1) ? kAbs : kRel;
            const auto base = t0 + milliseconds(i * 40);
            for (int step = 0; step < 2; ++step)
            {
                if (d.Update(base + milliseconds(step * 20), mode, false, false))
                    everPushed = true;
            }
        }
        CHECK(!everPushed);
        CHECK(d.pushedMode == kRel);
    }

    // 游戏 UI 解锁（真实状态）：约 60ms 就在下一个采样节拍跟随到绝对
    {
        Debouncer d;
        CHECK(d.Update(t0, kRel, false, true));
        bool pushed = false;
        int pushedAtStep = -1;
        for (int step = 1; step <= 10 && !pushed; ++step)
        {
            pushed = d.Update(t0 + milliseconds(step * 20), kAbs, false, false);
            if (pushed)
                pushedAtStep = step;
        }
        CHECK(pushed);
        CHECK(d.pushedMode == kAbs);
        CHECK(pushedAtStep * 20 >= 60); // 不早于确认窗口
        CHECK(pushedAtStep * 20 <= 80); // 一个采样节拍内
    }

    // 解锁后重新捕获（相对）：同样 60ms 内跟随回来
    {
        Debouncer d;
        CHECK(d.Update(t0, kAbs, false, true));
        bool pushed = false;
        int pushedAtStep = -1;
        for (int step = 1; step <= 10 && !pushed; ++step)
        {
            pushed = d.Update(t0 + milliseconds(step * 20), kRel, false, false);
            if (pushed)
                pushedAtStep = step;
        }
        CHECK(pushed);
        CHECK(pushedAtStep * 20 >= 60);
        CHECK(pushedAtStep * 20 <= 80);
    }
}

static void TestTouchpadLogicConstantsAndSizes()
{
    using namespace TouchpadLogic;
    using namespace SidebandProtocol;

    std::printf("触控板事件常量、PT_TOUCHPAD 标志与物理尺寸换算\n");

    // 协议指令 ID
    CHECK_EQ_INT(Cmd::TOUCHPAD_FRAME, 40);
    CHECK_EQ_INT(Cmd::TOUCHPAD_CANCEL_ALL, 41);
    CHECK_EQ_INT(Cmd::TOUCHPAD_SETTINGS_OPEN, 42);

    // Moonlight 兼容事件常量
    CHECK_EQ_INT(LI_TOUCH_EVENT_DOWN, 1);
    CHECK_EQ_INT(LI_TOUCH_EVENT_UP, 2);
    CHECK_EQ_INT(LI_TOUCH_EVENT_MOVE, 3);
    CHECK_EQ_INT(LI_TOUCH_EVENT_HOVER, 4);
    CHECK_EQ_INT(LI_TOUCH_EVENT_CANCEL, 5);
    CHECK_EQ_INT(LI_TOUCH_EVENT_CANCEL_ALL, 6);
    CHECK_EQ_INT(LI_TOUCH_EVENT_HOVER_LEAVE, 7);
    CHECK_EQ_INT(LI_TOUCH_EVENT_BUTTON_ONLY, 8);

    // Win32 PT_TOUCHPAD 标志常量（与 <windows.h> ABI 值锁定）
    static_assert(POINTER_FLAG_INRANGE == 0x2u, "INRANGE");
    static_assert(POINTER_FLAG_INCONTACT == 0x4u, "INCONTACT");
    static_assert(POINTER_FLAG_FIRSTBUTTON == 0x10u, "FIRSTBUTTON");
    static_assert(POINTER_FLAG_PRIMARY == 0x2000u, "PRIMARY");
    static_assert(POINTER_FLAG_CONFIDENCE == 0x4000u, "CONFIDENCE");
    static_assert(POINTER_FLAG_CANCELED == 0x8000u, "CANCELED");
    static_assert(PT_TOUCHPAD_FLAG_ACTIVE == 0x4006u, "ACTIVE");
    static_assert(PT_TOUCHPAD_FLAG_END == 0x4000u, "END");
    static_assert(PT_TOUCHPAD_FLAG_REJECT == 0x0006u, "REJECT");
    static_assert(PT_TOUCHPAD_FLAG_CANCEL == 0x8000u, "CANCEL");
    static_assert(PT_TOUCHPAD_FLAG_ACTIVE ==
                      (POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_CONFIDENCE),
                  "ACTIVE combination");
    static_assert(PT_TOUCHPAD_FLAG_REJECT ==
                      (POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT),
                  "REJECT combination");
    static_assert(PT_TOUCHPAD_FLAG_CANCEL == POINTER_FLAG_CANCELED,
                  "CANCEL combination");

    CHECK_EQ_INT(POINTER_FLAG_INRANGE, 0x2);
    CHECK_EQ_INT(POINTER_FLAG_INCONTACT, 0x4);
    CHECK_EQ_INT(POINTER_FLAG_FIRSTBUTTON, 0x10);
    CHECK_EQ_INT(POINTER_FLAG_PRIMARY, 0x2000);
    CHECK_EQ_INT(POINTER_FLAG_CONFIDENCE, 0x4000);
    CHECK_EQ_INT(POINTER_FLAG_CANCELED, 0x8000);
    CHECK_EQ_INT(PT_TOUCHPAD_FLAG_ACTIVE, 0x4006);
    CHECK_EQ_INT(PT_TOUCHPAD_FLAG_END, 0x4000);
    CHECK_EQ_INT(PT_TOUCHPAD_FLAG_REJECT, 0x0006);
    CHECK_EQ_INT(PT_TOUCHPAD_FLAG_CANCEL, 0x8000);

    // 物理尺寸夹逼 40..200 mm；0 使用 fallback
    CHECK_EQ_INT(ClampTouchpadSizeMm(0, 120), 120);
    CHECK_EQ_INT(ClampTouchpadSizeMm(0, 70), 70);
    CHECK_EQ_INT(ClampTouchpadSizeMm(39, 120), 40);
    CHECK_EQ_INT(ClampTouchpadSizeMm(40, 120), 40);
    CHECK_EQ_INT(ClampTouchpadSizeMm(150, 120), 150);
    CHECK_EQ_INT(ClampTouchpadSizeMm(200, 120), 200);
    CHECK_EQ_INT(ClampTouchpadSizeMm(201, 120), 200);
    CHECK_EQ_INT(ClampTouchpadSizeMm(65535, 120), 200);
    CHECK_EQ_INT(ClampTouchpadSizeMm(0, 0), 40);

    // HIMETRIC：mm * 100，范围 4000..20000
    CHECK_EQ_INT(MmToHimetric(0), 4000);
    CHECK_EQ_INT(MmToHimetric(10), 4000);
    CHECK_EQ_INT(MmToHimetric(40), 4000);
    CHECK_EQ_INT(MmToHimetric(120), 12000);
    CHECK_EQ_INT(MmToHimetric(200), 20000);
    CHECK_EQ_INT(MmToHimetric(250), 20000);
}

namespace {

struct TouchpadTestContact
{
    uint8_t eventType;
    uint32_t pointerId;
    float x;
    float y;
    float pressure;
};

void AppendU16LE(std::vector<uint8_t> &b, uint16_t v)
{
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void AppendU32LE(std::vector<uint8_t> &b, uint32_t v)
{
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void AppendF32LE(std::vector<uint8_t> &b, float v)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    AppendU32LE(b, bits);
}

std::vector<uint8_t> BuildTouchpadFrameBytes(uint8_t count, uint8_t buttonState,
                                             uint16_t widthMm, uint16_t heightMm,
                                             uint16_t reserved,
                                             const std::vector<TouchpadTestContact> &contacts)
{
    std::vector<uint8_t> b;
    b.push_back(count);
    b.push_back(buttonState);
    AppendU16LE(b, widthMm);
    AppendU16LE(b, heightMm);
    AppendU16LE(b, reserved);
    for (const TouchpadTestContact &c : contacts)
    {
        b.push_back(c.eventType);
        b.push_back(0xAA); // pad[0]
        b.push_back(0xBB); // pad[1]
        b.push_back(0xCC); // pad[2]
        AppendU32LE(b, c.pointerId);
        AppendF32LE(b, c.x);
        AppendF32LE(b, c.y);
        AppendF32LE(b, c.pressure);
    }
    return b;
}

bool NearlyEqual(float a, float b)
{
    float diff = a - b;
    if (diff < 0)
        diff = -diff;
    return diff < 1e-4f;
}

} // namespace

static void TestTouchpadFrameParsing()
{
    using namespace TouchpadLogic;

    std::printf("TOUCHPAD_FRAME 小端解析与校验\n");

    // 0 触点合法帧
    {
        auto bytes = BuildTouchpadFrameBytes(0, 0, 120, 70, 0, {});
        TouchpadFrame frame;
        CHECK(ParseTouchpadFrame(bytes.data(), bytes.size(), frame));
        CHECK_EQ_INT(frame.count, 0);
        CHECK_EQ_INT(frame.buttonState, 0);
        CHECK_EQ_INT(frame.widthMm, 120);
        CHECK_EQ_INT(frame.heightMm, 70);
        CHECK_EQ_INT(frame.reserved, 0);
    }

    // 1 触点合法帧（小端 header + contact 字段）
    {
        auto bytes = BuildTouchpadFrameBytes(
            1, 1, 150, 90, 0xABCD,
            {TouchpadTestContact{LI_TOUCH_EVENT_DOWN, 0x11223344u, 0.25f, 0.75f, 0.5f}});
        CHECK_EQ_INT(bytes.size(), 8 + 20);
        TouchpadFrame frame;
        CHECK(ParseTouchpadFrame(bytes.data(), bytes.size(), frame));
        CHECK_EQ_INT(frame.count, 1);
        CHECK_EQ_INT(frame.buttonState, 1);
        CHECK_EQ_INT(frame.widthMm, 150);
        CHECK_EQ_INT(frame.heightMm, 90);
        CHECK_EQ_INT(frame.reserved, 0xABCD);
        CHECK_EQ_INT(frame.contacts[0].eventType, LI_TOUCH_EVENT_DOWN);
        CHECK_EQ_INT(frame.contacts[0].pointerId, 0x11223344u);
        CHECK(NearlyEqual(frame.contacts[0].x, 0.25f));
        CHECK(NearlyEqual(frame.contacts[0].y, 0.75f));
        CHECK(NearlyEqual(frame.contacts[0].pressure, 0.5f));
    }

    // 5 触点合法帧 + x/y/pressure 越界夹逼到 [0,1]
    {
        std::vector<TouchpadTestContact> contacts = {
            {LI_TOUCH_EVENT_DOWN, 0u, -0.5f, 1.5f, 2.0f},
            {LI_TOUCH_EVENT_MOVE, 1u, 0.0f, 0.0f, 0.0f},
            {LI_TOUCH_EVENT_MOVE, 2u, 1.0f, 1.0f, 1.0f},
            {LI_TOUCH_EVENT_HOVER, 3u, 0.5f, 0.25f, -1.0f},
            {LI_TOUCH_EVENT_UP, 4u, 0.125f, 0.875f, 0.75f},
        };
        auto bytes = BuildTouchpadFrameBytes(5, 0, 200, 40, 0, contacts);
        CHECK_EQ_INT(bytes.size(), 8 + 20 * 5);
        TouchpadFrame frame;
        CHECK(ParseTouchpadFrame(bytes.data(), bytes.size(), frame));
        CHECK_EQ_INT(frame.count, 5);
        CHECK_EQ_INT(frame.widthMm, 200);
        CHECK_EQ_INT(frame.heightMm, 40);
        CHECK_EQ_INT(frame.contacts[0].pointerId, 0u);
        CHECK(NearlyEqual(frame.contacts[0].x, 0.0f));
        CHECK(NearlyEqual(frame.contacts[0].y, 1.0f));
        CHECK(NearlyEqual(frame.contacts[0].pressure, 1.0f));
        CHECK_EQ_INT(frame.contacts[1].pointerId, 1u);
        CHECK_EQ_INT(frame.contacts[4].eventType, LI_TOUCH_EVENT_UP);
        CHECK_EQ_INT(frame.contacts[4].pointerId, 4u);
        CHECK(NearlyEqual(frame.contacts[3].x, 0.5f));
        CHECK(NearlyEqual(frame.contacts[3].y, 0.25f));
        CHECK(NearlyEqual(frame.contacts[3].pressure, 0.0f));
        CHECK(NearlyEqual(frame.contacts[4].pressure, 0.75f));
    }

    // 非法长度 / 超 5 触点
    {
        TouchpadFrame frame;
        frame.count = 77;
        auto bytes0 = BuildTouchpadFrameBytes(0, 0, 120, 70, 0, {});
        CHECK(!ParseTouchpadFrame(nullptr, bytes0.size(), frame));
        CHECK(!ParseTouchpadFrame(bytes0.data(), 0, frame));
        CHECK(!ParseTouchpadFrame(bytes0.data(), 7, frame));
        CHECK(!ParseTouchpadFrame(bytes0.data(), bytes0.size() - 1, frame));
        // count=1 但缺少 contact 数据
        auto oneHeader = BuildTouchpadFrameBytes(1, 0, 120, 70, 0, {});
        CHECK(!ParseTouchpadFrame(oneHeader.data(), 8, frame));
        CHECK(!ParseTouchpadFrame(oneHeader.data(), oneHeader.size(), frame));
        // count=0 但多出 20 字节
        auto extra = BuildTouchpadFrameBytes(0, 0, 120, 70, 0, {});
        extra.insert(extra.end(), 20, 0);
        CHECK(!ParseTouchpadFrame(extra.data(), extra.size(), frame));
        // count=6 超过最大 5 触点
        auto six = BuildTouchpadFrameBytes(6, 0, 120, 70, 0, {});
        six.resize(8 + 20 * 6, 0);
        CHECK(!ParseTouchpadFrame(six.data(), six.size(), frame));
        // 失败不得改写 out
        CHECK_EQ_INT(frame.count, 77);
    }

    // NaN / Inf 拒绝
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        TouchpadFrame frame;

        auto badX = BuildTouchpadFrameBytes(
            1, 0, 120, 70, 0,
            {TouchpadTestContact{LI_TOUCH_EVENT_DOWN, 1u, nan, 0.5f, 0.5f}});
        CHECK(!ParseTouchpadFrame(badX.data(), badX.size(), frame));

        auto badY = BuildTouchpadFrameBytes(
            1, 0, 120, 70, 0,
            {TouchpadTestContact{LI_TOUCH_EVENT_DOWN, 1u, 0.5f, inf, 0.5f}});
        CHECK(!ParseTouchpadFrame(badY.data(), badY.size(), frame));

        auto badPressure = BuildTouchpadFrameBytes(
            1, 0, 120, 70, 0,
            {TouchpadTestContact{LI_TOUCH_EVENT_DOWN, 1u, 0.5f, 0.5f, -inf}});
        CHECK(!ParseTouchpadFrame(badPressure.data(), badPressure.size(), frame));
    }
}

int main()
{
    std::printf("=== moonlight-sideband 单元测试 ===\n");

    TestJsonBasics();
    TestJsonKeyInsideValue();
    TestJsonNumbers();
    TestJsonEscape();
    TestJsonMalformed();
    TestProtocolPackets();
    TestAuthPayloadRoundTrip();
    TestCaretSanityAndClassFilters();
    TestWin32BlinkGrace();
    TestNewlineAndAffinityCache();
    TestCaretPublishAndProtocol();
    TestUiaFocusResolutionAndValidationBounds();
    TestCandidateWindowRectValidation();
    TestMouseModeLogic();
    TestMouseModeDebouncer();
    TestTouchpadLogicConstantsAndSizes();
    TestTouchpadFrameParsing();

    std::printf("=== %d 项检查, %d 项失败 ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
