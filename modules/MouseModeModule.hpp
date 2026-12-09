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
 * 判定依据（按优先级）：
 *   1. 全屏应用（QUNS_BUSY / QUNS_RUNNING_D3D_FULL_SCREEN）且
 *      GetCursorInfo 的 CURSOR_SHOWING 位已清 —— 游戏隐藏了光标；
 *   2. GetClipCursor 的裁剪矩形明显小于前台窗口所在显示器
 *      —— 游戏把指针锁在客户区里；
 *   3. 光标可见且未被裁剪 —— 绝对模式，不受全屏标志影响；
 *   4. 非全屏环境光标隐藏按桌面处理 —— 桌面上的隐藏多是 Windows 的
 *      "键入时隐藏指针"，不能据此暂停本地光标；
 *   5. 光标状态读不到时，才退回全屏标志兜底。
 *
 * 光标可见且未被裁剪时一律建议绝对模式 —— QUNS 全屏标志对任务视图、
 * 游戏内菜单、无边框全屏都会误报，而"用户看得到光标"是可直接感知的事实。
 * 前台是桌面/任务栏/任务视图等 shell 表面、没有前台窗口（锁屏/UAC 安全桌面）
 * 时同样按绝对模式处理。
 *
 * 切换速度与稳定性：
 *   - 基础轮询 250ms 只是兜底；CursorModule 的鼠标钩子与前台 WinEvent
 *     会调用 RequestImmediateProbe() 立即唤醒采样（限频 50ms）；
 *   - 推送前经 MouseModeLogic::Debouncer 去抖，但确认窗只有一个采样节拍：
 *     前台变化 40ms；光标可见性/裁剪变化 60ms。游戏内 UI（Roblox 菜单/
 *     顶栏）会真实地解锁/重新捕获指针，事件到达后一两次采样就跟随。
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

    // 事件驱动唤醒：CursorModule 的鼠标钩子 / 前台 WinEvent 变化时调用，
    // 让监控线程立刻重采样，而不是等下一轮 250ms 轮询。
    // 可从任意线程调用；内部限频 100ms，钩子高频回调不会拖慢输入链。
    void RequestImmediateProbe();

private:
    SidebandServer &m_server;
    std::atomic<bool> m_exit{false};

    std::thread m_monitorThread;
    std::mutex m_wakeMutex;
    std::condition_variable m_wakeCv;
    bool m_wakeRequested = false;
    std::atomic<int64_t> m_lastProbeWakeMs{0};

    bool m_initialPushPending = false;
    std::chrono::steady_clock::time_point m_initialPushDeadline;

    MouseModeLogic::Debouncer m_debounce;
    std::string m_lastFgTag;

    void MonitorLoop();
    void RequestInitialPush();

    // outDetail 携带"为什么判成捕获"的细分原因（clip / clip-window /
    // setcapture），只用于推送日志；协议的 reason 仍是 cursor_clipped。
    static MouseModeLogic::Signals ProbeSignals(std::string *outFgTag = nullptr,
                                                std::string *outDetail = nullptr);
    static bool IsDesktopShellWindow(HWND hwnd);
};
