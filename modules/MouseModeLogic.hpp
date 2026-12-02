#pragma once

/**
 * 鼠标输入模式（绝对 / 相对）判定 —— 与平台无关的纯逻辑
 *
 * 输入是"主机当前是否存在游戏特征"的几个布尔信号，输出是给安卓端的建议。
 * 之所以抽成纯函数：判定优先级与阈值最容易犯静默错误，而它们不需要真机就能验证。
 *
 * 判定规则（按优先级）：
 *   1. 光标被隐藏                -> relative / cursor_hidden
 *   2. 光标被裁剪到明显更小的区域 -> relative / cursor_clipped
 *   3. 全屏独占 / D3D 全屏       -> relative / fullscreen（仅在读不到光标状态时兜底）
 *   4. 以上皆无（光标可见且未被裁剪）-> absolute / desktop
 *
 * 光标状态优先于全屏标志：QUNS 的全屏判定对任务视图、游戏内菜单、无边框全屏
 * 都会误报，而"用户看得到光标"是直接可感知的事实 —— 光标可见且未被裁剪时
 * 一律按桌面处理，让用户指哪点哪。
 *
 * 相对模式对应"游戏捕获了指针"：手机端应发鼠标增量；绝对模式对应桌面：
 * 手机端应发绝对坐标（安卓端的 Desktop / absoluteMouseMode 开关）。
 */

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
    bool fullscreenApp = false;   // 前台是全屏独占 / D3D 全屏应用（光标状态未知时的兜底）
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
    if (s.cursorHidden)
        return {Mode::Relative, Reason::CursorHidden};
    if (s.cursorClipped)
        return {Mode::Relative, Reason::CursorClipped};
    // 光标可见且未被裁剪：用户能直接指哪点哪，不再让全屏标志把模式拉回相对。
    // 只有读不到光标状态时（输入桌面切换等）才退回全屏兜底。
    if (s.fullscreenApp && !s.cursorStateKnown)
        return {Mode::Relative, Reason::Fullscreen};
    return {Mode::Absolute, Reason::None};
}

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
