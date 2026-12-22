#include "TouchpadModule.hpp"

#include "Logger.hpp"
#include "SidebandProtocol.hpp"
#include "SidebandSession.hpp"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace
{
// CreateSyntheticPointerDevice2 的 options 位：按物理尺寸创建设备
constexpr ULONG SDCO_PHYSICAL_SIZE = 0x1;
static_assert(SDCO_PHYSICAL_SIZE == 1, "SDCO_PHYSICAL_SIZE ABI mismatch");

static_assert(PT_TOUCHPAD == 5, "PT_TOUCHPAD ABI mismatch");
static_assert(POINTER_FEEDBACK_NONE == 3, "POINTER_FEEDBACK_NONE ABI mismatch");

// 触控板按键状态位（与协议 buttonState 对应）
constexpr uint8_t TOUCHPAD_BUTTON_PRIMARY = 0x01;

// 所有按键相关 pointerFlags（跨帧保留，不随事件类型清空）
constexpr DWORD kTouchpadButtonFlags =
    POINTER_FLAG_FIRSTBUTTON | POINTER_FLAG_SECONDBUTTON |
    POINTER_FLAG_THIRDBUTTON | POINTER_FLAG_FOURTHBUTTON |
    POINTER_FLAG_FIFTHBUTTON;

// 边沿触发标志：注入后必须在下一帧前清掉
constexpr DWORD kEdgeTriggeredPointerFlags =
    POINTER_FLAG_DOWN | POINTER_FLAG_UP |
    POINTER_FLAG_CANCELED | POINTER_FLAG_UPDATE;

// 活跃触点在注入后约 1 秒会被 Windows 自动取消；与 Sunshine 一致定期重放当前状态
constexpr ULONGLONG kRepeatIntervalMs = 50;

using TouchpadLogic::LI_TOUCH_EVENT_BUTTON_ONLY;
using TouchpadLogic::LI_TOUCH_EVENT_CANCEL;
using TouchpadLogic::LI_TOUCH_EVENT_CANCEL_ALL;
using TouchpadLogic::LI_TOUCH_EVENT_DOWN;
using TouchpadLogic::LI_TOUCH_EVENT_HOVER;
using TouchpadLogic::LI_TOUCH_EVENT_HOVER_LEAVE;
using TouchpadLogic::LI_TOUCH_EVENT_MOVE;
using TouchpadLogic::LI_TOUCH_EVENT_UP;

bool TouchpadEventEndsPointer(uint8_t eventType)
{
    return eventType == LI_TOUCH_EVENT_UP ||
           eventType == LI_TOUCH_EVENT_CANCEL ||
           eventType == LI_TOUCH_EVENT_HOVER_LEAVE;
}

void SetTouchpadLocation(POINTER_INFO &pointerInfo, ULONG widthHimetric,
                         ULONG heightHimetric, float x, float y)
{
    pointerInfo.ptHimetricLocation.x =
        static_cast<LONG>(std::lround(x * static_cast<double>(widthHimetric)));
    pointerInfo.ptHimetricLocation.y =
        static_cast<LONG>(std::lround(y * static_cast<double>(heightHimetric)));
    pointerInfo.ptHimetricLocationRaw = pointerInfo.ptHimetricLocation;
}

void PopulateTouchpadPointerInfo(POINTER_INFO &pointerInfo, uint8_t eventType,
                                 float x, float y,
                                 ULONG widthHimetric, ULONG heightHimetric)
{
    const DWORD buttonFlags = pointerInfo.pointerFlags & kTouchpadButtonFlags;

    switch (eventType)
    {
    case LI_TOUCH_EVENT_HOVER:
        pointerInfo.pointerFlags = buttonFlags |
                                   POINTER_FLAG_INRANGE |
                                   POINTER_FLAG_CONFIDENCE;
        SetTouchpadLocation(pointerInfo, widthHimetric, heightHimetric, x, y);
        break;
    case LI_TOUCH_EVENT_DOWN:
    case LI_TOUCH_EVENT_MOVE:
        pointerInfo.pointerFlags = buttonFlags | TouchpadLogic::PT_TOUCHPAD_FLAG_ACTIVE;
        SetTouchpadLocation(pointerInfo, widthHimetric, heightHimetric, x, y);
        break;
    case LI_TOUCH_EVENT_UP:
    case LI_TOUCH_EVENT_HOVER_LEAVE:
        pointerInfo.pointerFlags = buttonFlags | TouchpadLogic::PT_TOUCHPAD_FLAG_END;
        break;
    case LI_TOUCH_EVENT_CANCEL:
    case LI_TOUCH_EVENT_CANCEL_ALL:
        pointerInfo.pointerFlags = buttonFlags | TouchpadLogic::PT_TOUCHPAD_FLAG_CANCEL;
        break;
    case LI_TOUCH_EVENT_BUTTON_ONLY:
        if (pointerInfo.pointerFlags != POINTER_FLAG_NONE)
            pointerInfo.pointerFlags |= POINTER_FLAG_CONFIDENCE;
        break;
    default:
        break;
    }
}

void UpdateTouchpadButtonState(POINTER_INFO &pointerInfo, uint8_t buttonState)
{
    // 空槽位不能挂按键位，否则会留下永远等不到结束事件的幽灵触点
    if (pointerInfo.pointerFlags == POINTER_FLAG_NONE)
    {
        pointerInfo.ButtonChangeType = POINTER_CHANGE_NONE;
        return;
    }

    const bool wasDown =
        (pointerInfo.pointerFlags & POINTER_FLAG_FIRSTBUTTON) != 0;
    const bool isDown = (buttonState & TOUCHPAD_BUTTON_PRIMARY) != 0;

    if (isDown)
        pointerInfo.pointerFlags |= POINTER_FLAG_FIRSTBUTTON;
    else
        pointerInfo.pointerFlags &= ~static_cast<DWORD>(POINTER_FLAG_FIRSTBUTTON);

    if (wasDown != isDown)
    {
        pointerInfo.ButtonChangeType = isDown ? POINTER_CHANGE_FIRSTBUTTON_DOWN
                                              : POINTER_CHANGE_FIRSTBUTTON_UP;
    }
    else
    {
        pointerInfo.ButtonChangeType = POINTER_CHANGE_NONE;
    }
}

} // namespace

