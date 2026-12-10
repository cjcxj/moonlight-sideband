#include "MouseModeModule.hpp"

#include "Logger.hpp"
#include "Win32Util.hpp"

#include <shellapi.h>

#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <string>

namespace
{
// 兜底轮询周期。切换速度主要由 RequestImmediateProbe() 的事件唤醒保证
//（前台变化、鼠标活动都会立即唤醒采样），但游戏的解锁/锁定常在输入事件
// 之后几十毫秒才发生，钩子第一次探到的还是旧状态；100ms 的兜底采样保证
// 这种"迟到的反应"也能在下一拍被补到，而不是等 250ms。
constexpr auto kPollInterval = std::chrono::milliseconds(100);

// 事件唤醒的最小间隔。低级鼠标钩子每次移动都会触发，不设限会把监控线程
// 推到每秒上千次唤醒；50ms（20Hz）足以让 60ms 确认窗在一两个事件节拍内
// 闭合，又不会让采样线程空转。
constexpr int64_t kProbeWakeThrottleMs = 50;

// 新客户端连接后等待 HELLO 能力声明的时间。
constexpr auto kInitialPushDelay = std::chrono::seconds(1);

// 窗口所属进程的 exe 文件名（不含路径）。查询失败返回空串。
std::wstring ProcessExeName(HWND hwnd)
{
    wchar_t exe[MAX_PATH] = {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid)
    {
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc)
        {
            DWORD len = (DWORD)(sizeof(exe) / sizeof(exe[0]));
            if (QueryFullProcessImageNameW(hProc, 0, exe, &len))
            {
                if (len < (DWORD)(sizeof(exe) / sizeof(exe[0])))
                    exe[len] = L'\0';
                else
                    exe[sizeof(exe) / sizeof(exe[0]) - 1] = L'\0';
            }
            else
            {
                exe[0] = L'\0';
            }
            CloseHandle(hProc);
        }
    }

    const wchar_t *base = wcsrchr(exe, L'\\');
    return base ? base + 1 : exe;
}

std::string WindowTag(HWND hwnd)
{
    if (!hwnd)
        return "<无前台窗口>";

    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    return Win32Util::WideToUtf8(ProcessExeName(hwnd)) + "|" +
           Win32Util::WideToUtf8(cls);
}

// 矩形在容差内相等。坐标都在屏幕物理像素下比较，只容忍 1-2px 的边框/
// DPI 舍入；再放宽就会把"窗口 vs 显示器只差几个像素"的全屏/窗口化
// 分界也吞掉。
bool RectsNearlyEqual(const RECT &a, const RECT &b)
{
    constexpr LONG kTolerance = 2;
    return std::abs(a.left - b.left) <= kTolerance &&
           std::abs(a.top - b.top) <= kTolerance &&
           std::abs(a.right - b.right) <= kTolerance &&
           std::abs(a.bottom - b.bottom) <= kTolerance;
}

// 前台窗口的客户区（屏幕坐标）。
bool ClientScreenRect(HWND hwnd, RECT *out)
{
    RECT client = {};
    if (!GetClientRect(hwnd, &client))
        return false;

    POINT topLeft = {client.left, client.top};
    if (!ClientToScreen(hwnd, &topLeft))
        return false;

    out->left = topLeft.x;
    out->top = topLeft.y;
    out->right = topLeft.x + (client.right - client.left);
    out->bottom = topLeft.y + (client.bottom - client.top);
    return true;
}

// ClipCursor 是否把指针限制在前台窗口内：裁剪矩形落在客户区或整窗上
//（不同引擎写法不同），且窗口本身不是满屏。满屏窗口（无边框全屏）
// 交给全屏判定，不能算"窗口捕获"。
bool ClipConfinesToWindow(HWND fg, const RECT &clip, const RECT &monitor)
{
    if (RectsNearlyEqual(clip, monitor))
        return false;

    RECT client = {};
    if (!ClientScreenRect(fg, &client))
        return false;
    if (RectsNearlyEqual(client, monitor))
        return false;

    if (RectsNearlyEqual(clip, client))
        return true;

    RECT window = {};
    if (!GetWindowRect(fg, &window))
        return false;
    return RectsNearlyEqual(clip, window);
}

// 前台线程是否持有鼠标捕获（SetCapture）。窗口拖动/滚动条拖动也会持有，
// 调用方只在光标隐藏时才把它当游戏证据。
bool ForegroundThreadHoldsCapture(HWND fg)
{
    const DWORD threadId = GetWindowThreadProcessId(fg, nullptr);
    if (threadId == 0)
        return false;

    GUITHREADINFO info = {};
    info.cbSize = sizeof(info);
    if (!GetGUIThreadInfo(threadId, &info) || info.hwndCapture == nullptr)
        return false;

    // 捕获窗口可能是前台窗口的子孙（渲染子窗口），也可能是前台窗口拥有的
    // 弹出窗口：GA_ROOT 覆盖前者，GA_ROOTOWNER 沿 owner 链覆盖后者。
    return info.hwndCapture == fg ||
           GetAncestor(info.hwndCapture, GA_ROOT) == fg ||
           GetAncestor(info.hwndCapture, GA_ROOTOWNER) == fg;
}
} // namespace

