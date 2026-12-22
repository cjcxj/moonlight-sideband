#pragma once

#include <winsock2.h>
#include <windows.h>

#include "ISidebandModule.hpp"
#include "TouchpadLogic.hpp"

#include <cstdint>
#include <mutex>

/**
 * TouchpadModule - 屏幕原生精密触控板（PT_TOUCHPAD 合成指针注入）
 *
 * 支持指令（均需令牌认证）：
 *   - Cmd 40 TOUCHPAD_FRAME:        批量触点帧（小端 8 + 20*N 字节）
 *   - Cmd 41 TOUCHPAD_CANCEL_ALL:   取消全部活跃触点
 *   - Cmd 42 TOUCHPAD_SETTINGS_OPEN: 确保合成 PT_TOUCHPAD 设备存在后打开
 *                                    ms-settings:devices-touchpad，回 JSON 结果
 *
 * 严格约束：仅使用 CreateSyntheticPointerDevice2(PT_TOUCHPAD) 原生注入，
 * 绝不降级为鼠标或触摸屏（PT_TOUCH）注入。系统不支持时 Start() 返回 false，
 * 不影响其他模块，HELLO 中 native_touchpad 为 false。
 */
class TouchpadModule : public ISidebandModule
{
public:
    TouchpadModule();
    ~TouchpadModule() override;

    const char *GetName() const override { return "Touchpad"; }

    bool Start() override;
    void Stop() override;

    bool HandlesCommand(uint32_t cmd_id) const override;
    bool CommandRequiresAuth(uint32_t cmd_id) const override;
    uint32_t ResponseCommandFor(uint32_t cmd_id) const override;

    void OnClientDisconnected(SidebandSession &session) override;
    void OnCommand(SidebandSession &session,
                   uint32_t cmd_id,
                   uint32_t req_id,
                   const uint8_t *payload,
                   uint32_t payload_len) override;
    void OnTick() override;

    // 系统是否支持 CreateSyntheticPointerDevice2(PT_TOUCHPAD) 原生注入。
    // 供 SidebandServer 在 HELLO 响应中动态查询。
    bool IsSupported() const;

private:
    // CreateSyntheticPointerDevice2 的参数结构（Win11 未在旧 SDK 中公开）。
    struct SyntheticDeviceCreationParams
    {
        POINTER_INPUT_TYPE pointerType;
        ULONG maxCount;
        POINTER_FEEDBACK_MODE feedbackMode;
        HMONITOR hMonitor;
        ULONG deviceWidth;
        ULONG deviceHeight;
        ULONG options;
    };

    using CreateSyntheticPointerDevice2Fn =
        HSYNTHETICPOINTERDEVICE(WINAPI *)(SyntheticDeviceCreationParams *);
    using InjectSyntheticPointerInputFn =
        BOOL(WINAPI *)(HSYNTHETICPOINTERDEVICE, const POINTER_TYPE_INFO *, UINT32);
    using DestroySyntheticPointerDeviceFn =
        void(WINAPI *)(HSYNTHETICPOINTERDEVICE);

    // 动态加载 user32.dll 导出
    void LoadApi();

    bool EnsureDeviceLocked(uint16_t widthMm, uint16_t heightMm, bool allowCreate);
    void DestroyDeviceLocked();
    void ReleaseAllLocked(bool injectCancel);

    void HandleFrameLocked(const TouchpadLogic::TouchpadFrame &frame);
    void HandleSettingsOpenLocked(SidebandSession &session, uint32_t req_id);

    void CompactSlotsLocked();
    uint32_t FindUnusedInjectionIdLocked() const;
    POINTER_TYPE_INFO *FindOrAllocateSlotLocked(uint32_t pointerId, uint8_t eventType);
    void FinishContactLocked(POINTER_TYPE_INFO *pointer, uint8_t eventType);
    void UpdateTimestampsLocked();

    HMODULE m_user32 = nullptr;
    bool m_ownsUser32 = false;
    CreateSyntheticPointerDevice2Fn m_createDevice2 = nullptr;
    InjectSyntheticPointerInputFn m_injectInput = nullptr;
    DestroySyntheticPointerDeviceFn m_destroyDevice = nullptr;

    HSYNTHETICPOINTERDEVICE m_device = nullptr;
    ULONG m_deviceWidthHimetric = 0;
    ULONG m_deviceHeightHimetric = 0;

    POINTER_TYPE_INFO m_slots[TouchpadLogic::MAX_TOUCHPAD_CONTACTS]{};
    uint32_t m_clientPointerIds[TouchpadLogic::MAX_TOUCHPAD_CONTACTS]{};
    uint32_t m_activeSlots = 0;

    DWORD m_lastTimestampMs = 0;
    ULONGLONG m_lastInjectTick64 = 0;

    bool m_started = false;
    mutable std::mutex m_mutex;
};