TouchpadModule::TouchpadModule()
{
    LoadApi();
}

TouchpadModule::~TouchpadModule()
{
    Stop();
    if (m_user32 && m_ownsUser32)
    {
        FreeLibrary(m_user32);
        m_user32 = nullptr;
        m_ownsUser32 = false;
    }
}

void TouchpadModule::LoadApi()
{
    // user32.dll 在 GUI 进程里必然已加载；兜底 LoadLibrary 并记录所有权
    m_user32 = GetModuleHandleW(L"user32.dll");
    if (!m_user32)
    {
        m_user32 = LoadLibraryW(L"user32.dll");
        m_ownsUser32 = (m_user32 != nullptr);
    }
    if (!m_user32)
        return;

    // 优先导出名，失败回退 ordinal 2690（Win11 未文档化导出）
    m_createDevice2 = reinterpret_cast<CreateSyntheticPointerDevice2Fn>(
        reinterpret_cast<void *>(GetProcAddress(m_user32, "CreateSyntheticPointerDevice2")));
    if (!m_createDevice2)
    {
        m_createDevice2 = reinterpret_cast<CreateSyntheticPointerDevice2Fn>(
            reinterpret_cast<void *>(GetProcAddress(m_user32, MAKEINTRESOURCEA(2690))));
    }

    m_injectInput = reinterpret_cast<InjectSyntheticPointerInputFn>(
        reinterpret_cast<void *>(GetProcAddress(m_user32, "InjectSyntheticPointerInput")));
    m_destroyDevice = reinterpret_cast<DestroySyntheticPointerDeviceFn>(
        reinterpret_cast<void *>(GetProcAddress(m_user32, "DestroySyntheticPointerDevice")));
}