MouseModeModule::MouseModeModule(SidebandServer &server)
    : m_server(server)
{
}

MouseModeModule::~MouseModeModule()
{
    Stop();
}

bool MouseModeModule::Start()
{
    if (m_monitorThread.joinable())
        return true;

    m_exit = false;
    m_monitorThread = std::thread([this] { MonitorLoop(); });

    Logger::Get().Info("MouseModeModule: 已启动 (绝对/相对模式建议)");
    return true;
}

void MouseModeModule::Stop()
{
    m_exit = true;
    {
        std::lock_guard<std::mutex> l(m_wakeMutex);
        m_wakeRequested = true;
    }
    m_wakeCv.notify_all();

    if (m_monitorThread.joinable())
    {
        m_monitorThread.join();
        Logger::Get().Info("MouseModeModule: 已停止");
    }
}

void MouseModeModule::OnClientConnected(SidebandSession &)
{
    RequestInitialPush();
}

void MouseModeModule::RequestInitialPush()
{
    {
        std::lock_guard<std::mutex> l(m_wakeMutex);
        m_initialPushPending = true;
        m_initialPushDeadline = std::chrono::steady_clock::now() + kInitialPushDelay;
        m_wakeRequested = true;
    }
    m_wakeCv.notify_one();
}

void MouseModeModule::RequestImmediateProbe()
{
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    const int64_t lastMs = m_lastProbeWakeMs.load(std::memory_order_relaxed);
    if (nowMs - lastMs < kProbeWakeThrottleMs)
        return;
    m_lastProbeWakeMs.store(nowMs, std::memory_order_relaxed);

    // 没有客户端时建议没人消费，让低频轮询兜底即可，不必跟着输入事件醒。
    if (!m_server.HasClients())
        return;

    {
        std::lock_guard<std::mutex> l(m_wakeMutex);
        m_wakeRequested = true;
    }
    m_wakeCv.notify_one();
}

bool MouseModeModule::IsDesktopShellWindow(HWND hwnd)
{
    wchar_t cls[64] = {};
    if (GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0]))))
    {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0)
        {
            return true;
        }
    }

    // Win11 的任务视图（Win+Tab）等 shell 表面是 explorer 托管的 XAML 岛
    //（XamlExplorerHostIslandWindow）。盖在全屏游戏上时 QUNS 仍是 BUSY，
    // 只按窗口类排除会把它误判成"全屏应用"，手机端于是在切换窗口时继续
    // 发相对增量、点不中目标。类名随系统版本变，按进程名认更稳。
    const std::wstring exe = ProcessExeName(hwnd);
    return lstrcmpiW(exe.c_str(), L"explorer.exe") == 0 ||
           lstrcmpiW(exe.c_str(), L"ShellExperienceHost.exe") == 0 ||
           lstrcmpiW(exe.c_str(), L"StartMenuExperienceHost.exe") == 0 ||
           lstrcmpiW(exe.c_str(), L"SearchHost.exe") == 0;
}

MouseModeLogic::Signals MouseModeModule::ProbeSignals(std::string *outFgTag,
                                                      std::string *outDetail)
{
    MouseModeLogic::Signals signals;

    HWND fg = GetForegroundWindow();
    if (outFgTag)
        *outFgTag = WindowTag(fg);
    if (outDetail)
        outDetail->clear();

    // 没有前台窗口（锁屏 / UAC 安全桌面）或前台就是桌面/shell 表面
    //（桌面、任务栏、任务视图、开始菜单）：没有"应用捕获指针"这回事，
    // 保持绝对模式。
    if (!fg || IsDesktopShellWindow(fg))
        return signals;

    // 1. 光标可见性（最高优先级：用户看得到光标时，全屏标志不能把模式拉回相对）
    CURSORINFO ci = {};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci))
    {
        signals.cursorStateKnown = true;
        signals.cursorHidden = (ci.flags & CURSOR_SHOWING) == 0;
    }

    // 2. 前台所在显示器 + ClipCursor 裁剪
    RECT monitor = {};
    const HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    const bool hasMonitor = mon && GetMonitorInfoW(mon, &mi);
    if (hasMonitor)
        monitor = mi.rcMonitor;

    RECT clip = {};
    const bool hasClip = GetClipCursor(&clip) != FALSE;
    if (hasClip && hasMonitor)
    {
        signals.cursorClipped = MouseModeLogic::IsClipSignificantlySmaller(
            (int64_t)clip.right - clip.left,
            (int64_t)clip.bottom - clip.top,
            (int64_t)monitor.right - monitor.left,
            (int64_t)monitor.bottom - monitor.top);
        if (signals.cursorClipped && outDetail)
            *outDetail = "clip";

        // 3. 窗口化 3D 游戏：大窗口（客户区接近满屏）里 ClipCursor 到窗口，
        //    面积阈值判不出来，按"限制在前台窗口内"再认一次。
        //    只在光标隐藏时采信，光标可见时拖动窗口也会出现类似状态。
        if (!signals.cursorClipped && signals.cursorHidden &&
            ClipConfinesToWindow(fg, clip, monitor))
        {
            signals.cursorCapturedWindow = true;
            if (outDetail && outDetail->empty())
                *outDetail = "clip-window";
        }
    }

    // 4. 另一种窗口化捕获：只 SetCapture、不调 ClipCursor 的引擎。
    if (!signals.cursorCapturedWindow && signals.cursorHidden &&
        ForegroundThreadHoldsCapture(fg))
    {
        signals.cursorCapturedWindow = true;
        if (outDetail && outDetail->empty())
            *outDetail = "setcapture";
    }

    // 5. 光标隐藏时要结合全屏状态区分"游戏捕获指针"与桌面"键入时隐藏指针"；
    //    光标状态读不到时则作为兜底。光标可见且可信时跳过这次 shell 调用。
    if (signals.cursorHidden || !signals.cursorStateKnown)
    {
        QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
        if (SUCCEEDED(SHQueryUserNotificationState(&quns)))
        {
            signals.fullscreenApp = (quns == QUNS_BUSY ||
                                     quns == QUNS_RUNNING_D3D_FULL_SCREEN);
        }
    }

    return signals;
}

