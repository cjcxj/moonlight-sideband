#pragma once

/**
 * 屏幕原生精密触控板纯逻辑（平台无关，可单元测试）
 *
 * 只包含：
 *   1. Moonlight 兼容的 LI_TOUCH_EVENT_* 常量（与客户端 / Sunshine 协议一致）；
 *   2. Win32 PT_TOUCHPAD 合成指针 ABI 标志常量（static_assert 锁定）；
 *   3. 物理尺寸夹逼与 HIMETRIC 换算；
 *   4. Sideband Cmd 40 TOUCHPAD_FRAME 的小端二进制解析。
 *
 * 注意：本头文件不得依赖 <windows.h>，供 TouchpadModule.cpp 与 tests/test_units.cpp 共用。
 */

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace TouchpadLogic {

// ============================================================
//  Moonlight LI_TOUCH_EVENT_* 事件类型（与客户端 / Sunshine 一致）
// ============================================================
constexpr uint8_t LI_TOUCH_EVENT_DOWN        = 1;
constexpr uint8_t LI_TOUCH_EVENT_UP          = 2;
constexpr uint8_t LI_TOUCH_EVENT_MOVE        = 3;
constexpr uint8_t LI_TOUCH_EVENT_HOVER       = 4;
constexpr uint8_t LI_TOUCH_EVENT_CANCEL      = 5;
constexpr uint8_t LI_TOUCH_EVENT_CANCEL_ALL  = 6;
constexpr uint8_t LI_TOUCH_EVENT_HOVER_LEAVE = 7;
constexpr uint8_t LI_TOUCH_EVENT_BUTTON_ONLY = 8;

// ============================================================
//  Win32 PT_TOUCHPAD 合成指针 ABI 标志（严禁混用触摸屏 DOWN/UP/UPDATE）
// ============================================================
// 注意：windows.h 会把 POINTER_FLAG_* 定义为宏。本头文件允许在 windows.h
// 之后被包含，因此在声明同名命名空间常量前临时保存并取消这些宏，声明后再恢复。
#ifdef POINTER_FLAG_INRANGE
#define TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_INRANGE 1
#pragma push_macro("POINTER_FLAG_INRANGE")
#undef POINTER_FLAG_INRANGE
#endif
#ifdef POINTER_FLAG_INCONTACT
#define TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_INCONTACT 1
#pragma push_macro("POINTER_FLAG_INCONTACT")
#undef POINTER_FLAG_INCONTACT
#endif
#ifdef POINTER_FLAG_FIRSTBUTTON
#define TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_FIRSTBUTTON 1
#pragma push_macro("POINTER_FLAG_FIRSTBUTTON")
#undef POINTER_FLAG_FIRSTBUTTON
#endif
#ifdef POINTER_FLAG_PRIMARY
#define TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_PRIMARY 1
#pragma push_macro("POINTER_FLAG_PRIMARY")
#undef POINTER_FLAG_PRIMARY
#endif
#ifdef POINTER_FLAG_CONFIDENCE
#define TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_CONFIDENCE 1
#pragma push_macro("POINTER_FLAG_CONFIDENCE")
#undef POINTER_FLAG_CONFIDENCE
#endif
#ifdef POINTER_FLAG_CANCELED
#define TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_CANCELED 1
#pragma push_macro("POINTER_FLAG_CANCELED")
#undef POINTER_FLAG_CANCELED
#endif

constexpr uint32_t POINTER_FLAG_INRANGE  = 0x2u;
constexpr uint32_t POINTER_FLAG_INCONTACT = 0x4u;
constexpr uint32_t POINTER_FLAG_FIRSTBUTTON = 0x10u;
constexpr uint32_t POINTER_FLAG_PRIMARY  = 0x2000u;
constexpr uint32_t POINTER_FLAG_CONFIDENCE = 0x4000u;
constexpr uint32_t POINTER_FLAG_CANCELED = 0x8000u;

// PT_TOUCHPAD 使用的组合标志：
//   ACTIVE = INRANGE | INCONTACT | CONFIDENCE
//   END    = CONFIDENCE（抬起 / 离开，不带 INRANGE/INCONTACT）
//   REJECT = INRANGE | INCONTACT（不含 CONFIDENCE，声明触点不可信以中止手势/轻触）
//   CANCEL = CANCELED（不含 CONFIDENCE）
constexpr uint32_t PT_TOUCHPAD_FLAG_ACTIVE = 0x4006u;
constexpr uint32_t PT_TOUCHPAD_FLAG_END    = 0x4000u;
constexpr uint32_t PT_TOUCHPAD_FLAG_REJECT = 0x0006u;
constexpr uint32_t PT_TOUCHPAD_FLAG_CANCEL = 0x8000u;

static_assert(POINTER_FLAG_INRANGE == 0x2u, "POINTER_FLAG_INRANGE ABI mismatch");
static_assert(POINTER_FLAG_INCONTACT == 0x4u, "POINTER_FLAG_INCONTACT ABI mismatch");
static_assert(POINTER_FLAG_FIRSTBUTTON == 0x10u, "POINTER_FLAG_FIRSTBUTTON ABI mismatch");
static_assert(POINTER_FLAG_PRIMARY == 0x2000u, "POINTER_FLAG_PRIMARY ABI mismatch");
static_assert(POINTER_FLAG_CONFIDENCE == 0x4000u, "POINTER_FLAG_CONFIDENCE ABI mismatch");
static_assert(POINTER_FLAG_CANCELED == 0x8000u, "POINTER_FLAG_CANCELED ABI mismatch");

static_assert((POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_CONFIDENCE) ==
                  PT_TOUCHPAD_FLAG_ACTIVE,
              "PT_TOUCHPAD_FLAG_ACTIVE must be INRANGE|INCONTACT|CONFIDENCE");
static_assert(PT_TOUCHPAD_FLAG_ACTIVE == 0x4006u, "PT_TOUCHPAD_FLAG_ACTIVE ABI mismatch");
static_assert(PT_TOUCHPAD_FLAG_END == POINTER_FLAG_CONFIDENCE,
              "PT_TOUCHPAD_FLAG_END must be CONFIDENCE");
static_assert(PT_TOUCHPAD_FLAG_END == 0x4000u, "PT_TOUCHPAD_FLAG_END ABI mismatch");
static_assert((POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT) == PT_TOUCHPAD_FLAG_REJECT,
              "PT_TOUCHPAD_FLAG_REJECT must be INRANGE|INCONTACT");
static_assert(PT_TOUCHPAD_FLAG_REJECT == 0x0006u, "PT_TOUCHPAD_FLAG_REJECT ABI mismatch");
static_assert(PT_TOUCHPAD_FLAG_CANCEL == POINTER_FLAG_CANCELED,
              "PT_TOUCHPAD_FLAG_CANCEL must be CANCELED");
static_assert(PT_TOUCHPAD_FLAG_CANCEL == 0x8000u, "PT_TOUCHPAD_FLAG_CANCEL ABI mismatch");

// 恢复 windows.h 原有的宏定义（若之前包含过）
#ifdef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_INRANGE
#pragma pop_macro("POINTER_FLAG_INRANGE")
#undef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_INRANGE
#endif
#ifdef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_INCONTACT
#pragma pop_macro("POINTER_FLAG_INCONTACT")
#undef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_INCONTACT
#endif
#ifdef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_FIRSTBUTTON
#pragma pop_macro("POINTER_FLAG_FIRSTBUTTON")
#undef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_FIRSTBUTTON
#endif
#ifdef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_PRIMARY
#pragma pop_macro("POINTER_FLAG_PRIMARY")
#undef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_PRIMARY
#endif
#ifdef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_CONFIDENCE
#pragma pop_macro("POINTER_FLAG_CONFIDENCE")
#undef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_CONFIDENCE
#endif
#ifdef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_CANCELED
#pragma pop_macro("POINTER_FLAG_CANCELED")
#undef TOUCHPAD_LOGIC_SAVED_POINTER_FLAG_CANCELED
#endif

// ============================================================
//  物理尺寸（毫米 / HIMETRIC）
// ============================================================
constexpr uint16_t MIN_TOUCHPAD_SIZE_MM = 40;
constexpr uint16_t MAX_TOUCHPAD_SIZE_MM = 200;
constexpr uint16_t DEFAULT_TOUCHPAD_WIDTH_MM = 120;
constexpr uint16_t DEFAULT_TOUCHPAD_HEIGHT_MM = 70;

// 夹逼物理尺寸到 [40, 200] mm；mm == 0 时使用 fallback（fallback 本身也会夹逼）。
inline uint16_t ClampTouchpadSizeMm(uint16_t mm, uint16_t fallback)
{
    if (mm == 0)
        mm = fallback;
    if (mm < MIN_TOUCHPAD_SIZE_MM)
        return MIN_TOUCHPAD_SIZE_MM;
    if (mm > MAX_TOUCHPAD_SIZE_MM)
        return MAX_TOUCHPAD_SIZE_MM;
    return mm;
}

// 毫米 -> HIMETRIC（1 mm = 100 HIMETRIC），结果夹逼到 [4000, 20000]。
inline uint32_t MmToHimetric(uint16_t mm)
{
    const uint16_t clamped = ClampTouchpadSizeMm(mm, MIN_TOUCHPAD_SIZE_MM);
    return static_cast<uint32_t>(clamped) * 100u;
}

// ============================================================
//  Cmd 40 TOUCHPAD_FRAME 解析
//  小端二进制：8 + 20*N 字节（N = 0..5）
//  Header: u8 count, u8 buttonState, u16 widthMm, u16 heightMm, u16 reserved
//  Contact: u8 eventType, u8 pad[3], u32 pointerId, f32 x, f32 y, f32 pressure
// ============================================================
constexpr uint32_t MAX_TOUCHPAD_CONTACTS = 5;
constexpr size_t TOUCHPAD_FRAME_HEADER_SIZE = 8;
constexpr size_t TOUCHPAD_CONTACT_SIZE = 20;

struct TouchpadContact
{
    uint8_t eventType = 0;
    uint32_t pointerId = 0;
    float x = 0.0f;
    float y = 0.0f;
    float pressure = 0.0f;
};

struct TouchpadFrame
{
    uint8_t count = 0;
    uint8_t buttonState = 0;
    uint16_t widthMm = 0;
    uint16_t heightMm = 0;
    uint16_t reserved = 0;
    std::array<TouchpadContact, MAX_TOUCHPAD_CONTACTS> contacts{};
};

namespace detail {

inline uint16_t ReadU16LE(const uint8_t *p)
{
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t ReadU32LE(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline float ReadF32LE(const uint8_t *p)
{
    const uint32_t bits = ReadU32LE(p);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline float ClampUnit(float v)
{
    if (v < 0.0f)
        return 0.0f;
    if (v > 1.0f)
        return 1.0f;
    return v;
}

} // namespace detail

// 严格校验并解析一帧；失败时返回 false 且不修改 out（成功时才整体写回）。
inline bool ParseTouchpadFrame(const uint8_t *data, size_t len, TouchpadFrame &out)
{
    if (!data || len < TOUCHPAD_FRAME_HEADER_SIZE)
        return false;

    const uint8_t count = data[0];
    if (count > MAX_TOUCHPAD_CONTACTS)
        return false;

    const size_t expectedLen = TOUCHPAD_FRAME_HEADER_SIZE +
                               static_cast<size_t>(count) * TOUCHPAD_CONTACT_SIZE;
    if (len != expectedLen)
        return false;

    TouchpadFrame parsed{};
    parsed.count = count;
    parsed.buttonState = data[1];
    parsed.widthMm = detail::ReadU16LE(data + 2);
    parsed.heightMm = detail::ReadU16LE(data + 4);
    parsed.reserved = detail::ReadU16LE(data + 6);

    for (uint8_t i = 0; i < count; ++i)
    {
        const uint8_t *contactBytes = data + TOUCHPAD_FRAME_HEADER_SIZE +
                                      static_cast<size_t>(i) * TOUCHPAD_CONTACT_SIZE;
        TouchpadContact contact{};
        contact.eventType = contactBytes[0];
        // contactBytes[1..3] 为 3 字节 padding，忽略
        contact.pointerId = detail::ReadU32LE(contactBytes + 4);

        const float x = detail::ReadF32LE(contactBytes + 8);
        const float y = detail::ReadF32LE(contactBytes + 12);
        const float pressure = detail::ReadF32LE(contactBytes + 16);

        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(pressure))
            return false;

        contact.x = detail::ClampUnit(x);
        contact.y = detail::ClampUnit(y);
        contact.pressure = detail::ClampUnit(pressure);

        parsed.contacts[i] = contact;
    }

    out = parsed;
    return true;
}

} // namespace TouchpadLogic