bool TouchpadModule::IsSupported() const
{
    return m_createDevice2 != nullptr &&
           m_injectInput != nullptr &&
           m_destroyDevice != nullptr;
}

bool TouchpadModule::Start()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_started)
        return true;

    if (!IsSupported())
    {
        Logger::Get().Warning(
            "TouchpadModule: 系统不支持 CreateSyntheticPointerDevice2(PT_TOUCHPAD)"
            "（需要 Windows 11），原生精密触控板不可用；不会降级为鼠标或触摸屏注入");
        return false;
    }

    m_started = true;
    Logger::Get().Info("TouchpadModule: 已启动 (原生精密触控板 PT_TOUCHPAD)");
    return true;
}

void TouchpadModule::Stop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ReleaseAllLocked(true);
    DestroyDeviceLocked();
    if (m_started)
        Logger::Get().Info("TouchpadModule: 已停止");
    m_started = false;
}

bool TouchpadModule::HandlesCommand(uint32_t cmd_id) const
{
    return cmd_id == SidebandProtocol::Cmd::TOUCHPAD_FRAME ||
           cmd_id == SidebandProtocol::Cmd::TOUCHPAD_CANCEL_ALL ||
           cmd_id == SidebandProtocol::Cmd::TOUCHPAD_SETTINGS_OPEN;
}

bool TouchpadModule::CommandRequiresAuth(uint32_t cmd_id) const
{
    return HandlesCommand(cmd_id);
}

uint32_t TouchpadModule::ResponseCommandFor(uint32_t cmd_id) const
{
    if (cmd_id == SidebandProtocol::Cmd::TOUCHPAD_SETTINGS_OPEN)
        return SidebandProtocol::Cmd::TOUCHPAD_SETTINGS_OPEN;
    return 0;
}

void TouchpadModule::OnClientDisconnected(SidebandSession &)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_activeSlots > 0)
        Logger::Get().Info("TouchpadModule: 客户端断开，取消全部活跃触控板触点");
    ReleaseAllLocked(true);
}

void TouchpadModule::OnCommand(SidebandSession &session,
                               uint32_t cmd_id,
                               uint32_t req_id,
                               const uint8_t *payload,
                               uint32_t payload_len)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    switch (cmd_id)
    {
    case SidebandProtocol::Cmd::TOUCHPAD_FRAME:
    {
        if (!IsSupported())
            return;

        TouchpadLogic::TouchpadFrame frame;
        if (!TouchpadLogic::ParseTouchpadFrame(payload, static_cast<size_t>(payload_len), frame))
        {
            Logger::Get().Warning("TouchpadModule: 非法 TOUCHPAD_FRAME len=", payload_len);
            return;
        }
        HandleFrameLocked(frame);
        return;
    }
    case SidebandProtocol::Cmd::TOUCHPAD_CANCEL_ALL:
        if (!IsSupported())
            return;
        Logger::Get().Debug("TouchpadModule: 收到 TOUCHPAD_CANCEL_ALL");
        ReleaseAllLocked(true);
        return;
    case SidebandProtocol::Cmd::TOUCHPAD_SETTINGS_OPEN:
        HandleSettingsOpenLocked(session, req_id);
        return;
    default:
        return;
    }
}

void TouchpadModule::OnTick()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_device || m_activeSlots == 0 || !m_injectInput)
        return;

    const ULONGLONG now = GetTickCount64();
    if (m_lastInjectTick64 != 0 && now - m_lastInjectTick64 < kRepeatIntervalMs)
        return;

    UpdateTimestampsLocked();
    if (!m_injectInput(m_device, m_slots, m_activeSlots))
    {
        Logger::Get().Warning("TouchpadModule: 重放活跃触点失败 err=", GetLastError());
    }
    m_lastInjectTick64 = now;
}