void MouseModeModule::MonitorLoop()
{
    // clip / 客户区 / 显示器矩形必须同处物理像素坐标系。窗口坐标的虚拟化
    // 取决于“调用线程”的 DPI awareness，而不是目标窗口的 awareness；本进程
    // manifest 已声明 PerMonitorV2，新线程默认继承，这里再显式固定一次，
    // 防止将来进程上下文变化让三套矩形错位（150% 缩放下的判断依据）。
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    Logger::Get().Debug("MouseModeModule: 监控线程已启动");

    // 同一故障最多 30 秒记一条，避免刷屏
    auto lastErrorLog = std::chrono::steady_clock::now() - std::chrono::seconds(30);

    while (!m_exit)
    {
        try
        {
            const auto now = std::chrono::steady_clock::now();

            std::string fgTag;
            std::string detail;
            const MouseModeLogic::Signals signals = ProbeSignals(&fgTag, &detail);
            const MouseModeLogic::Decision decision = MouseModeLogic::Decide(signals);

            const bool foregroundChanged = (fgTag != m_lastFgTag);
            m_lastFgTag = fgTag;

            bool force = false;
            {
                std::lock_guard<std::mutex> l(m_wakeMutex);
                if (m_initialPushPending && now >= m_initialPushDeadline)
                {
                    m_initialPushPending = false;
                    force = true;
                }
            }

            if (m_debounce.Update(now, (int)decision.mode, foregroundChanged, force))
            {
                std::string json = "{\"mode\":\"";
                json += MouseModeLogic::ModeName(decision.mode);
                json += "\",\"reason\":\"";
                json += MouseModeLogic::ReasonName(decision.reason);
                json += "\"}";

                if (m_server.HasClients())
                {
                    m_server.BroadcastMouseModeHint(json);
                    Logger::Get().Info("MouseModeModule: 建议 ",
                                       MouseModeLogic::ModeName(decision.mode),
                                       " 模式 (", MouseModeLogic::ReasonName(decision.reason),
                                       ")，前台 ", fgTag,
                                       detail.empty() ? "" : "，捕获=", detail);
                }
                else
                {
                    Logger::Get().Debug("MouseModeModule: 当前建议 ",
                                        MouseModeLogic::ModeName(decision.mode),
                                        " (", MouseModeLogic::ReasonName(decision.reason),
                                        ")，前台 ", fgTag,
                                        detail.empty() ? "" : "，捕获=", detail,
                                        "，暂无客户端");
                }
            }
        }
        catch (const std::exception &e)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastErrorLog >= std::chrono::seconds(30))
            {
                lastErrorLog = now;
                Logger::Get().Error("MouseModeModule: 监控线程异常: ", e.what());
            }
        }
        catch (...)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastErrorLog >= std::chrono::seconds(30))
            {
                lastErrorLog = now;
                Logger::Get().Error("MouseModeModule: 监控线程未知异常");
            }
        }

        std::unique_lock<std::mutex> l(m_wakeMutex);
        // 候选模式还在确认窗口里时按到期时刻精确唤醒，别让 250ms 轮询
        // 把 120ms 的前台切换确认拖成半秒。
        auto waitUntil = std::chrono::steady_clock::now() + kPollInterval;
        if (m_debounce.candidateMode != m_debounce.pushedMode &&
            m_debounce.nextDue < waitUntil)
        {
            waitUntil = m_debounce.nextDue + std::chrono::milliseconds(1);
        }
        m_wakeCv.wait_until(l, waitUntil,
                            [this] { return m_wakeRequested || m_exit; });
        m_wakeRequested = false;
    }

    Logger::Get().Debug("MouseModeModule: 监控线程退出");
}
