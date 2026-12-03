#pragma once

/**
 * 鼠标输入模式（绝对 / 相对）判定 —— 与平台无关的纯逻辑
 *
 * 输入是"主机当前是否存在游戏特征"的几个布尔信号，输出是给安卓端的建议。
 * 之所以抽成纯函数：判定优先级与阈值最容易犯静默错误，而它们不需要真机就能验证。
 *
 * 判定规则（按优先级）：
 *   1. 全屏应用中光标被隐藏       -> relative / cursor_hidden
 *   2. 光标被裁剪到明显更小的区域 -> relative / cursor_clipped
 *   3. 光标可见且未被裁剪         -> absolute / desktop（不受全屏标志影响）
 *   4. 非全屏环境光标被隐藏       -> absolute / desktop（多为"键入时隐藏指针"）
 *   5. 读不到光标状态时，全屏标志 -> relative / fullscreen 兜底
 *
 * 光标信号优先于全屏标志：QUNS 的全屏判定对任务视图、游戏内菜单、无边框全屏
 * 都会误报，而"用户看得到光标"是直接可感知的事实 —— 光标可见且未被裁剪时
 * 一律按桌面处理，让用户指哪点哪。
 *
 * 反过来，光标隐藏只有**结合全屏**才是游戏捕获指针的可靠证据：桌面上 Windows
 * 的"键入时隐藏指针"也会让 CURSOR_SHOWING 清零，若单独拿它当信号，触控板
 * 本地光标会在用户打字时反复闪没（实测主机提示以 1~2 秒周期翻转）。
 *
 * 相对模式对应"游戏捕获了指针"：手机端应发鼠标增量；绝对模式对应桌面：
 * 手机端应发绝对坐标（安卓端的 Desktop / absoluteMouseMode 开关）。
 */

#include <chrono>
#include <cstdint>

namespace MouseModeLogic
{

enum class Mode
{
    Absolute = 0,
    Relative = 1
};

enum class Reason
{
    None = 0,
    Fullscreen = 1,
    CursorHidden = 2,
    CursorClipped = 3
};

struct Signals
{
    bool fullscreenApp = false;   // 前台是全屏独占 / D3D 全屏应用
    bool cursorStateKnown = false;// GetCursorInfo 成功，光标可见性可信
    bool cursorHidden = false;    // 系统光标当前不可见
    bool cursorClipped = false;   // 光标被 ClipCursor 限制在远小于显示器的区域
};

struct Decision
{
    Mode mode;
    Reason reason;
};

inline Decision Decide(const Signals &s)
{
    // 光标隐藏只在全屏应用里才是"游戏捕获指针"的证据；桌面普通窗口隐藏光标
    // 多半是 Windows 的"键入时隐藏指针"，不能据此暂停本地光标。
    if (s.cursorHidden && s.fullscreenApp)
        return {Mode::Relative, Reason::CursorHidden};
    if (s.cursorClipped)
        return {Mode::Relative, Reason::CursorClipped};
    // 光标可见且未被裁剪：用户能直接指哪点哪，不让全屏标志把模式拉回相对；
    // 非全屏环境的光标隐藏按桌面处理；读不到光标状态时才退回全屏兜底。
    if (s.fullscreenApp && !s.cursorStateKnown)
        return {Mode::Relative, Reason::Fullscreen};
    return {Mode::Absolute, Reason::None};
}

/**
 * 推送去抖 + 防反复切换（时间制）
 *
 * 实测 Roblox 全屏时 CURSOR_SHOWING 会以 1~2 秒周期闪动，若每轮采样都照实
 * 推送，客户端会跟着在 SYSTEM_POINTER / RELATIVE_CAPTURE 之间来回切换；
 * 每次切换指针捕获都会重新锚定，用户看到的就是"光标突然跳位"。
 * 因此确认时长按证据强度和切换方向分档：
 *   - 前台窗口变化是强证据（用户进出应用）：120ms 即推；
 *   - 进入捕获（绝对 -> 相对）：300ms，游戏点进去就该马上能转视角；
 *   - 离开捕获（相对 -> 绝对）：2500ms。全屏游戏里光标短暂可见多是
 *     游戏自身的闪动（或菜单），只有持续可见超过 2.5 秒才当作真的
 *     回到桌面/菜单，闪动永远达不到确认时长。
 */
struct Debouncer
{
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds kConfirmForeground{120};
    static constexpr std::chrono::milliseconds kConfirmToRelative{300};
    static constexpr std::chrono::milliseconds kConfirmToAbsolute{2500};
    // 前台变化后这段时间内都按"强证据"处理，避免 120ms 确认被采样间隙吃掉。
    static constexpr std::chrono::milliseconds kForegroundWindow{1500};

    int candidateMode = -1;
    Clock::time_point candidateSince{};
    int pushedMode = -1;
    Clock::time_point lastForegroundChange{};
    Clock::time_point nextDue{};

    /**
     * 步进一次采样。返回 true 表示此刻应推送 mode。
     * @param foregroundChanged 自上次采样以来前台窗口是否变化
     * @param force             初始推送：无视去抖与去重条件
     */
    bool Update(Clock::time_point now, int mode, bool foregroundChanged, bool force)
    {
        if (mode != candidateMode)
        {
            candidateMode = mode;
            candidateSince = now;
        }
        if (foregroundChanged)
            lastForegroundChange = now;

        std::chrono::milliseconds required = kConfirmToAbsolute;
        if (pushedMode == -1 || (now - lastForegroundChange) <= kForegroundWindow)
            required = kConfirmForeground;
        else if (mode == (int)Mode::Relative)
            required = kConfirmToRelative;
        nextDue = candidateSince + required;

        if (force)
        {
            pushedMode = mode;
            return true;
        }
        if (mode == pushedMode)
            return false;
        if (now < nextDue)
            return false;

        pushedMode = mode;
        return true;
    }
};

inline const char *ModeName(Mode m)
{
    return m == Mode::Relative ? "relative" : "absolute";
}

inline const char *ReasonName(Reason r)
{
    switch (r)
    {
    case Reason::Fullscreen:   return "fullscreen";
    case Reason::CursorHidden: return "cursor_hidden";
    case Reason::CursorClipped:return "cursor_clipped";
    default:                   return "desktop";
    }
}

// 裁剪矩形是否明显小于所在显示器。
// 要求面积不超过 90% 且至少一维不超过 95%：
// 全屏窗口只差任务栏/边框（如 1920x1040 / 1920x1080）仍算未裁剪，
// 而窗口化游戏把指针锁在 1280x720 一类的客户区里会命中。
inline bool IsClipSignificantlySmaller(int64_t clipW, int64_t clipH,
                                       int64_t monW, int64_t monH)
{
    if (clipW <= 0 || clipH <= 0 || monW <= 0 || monH <= 0)
        return false;

    const int64_t clipArea = clipW * clipH;
    const int64_t monArea = monW * monH;
    if (clipArea * 100 > monArea * 90)
        return false;

    return clipW * 100 <= monW * 95 || clipH * 100 <= monH * 95;
}

} // namespace MouseModeLogic