bool TouchpadModule::EnsureDeviceLocked(uint16_t widthMm, uint16_t heightMm, bool allowCreate)
{
    if (!IsSupported())
        return false;

    const ULONG widthHimetric = TouchpadLogic::MmToHimetric(
        TouchpadLogic::ClampTouchpadSizeMm(widthMm, TouchpadLogic::DEFAULT_TOUCHPAD_WIDTH_MM));
    const ULONG heightHimetric = TouchpadLogic::MmToHimetric(
        TouchpadLogic::ClampTouchpadSizeMm(heightMm, TouchpadLogic::DEFAULT_TOUCHPAD_HEIGHT_MM));

    // 仅在空闲（0 活跃触点）且物理尺寸变化时销毁重建
    if (m_device && m_activeSlots == 0 &&
        (m_deviceWidthHimetric != widthHimetric || m_deviceHeightHimetric != heightHimetric))
    {
        Logger::Get().Info("TouchpadModule: 空闲时物理尺寸变化 ",
                           m_deviceWidthHimetric, "x", m_deviceHeightHimetric,
                           " -> ", widthHimetric, "x", heightHimetric,
                           " HIMETRIC，重建合成触控板设备");
        DestroyDeviceLocked();
    }

    if (!m_device)
    {
        if (!allowCreate)
            return false;

        SyntheticDeviceCreationParams params{};
        params.pointerType = PT_TOUCHPAD;
        params.maxCount = TouchpadLogic::MAX_TOUCHPAD_CONTACTS;
        params.feedbackMode = POINTER_FEEDBACK_NONE;
        params.hMonitor = nullptr;
        params.deviceWidth = widthHimetric;
        params.deviceHeight = heightHimetric;
        params.options = SDCO_PHYSICAL_SIZE;

        HSYNTHETICPOINTERDEVICE device = m_createDevice2(&params);
        if (!device)
        {
            Logger::Get().Warning("TouchpadModule: 创建合成 PT_TOUCHPAD 设备失败 err=",
                                  GetLastError());
            return false;
        }

        m_device = device;
        m_deviceWidthHimetric = widthHimetric;
        m_deviceHeightHimetric = heightHimetric;
        Logger::Get().Info("TouchpadModule: 已创建合成 PT_TOUCHPAD 设备 ",
                           widthHimetric / 100, "x", heightHimetric / 100,
                           " mm (", widthHimetric, "x", heightHimetric, " HIMETRIC)");
    }

    return true;
}

void TouchpadModule::DestroyDeviceLocked()
{
    if (m_device && m_destroyDevice)
    {
        m_destroyDevice(m_device);
        Logger::Get().Info("TouchpadModule: 已销毁合成 PT_TOUCHPAD 设备");
    }
    m_device = nullptr;
    m_deviceWidthHimetric = 0;
    m_deviceHeightHimetric = 0;
    m_lastInjectTick64 = 0;
}

