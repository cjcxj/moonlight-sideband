#pragma once

#include <winsock2.h>
#include <windows.h>

#include "ISidebandModule.hpp"
#include "SidebandServer.hpp"
#include "MouseModeLogic.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

/**
 * MouseModeModule - 绝对 / 相对鼠标模式建议
 *
 * 服务端不注入鼠标，只做"识别"：轮询主机当前是否处于游戏/指针捕获状态，
 * 把建议通过 CmdID=103 推给在 HELLO 中声明 "mouse_mode":true 的客户端。
 * 安卓端据此自动切换 Desktop（绝对坐标）与 Relative（增量）模式。
 *
 * 判定依据（只要命中就建议相对）：
 *   1. SHQueryUserNotificationState 返回 QUNS_BUSY / QUNS_RUNNING_D3D_FULL_SCREEN
 *      —— 全屏独占或 D3D 全屏应用；
 *   2. GetCursorInfo 显示 CURSOR_SHOWING 位已清 —— 游戏隐藏了光标；
 *   3. GetClipCursor 的裁剪矩形明显小于前台窗口所在显示器
 *      —— 游戏把指针锁在客户区里。
 *
 * 前台是桌面/任务栏/任务视图等 shell 表面、没有前台窗口（锁屏/UAC 安全桌面）
 * 时一律按绝对模式处理 —— 任务视图是用绝对坐标点窗口的场景，不能因为
 * 底层全屏游戏让 QUNS 保持 BUSY 就建议相对。
 * 轮询 500ms，同一模式连续两轮才确认，避免菜单/拖拽造成的瞬时裁剪来回切换。
 */
class MouseModeModule : public ISidebandModule
{
public:
    explicit MouseModeModule(SidebandServer &server);
    ~MouseModeModule() override;

    const char *GetName() const override { return "MouseMode"; }

    bool Start() override;
    void Stop() override;

    // 新客户端连上后延迟推送一次当前建议。
    // HELLO 能力声明通常紧跟连接到达，但 OnClientConnected 在它之前触发，
    // 立即广播会被能力闸门挡掉。
    void OnClientConnected(SidebandSession &session) override;

private:
    SidebandServer &m_server;
    std::atomic<bool> m_exit{false};

    std::thread m_monitorThread;
    std::mutex m_wakeMutex;
    std::condition_variable m_wakeCv;
    bool m_wakeRequested = false;

    bool m_initialPushPending = false;
    std::chrono::steady_clock::time_point m_initialPushDeadline;

    void MonitorLoop();
    void RequestInitialPush();

    static MouseModeLogic::Signals ProbeSignals(std::string *outFgTag = nullptr);
    static bool IsDesktopShellWindow(HWND hwnd);
};
