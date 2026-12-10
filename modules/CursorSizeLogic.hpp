#pragma once

// 光标目标尺寸的纯逻辑（不依赖 Win32，可单测）。
//
// 背景：GetCursorInfo/GetIconInfo 返回的光标位图固定在进程首次加载时的
// DPI 档位（以主显示器 DPI 为准），切屏、改缩放、改指针大小都不会让进程
// 重新加载 —— 实测切到 150% 屏后仍持续发送 32x32，重启进程才变 48x48。
// 客户端按 PNG 原尺寸 1:1 绘制，位图档位不对就直接表现为光标大小错/锯齿。
//
// 这里按「光标所在显示器 DPI（标称值）+ 系统指针大小设置」计算应发送的
// 像素尺寸；Windows 在标称尺寸基础上按 CursorBaseSize/32 放大。

#include <algorithm>

namespace CursorSize {

// 按指针大小设置把原生位图尺寸放大：Windows 以 32 为基准（默认不放大），
// 滑杆值 32..256 等价于放大倍数 base/32。
inline int MagnifySize(int nativeSize, int cursorBaseSize)
{
    if (nativeSize <= 0)
        return 0;
    const int base = std::clamp(cursorBaseSize, 32, 256);
    if (base == 32)
        return nativeSize;
    const long long scaled = ((long long)nativeSize * base + 16) / 32;
    return (int)std::clamp<long long>(scaled, 1, 1024);
}

// smCursorForDpi: GetSystemMetricsForDpi(SM_CXCURSOR, dpi) 的返回值
//                —— 该 DPI 下的标称光标尺寸（32/48/64/96/128）
// cursorBaseSize: HKCU\Control Panel\Cursors\CursorBaseSize
//                —— 指针大小滑杆，32 = 默认（不放大）
inline int EffectiveSize(int cursorBaseSize, int smCursorForDpi)
{
    const int nominal = std::clamp(smCursorForDpi, 16, 512);
    return MagnifySize(nominal, cursorBaseSize);
}

// 当前位图是否需要归一化到目标尺寸（系统光标通常为正方形）
inline bool NeedsResize(int width, int height, int target)
{
    return width != target || height != target;
}

// 位图尺寸变化时按比例换算热点
inline int ScaleHotspot(int hot, int fromSize, int toSize)
{
    if (fromSize <= 0 || toSize <= 0)
        return 0;
    const long long v = (long long)hot * toSize / fromSize;
    return (int)std::clamp<long long>(v, 0, toSize - 1);
}

} // namespace CursorSize