void TouchpadModule::ReleaseAllLocked(bool injectCancel)
{
    if (m_activeSlots > 0 && m_device && injectCancel && m_injectInput)
    {
        // 阶段 1（REJECT）：先声明活跃触点不可信（INRANGE|INCONTACT, CONFIDENCE=0），
        // 中止 Windows PTP 的轻触/手势识别，确保后续 CANCEL_ALL 不被误判为多指轻触。
        for (uint32_t i = 0; i < m_activeSlots; ++i)
        {
            if (m_slots[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE)
                continue;
            const DWORD buttonFlags =
                m_slots[i].touchInfo.pointerInfo.pointerFlags & kTouchpadButtonFlags;
            m_slots[i].touchInfo.pointerInfo.pointerFlags =
                buttonFlags | TouchpadLogic::PT_TOUCHPAD_FLAG_REJECT;
            m_slots[i].touchInfo.touchMask = TOUCH_MASK_NONE;
        }
        UpdateTimestampsLocked();
        m_injectInput(m_device, m_slots, m_activeSlots);

        // 阶段 2（CANCEL）：注入 CANCELED（0x8000，不含 CONFIDENCE）抬起全部触点。
        for (uint32_t i = 0; i < m_activeSlots; ++i)
        {
            if (m_slots[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE)
                continue;
            PopulateTouchpadPointerInfo(m_slots[i].touchInfo.pointerInfo,
                                        LI_TOUCH_EVENT_CANCEL_ALL,
                                        0.0f, 0.0f,
                                        m_deviceWidthHimetric, m_deviceHeightHimetric);
            m_slots[i].touchInfo.touchMask = TOUCH_MASK_NONE;
        }
        UpdateTimestampsLocked();
        if (!m_injectInput(m_device, m_slots, m_activeSlots))
        {
            Logger::Get().Warning("TouchpadModule: 取消全部活跃触点注入失败 err=",
                                  GetLastError());
            // 回退 0x0000（POINTER_FLAG_NONE）重试一次
            for (uint32_t i = 0; i < m_activeSlots; ++i)
            {
                if (m_slots[i].touchInfo.pointerInfo.pointerFlags == POINTER_FLAG_NONE)
                    continue;
                m_slots[i].touchInfo.pointerInfo.pointerFlags = POINTER_FLAG_NONE;
            }
            UpdateTimestampsLocked();
            if (!m_injectInput(m_device, m_slots, m_activeSlots))
            {
                Logger::Get().Warning("TouchpadModule: 取消全部活跃触点回退注入失败 err=",
                                      GetLastError());
            }
        }
    }

    std::memset(m_slots, 0, sizeof(m_slots));
    std::memset(m_clientPointerIds, 0, sizeof(m_clientPointerIds));
    m_activeSlots = 0;
    m_lastTimestampMs = 0;
    m_lastInjectTick64 = 0;
}

void TouchpadModule::HandleFrameLocked(const TouchpadLogic::TouchpadFrame &frame)
{
    if (frame.count == 0)
        return;

    bool hasCancelAll = false;
    for (uint8_t i = 0; i < frame.count; ++i)
    {
        if (frame.contacts[i].eventType == LI_TOUCH_EVENT_CANCEL_ALL)
        {
            hasCancelAll = true;
            break;
        }
    }

    if (hasCancelAll)
    {
        if (m_device)
            ReleaseAllLocked(true);
        return;
    }

    if (!EnsureDeviceLocked(frame.widthMm, frame.heightMm, true))
        return;

    CompactSlotsLocked();

    POINTER_TYPE_INFO *updated[TouchpadLogic::MAX_TOUCHPAD_CONTACTS] = {};

    for (uint8_t i = 0; i < frame.count; ++i)
    {
        const TouchpadLogic::TouchpadContact &contact = frame.contacts[i];
        if (contact.eventType < LI_TOUCH_EVENT_DOWN ||
            contact.eventType > LI_TOUCH_EVENT_BUTTON_ONLY)
        {
            Logger::Get().Warning("TouchpadModule: 忽略未知触点事件类型 ",
                                  static_cast<uint32_t>(contact.eventType));
            continue;
        }

        POINTER_TYPE_INFO *pointer =
            FindOrAllocateSlotLocked(contact.pointerId, contact.eventType);
        if (!pointer)
        {
            // BUTTON_ONLY 没有已有指针可更新，直接跳过；其余情况已记录警告
            if (contact.eventType == LI_TOUCH_EVENT_BUTTON_ONLY)
                continue;
            Logger::Get().Warning("TouchpadModule: 无可用槽位，取消全部活跃触点");
            ReleaseAllLocked(true);
            return;
        }

        pointer->type = PT_TOUCHPAD;
        POINTER_TOUCH_INFO &touchInfo = pointer->touchInfo;
        touchInfo.pointerInfo.pointerType = PT_TOUCHPAD;

        PopulateTouchpadPointerInfo(touchInfo.pointerInfo,
                                    contact.eventType,
                                    contact.x, contact.y,
                                    m_deviceWidthHimetric, m_deviceHeightHimetric);
        UpdateTouchpadButtonState(touchInfo.pointerInfo, frame.buttonState);

        touchInfo.touchMask = TOUCH_MASK_NONE;
        if (touchInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT)
        {
            if (contact.pressure != 0.0f)
            {
                touchInfo.touchMask |= TOUCH_MASK_PRESSURE;
                touchInfo.pressure =
                    static_cast<UINT32>(contact.pressure * 1024.0f);
            }
            else
            {
                touchInfo.pressure = 512;
            }
        }
        else
        {
            touchInfo.pressure = 0;
            touchInfo.rcContact = {};
        }
        touchInfo.orientation = 0;

        updated[i] = pointer;
    }

    if (m_activeSlots == 0)
        return;

    UpdateTimestampsLocked();
    if (!m_injectInput(m_device, m_slots, m_activeSlots))
    {
        Logger::Get().Warning("TouchpadModule: 注入触控板帧失败 err=", GetLastError());
    }

    for (uint8_t i = 0; i < frame.count; ++i)
    {
        if (updated[i])
            FinishContactLocked(updated[i], frame.contacts[i].eventType);
    }

    CompactSlotsLocked();
    m_lastInjectTick64 = GetTickCount64();
}

void TouchpadModule::HandleSettingsOpenLocked(SidebandSession &session, uint32_t req_id)
{
    std::string resp;

    if (!IsSupported())
    {
        resp = R"({"ok":false,"error":"unsupported"})";
    }
    else
    {
        // 已有设备则保持其当前尺寸；仅在未创建时按默认 120x70 mm 创建
        bool deviceReady = (m_device != nullptr);
        if (!deviceReady)
        {
            deviceReady = EnsureDeviceLocked(TouchpadLogic::DEFAULT_TOUCHPAD_WIDTH_MM,
                                             TouchpadLogic::DEFAULT_TOUCHPAD_HEIGHT_MM,
                                             true);
        }

        if (!deviceReady)
        {
            resp = R"({"ok":false,"error":"create_device_failed"})";
        }
        else
        {
            HINSTANCE result = ShellExecuteW(nullptr, L"open",
                                             L"ms-settings:devices-touchpad",
                                             nullptr, nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(result) > 32)
            {
                Logger::Get().Info("TouchpadModule: 已打开 Windows 触控板设置页");
                resp = R"({"ok":true})";
            }
            else
            {
                Logger::Get().Warning("TouchpadModule: 打开 Windows 触控板设置页失败 code=",
                                      static_cast<intptr_t>(reinterpret_cast<INT_PTR>(result)));
                resp = R"({"ok":false,"error":"shell_execute_failed"})";
            }
        }
    }

    std::vector<uint8_t> payload(resp.begin(), resp.end());
    session.SendCommand(SidebandProtocol::Cmd::TOUCHPAD_SETTINGS_OPEN, req_id, payload);
}

void TouchpadModule::CompactSlotsLocked()
{
    uint32_t write = 0;
    for (uint32_t read = 0; read < m_activeSlots; ++read)
    {
        if (m_slots[read].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE)
        {
            if (write != read)
            {
                m_slots[write] = m_slots[read];
                m_clientPointerIds[write] = m_clientPointerIds[read];
            }
            ++write;
        }
    }
    for (uint32_t i = write; i < m_activeSlots; ++i)
    {
        std::memset(&m_slots[i], 0, sizeof(m_slots[i]));
        m_clientPointerIds[i] = 0;
    }
    m_activeSlots = write;
}

uint32_t TouchpadModule::FindUnusedInjectionIdLocked() const
{
    for (uint32_t candidate = 0; candidate < TouchpadLogic::MAX_TOUCHPAD_CONTACTS; ++candidate)
    {
        bool used = false;
        for (uint32_t i = 0; i < m_activeSlots; ++i)
        {
            if (m_slots[i].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE &&
                m_slots[i].touchInfo.pointerInfo.pointerId == candidate)
            {
                used = true;
                break;
            }
        }
        if (!used)
            return candidate;
    }
    return TouchpadLogic::MAX_TOUCHPAD_CONTACTS;
}

POINTER_TYPE_INFO *TouchpadModule::FindOrAllocateSlotLocked(uint32_t pointerId, uint8_t eventType)
{
    for (uint32_t i = 0; i < m_activeSlots; ++i)
    {
        if (m_clientPointerIds[i] == pointerId &&
            m_slots[i].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE)
        {
            if (eventType == LI_TOUCH_EVENT_DOWN &&
                (m_slots[i].touchInfo.pointerInfo.pointerFlags &
                 POINTER_FLAG_INCONTACT))
            {
                Logger::Get().Warning("TouchpadModule: 触控板 pointerId=", pointerId,
                                      " 已处于按下状态，客户端可能丢失了 UP/CANCEL");
            }
            return &m_slots[i];
        }
    }

    if (eventType != LI_TOUCH_EVENT_HOVER && eventType != LI_TOUCH_EVENT_DOWN)
    {
        Logger::Get().Warning("TouchpadModule: 收到未激活 pointerId=", pointerId,
                              " 的事件 ", static_cast<uint32_t>(eventType),
                              "，客户端可能丢失了 DOWN/HOVER");
        // BUTTON_ONLY 不携带触点状态，只能更新已有指针，不能新建幽灵槽位
        if (eventType == LI_TOUCH_EVENT_BUTTON_ONLY)
            return nullptr;
    }

    if (m_activeSlots >= TouchpadLogic::MAX_TOUCHPAD_CONTACTS)
        return nullptr;

    const uint32_t injectionId = FindUnusedInjectionIdLocked();
    if (injectionId >= TouchpadLogic::MAX_TOUCHPAD_CONTACTS)
        return nullptr;

    const uint32_t index = m_activeSlots++;
    std::memset(&m_slots[index], 0, sizeof(m_slots[index]));
    m_slots[index].type = PT_TOUCHPAD;
    m_slots[index].touchInfo.pointerInfo.pointerType = PT_TOUCHPAD;
    m_slots[index].touchInfo.pointerInfo.pointerId = injectionId;
    m_clientPointerIds[index] = pointerId;
    return &m_slots[index];
}

void TouchpadModule::FinishContactLocked(POINTER_TYPE_INFO *pointer, uint8_t eventType)
{
    if (!pointer)
        return;

    pointer->touchInfo.pointerInfo.pointerFlags &= ~kEdgeTriggeredPointerFlags;
    pointer->touchInfo.pointerInfo.ButtonChangeType = POINTER_CHANGE_NONE;

    if (TouchpadEventEndsPointer(eventType))
    {
        const size_t index = static_cast<size_t>(pointer - m_slots);
        if (index < TouchpadLogic::MAX_TOUCHPAD_CONTACTS)
        {
            m_clientPointerIds[index] = 0;
            std::memset(pointer, 0, sizeof(*pointer));
        }
    }
}

void TouchpadModule::UpdateTimestampsLocked()
{
    DWORD timestampMs = GetTickCount();
    if (timestampMs == 0)
        timestampMs = 1;

    if (m_lastTimestampMs != 0 &&
        static_cast<LONG>(timestampMs - m_lastTimestampMs) <= 0)
    {
        timestampMs = (m_lastTimestampMs == MAXDWORD) ? 1 : m_lastTimestampMs + 1;
    }

    for (uint32_t i = 0; i < m_activeSlots; ++i)
    {
        if (m_slots[i].touchInfo.pointerInfo.pointerFlags != POINTER_FLAG_NONE)
            m_slots[i].touchInfo.pointerInfo.dwTime = timestampMs;
    }

    m_lastTimestampMs = timestampMs;
}
