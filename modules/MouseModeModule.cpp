#include "MouseModeModule.hpp"

#include "Logger.hpp"
#include "Win32Util.hpp"

#include <shellapi.h>

#include <chrono>
#include <cwchar>
#include <exception>
#include <string>

namespace
{
// 轮询周期。这些 Win32 查询都很轻，但没必要跟着 30Hz 的 Tick 跑。
// 250ms + 连续两轮确认 = 最坏约 0.5 秒切换，外接鼠标下模式切换不再有拖沓感。
constexpr auto kPollInterval = std::chrono::milliseconds(250);

// 同一模式连续命中多少轮才确认，避免拖拽/菜单造成的瞬时裁剪来回切换。
constexpr int kStablePolls = 2;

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

MouseModeLogic::Signals MouseModeModule::ProbeSignals(std::string *outFgTag)
{
    MouseModeLogic::Signals signals;

    HWND fg = GetForegroundWindow();
    if (outFgTag)
        *outFgTag = WindowTag(fg);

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

    // 2. 光标被 ClipCursor 锁在明显小于所在显示器的区域
    RECT clip = {};
    if (GetClipCursor(&clip))
    {
        HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (mon && GetMonitorInfoW(mon, &mi))
        {
            signals.cursorClipped = MouseModeLogic::IsClipSignificantlySmaller(
                (int64_t)clip.right - clip.left,
                (int64_t)clip.bottom - clip.top,
                (int64_t)mi.rcMonitor.right - mi.rcMonitor.left,
                (int64_t)mi.rcMonitor.bottom - mi.rcMonitor.top);
        }
    }

    // 3. 光标隐藏时要结合全屏状态区分"游戏捕获指针"与桌面"键入时隐藏指针"；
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
    Logger::Get().Debug("MouseModeModule: 监控线程已启动");

    int candidateMode = -1;
    int sameCount = 0;
    bool hasPushed = false;
    MouseModeLogic::Mode pushedMode = MouseModeLogic::Mode::Absolute;

    // 同一故障最多 30 秒记一条，避免每 500ms 刷屏
    auto lastErrorLog = std::chrono::steady_clock::now() - std::chrono::seconds(30);

    while (!m_exit)
    {
        try
        {
            std::string fgTag;
            const MouseModeLogic::Signals signals = ProbeSignals(&fgTag);
            const MouseModeLogic::Decision decision = MouseModeLogic::Decide(signals);
            const int mode = (int)decision.mode;

            if (mode == candidateMode)
                ++sameCount;
            else
            {
                candidateMode = mode;
                sameCount = 1;
            }

            bool force = false;
            {
                std::lock_guard<std::mutex> l(m_wakeMutex);
                if (m_initialPushPending &&
                    std::chrono::steady_clock::now() >= m_initialPushDeadline)
                {
                    m_initialPushPending = false;
                    force = true;
                }
            }

            const bool stable = sameCount >= kStablePolls;
            if ((stable || force) &&
                (force || !hasPushed || decision.mode != pushedMode))
            {
                hasPushed = true;
                pushedMode = decision.mode;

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
                                       ")，前台 ", fgTag);
                }
                else
                {
                    Logger::Get().Debug("MouseModeModule: 当前建议 ",
                                        MouseModeLogic::ModeName(decision.mode),
                                        " (", MouseModeLogic::ReasonName(decision.reason),
                                        ")，前台 ", fgTag, "，暂无客户端");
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
        m_wakeCv.wait_for(l, kPollInterval,
                          [this] { return m_wakeRequested || m_exit; });
        m_wakeRequested = false;
    }

    Logger::Get().Debug("MouseModeModule: 监控线程退出");
}
