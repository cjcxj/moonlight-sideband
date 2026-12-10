# moonlight-sideband

集成式旁路服务后端，与 [Moonlight](https://github.com/moonlight-stream) / [Sunshine](https://github.com/LizardByte/Sunshine) 串流协议完全解耦，通过独立 TCP 通道提供：

1. **光标服务**（兼容原 [windows-cursor-streamer](../windows-cursor-streamer) 协议）
2. **显示器控制**（枚举 / 切换 / 分辨率 / 刷新率 / 缩放）
3. **声音输出控制**（枚举输出设备 / 切换默认输出 / 音量 / 静音）
4. **鼠标模式建议**（识别全屏游戏 / 指针捕获，建议安卓端用绝对或相对模式）
5. **更多功能**（模块化扩展）

## 设计原则

- **不修改底层**：不动 `moonlight-common-c`、不动 `Sunshine` 主线
- **完全向后兼容**：与原 `CursorMonitor.exe` 协议兼容，现有 Android 客户端无需修改
- **模块化**：每个功能以 `ISidebandModule` 实现的形式注册，可独立启停

## 与 Moonlight 客户端联动

- **传统光标推送**（兼容原 `windows-cursor-streamer` 协议）：Moonlight 主线客户端可直接接收，
  无需任何改动。
- **扩展能力**（文本插入符/键盘防遮挡、鼠标绝对/相对模式建议、显示器与音频控制）：需要配套的
  [Moonlight V+ 安卓客户端](https://github.com/cjcxj/moonlight-cjcxj)。客户端会建立独立的旁路
  TCP 通道（默认 5005）并声明所需能力；普通 Moonlight 不建立这条通道，相关指令不会触发，也不受影响。
- **与 Sunshine 版本解耦**：旁路服务不读写 Sunshine 内部实现，Sunshine 升级不影响它；串流本身
  仍需要正常的 Sunshine + Moonlight 环境。

## 架构

```
┌─────────────────────────────────────────────────────┐
│         moonlight_sideband.exe  (Windows)           │
│         用户会话常驻进程 + 托盘图标                  │
├─────────────────────────────────────────────────────┤
│  TCP Server (port 5005, 双向, WSAPoll 事件驱动)     │
│  ┌────────────────────────────────────────────────┐ │
│  │  Protocol Router                               │ │
│  │  - 普通包 (Hash != 0xFFFFFFFF) → Cursor Module │ │
│  │  - 控制包 (Hash == 0xFFFFFFFF) → 按 CmdID 路由 │ │
│  │    到唯一处理模块，并在此做令牌鉴权            │ │
│  └────────────────────────────────────────────────┘ │
│  ┌──────────────┐ ┌──────────────┐ ┌────────────┐  │
│  │ CursorModule │ │ DisplayModule│ │ AudioModule│  │
│  └──────────────┘ └──────────────┘ └────────────┘  │
└─────────────────────────────────────────────────────┘
              ↑↓ TCP 5005 (双向)
┌─────────────────────────────────────────────────────┐
│  Android (moonlight-cjcxj)                          │
│  - 现有 CursorServiceManager（无需修改即可工作）    │
│  - SidebandClient（双向指令 + 令牌认证）            │
└─────────────────────────────────────────────────────┘
```

## 安全模型：分级授权

服务默认监听所有网卡，因此**局域网内任何设备都能连上来**。由于本服务现在能切换显示器、
改分辨率和缩放、换声音输出设备，不设防是不可接受的。采用的方案是分级授权：

| 操作类型 | 是否需要令牌 | 说明 |
|---|---|---|
| 接收光标推送 | 否 | 老客户端只收不发，完全不受影响 |
| 只读查询（显示器列表、模式列表、输出设备列表） | 否 | 不改变系统状态 |
| 切换显示器 / 设分辨率 / 设缩放 / 切输出设备 / 改音量 / 改静音 | **是** | 需先用 `AUTH_REQ` 提交令牌 |

令牌在首次运行时随机生成（128 bit），写在 exe 同目录的 `moonlight_sideband.ini` 里。
把它填到 Android 端即可。连续 5 次认证失败会断开该连接。

如果你不想用令牌，可以在 ini 里设 `loopback_only=true`，此时只监听本机，
手机需要走 SSH / adb 端口转发。

## 协议

### 普通光标包（向后兼容）
```
[BodyLen(4)] [Hash(4)] [HotX(4)] [HotY(4)] [Frames(4)] [Delay(4)] [PNG...]
Hash != 0xFFFFFFFF
```

### 文本光标状态包（向后兼容，CmdID=2 老格式）
```
[BodyLen=20(4)] [0xFFFFFFFF(4)] [CmdID=2(4)] [YPercent(4)] [Height(4)] [Source(4)]
```
- `YPercent`：插入符**底边**在所在显示器内的纵向百分比（0–10000，-1=无插入符）。
  以底边为基准：下游"别让软键盘挡住当前输入行"要避开的是行底。
- `Height`：插入符高度（像素，0=未知）。老客户端按 BodyLen 只解析到 YPercent，
  尾部字段被忽略，不受影响。
- `Source`：来源标记，`0`=无、`1`=Win32 系统插入符（GUITHREADINFO）、
  `2`=MSAA/WinEvent（预留）、`3`=UI Automation（TextPattern2::GetCaretRange，
  覆盖 Chromium/Electron、Firefox、WinUI 等自绘插入符应用）。
- 注意：自绘插入符的应用通过 UIA 路径上报；两级取词均失败时才报
  "无插入符"（-1），不会拿鼠标位置冒充。

### 新控制指令包（双向）
```
[BodyLen(4)] [0xFFFFFFFF(4)] [CmdID(4)] [ReqID(4)] [PayloadLen(4)] [Payload...]
```

### 指令命名空间

| CmdID | 名称 | 方向 | Payload | 认证 | 状态 |
|---|---|---|---|---|---|
| 1 | Heartbeat | 双向 | 空 | - | ✅ 原样回包 |
| 2 | 文本光标状态 | PC→Android | 老格式 | - | ✅ |
| 3 | Hello/握手 | 双向 | JSON | - | ✅ 返回能力与认证状态 |
| 4 | 认证请求 | Android→PC | `{"token":"..."}` | - | ✅ |
| 5 | 认证响应 | PC→Android | `{"ok":bool}` | - | ✅ |
| 10 | 显示器列表请求 | Android→PC | 空 | 否 | ✅ |
| 11 | 显示器列表响应 | PC→Android | JSON | - | ✅ |
| 12 | 切换显示器 | Android→PC | JSON | **是** | ✅ |
| 13 | 当前显示器 | PC→Android | JSON | - | ✅ |
| 14 | 查询显示器模式列表 | Android→PC | JSON | 否 | ✅ |
| 15 | 模式列表响应 | PC→Android | JSON | - | ✅ |
| 16 | 设置分辨率/刷新率 | Android→PC | JSON | **是** | ✅ |
| 17 | 设置缩放 | Android→PC | JSON | **是** | ✅ |
| 30 | 输出设备列表请求 | Android→PC | 空 | 否 | ✅ |
| 31 | 输出设备列表响应 | PC→Android | JSON | - | ✅ |
| 32 | 切换默认输出设备 | Android→PC | JSON | **是** | ✅ |
| 33 | 设置音量 | Android→PC | JSON | **是** | ✅ |
| 34 | 设置静音 | Android→PC | JSON | **是** | ✅ |
| 35 | 音频写操作统一响应 | PC→Android | JSON | - | ✅ |
| 36 | 音频状态变化推送 | PC→Android | JSON | - | ✅ |
| 20-24 | Sunshine 配置 | 双向 | JSON | 是 | 计划 |
| 100+ | 用户扩展 | 双向 | 任意 | - | - |
| 102 | 扩展文本光标推送 | PC→Android | JSON（需 HELLO `caret_ext`） | - | ✅ |
| 103 | 鼠标模式建议 | PC→Android | JSON: `{"mode":"absolute"\|"relative","reason":"desktop"\|"fullscreen"\|"cursor_hidden"\|"cursor_clipped"}`（需 HELLO `mouse_mode`） | - | ✅ |

未通过认证却发送需认证指令时，服务端回一条 `CmdID=5`、
payload 为 `{"ok":false,"error":"unauthorized","cmd":<原指令>}` 的响应（`ReqID` 原样带回）。

## 模块状态

### CursorModule ✅
- 从 `windows-cursor-streamer` 移植
- 高性能光标捕获（GDI+ + 黑白底差分 + 智能描边）
- 动画光标支持（Sprite Sheet）
- 高 DPI 自适应：Windows 的光标位图固定在进程首次加载时的 DPI 档位，
  切屏/改缩放/改指针大小都不会刷新。捕获端按「光标所在显示器 DPI（标称档位）
  × 指针大小设置/32」算出目标像素尺寸；系统方案光标按句柄识别角色
  （同进程 `GetCursorInfo` 句柄 === `LoadCursor(IDC_*)`，像素比对兜底）后，
  展开方案路径，从 `.cur/.ani` 选取目标档位的图像、动画帧与热点；未指定文件的
  系统角色（如默认文本指针）从共享资源按目标尺寸复制。未识别的应用自绘光标保持原样。
- 服务端/客户端双层缓存
- 文本插入符追踪（低级钩子只置标志，实际取词在工作线程做，
  避免超时被 Windows 摘掉钩子）
- 两级插入符取词：Win32 `GUITHREADINFO` 系统插入符优先（要求
  `GUI_CARETBLINKING`），UIA `TextPattern2::GetCaretRange` 兜底
  （覆盖 Chromium/Electron、Firefox、WinUI 等自绘插入符应用）；
  底边基准 + 携带高度与来源标记（协议尾保留字段，老客户端不受影响）
- UIA 退化区间处理：零宽选区先 `ExpandToEnclosingUnit` 归一化再取
  矩形（Windows Terminal #14664 等实现返回空矩形数组），行尾向前
  借 1 字符；GetSelection 路径用 Edit 控件闸门 + WT 窗口类单点放行
  挡浏览器 DOM 选区假数据
- 与原协议 100% 兼容

### DisplayModule ✅
- CCD `QueryDisplayConfig` 枚举，支持同一 GDI source 下挂多个 target
  （如 `\\.\DISPLAY1#4352` / `#4353`）
- `EnumDisplaySettingsExW` 获取分辨率、刷新率、色深
- CCD `DisplayConfigGetDeviceInfo` 获取/设置缩放，即时生效（移植自 SetDPI）
- `SetDisplayConfig` + 供给配置精确切换到指定 target，切换后轮询验证确已生效
- 每 2 秒轮询一次显示状态并做整体 hash 比较，仅在变化时推送
  （`WM_DISPLAYCHANGE` / 客户端连接 / 切换完成可提前唤醒）
- JSON 响应包含：`id/name/adapter/x/y/w/h/refresh/bpp/scale/is_primary/is_active`

**已知限制**：
- 切换 Windows 主显示器后，Sunshine 捕获的屏幕不会自动跟随
  （需要重启 Sunshine 才能让它捕获新主显示器，这是 Sunshine 的限制）
- 切换主显示器时桌面图标位置会重排（Windows 系统行为）

### AudioModule ✅
对标 Windows 设置 → 系统 → 声音 → "选择播放声音的位置"那一页，让手机端能选声音从哪儿出。
- WASAPI `IMMDeviceEnumerator` 枚举输出端点，名称取 `PKEY_Device_FriendlyName`
  （与设置面板显示的同一条字符串）
- 每台设备带主音量（0–100，与面板滑条同一标度）、静音位、是否默认设备
- 切默认设备用 `IPolicyConfig::SetDefaultEndpoint` —— **未文档化接口**，
  Windows 自己的设置面板走的也是它，系统没有提供已文档化的替代
  - vtable 顺序错不会报错、只会调到别的方法，因此声明严格照社区还原出的权威定义，
    且调用后回查 `GetDefaultAudioEndpoint` 比对端点 ID，确认真生效才报成功
  - 同时设 `eConsole` 与 `eMultimedia`（串流抓的就是这两个角色），
    **不动 `eCommunications`**：切播放设备不该把通讯设备一起搬走
- 音量/静音走已文档化的 `IAudioEndpointVolume` 标量接口
- 每 2 秒轮询一次，对"设备列表 + 默认设备 + 音量 + 静音"整体做 hash 比较，
  仅在变化时推送（CmdID=36）；本机切设备、拔插耳机、客户端连接都会触发
- 写指令统一用 CmdID=35 回包，错误码 `not_found` / `invalid_payload` /
  `api_failed` / `not_applied` 是稳定契约

**已知限制**：
- 只列"已启用"的输出设备；被禁用的设备要到 Windows 声音面板里先启用
- 改的是**整台机器**的默认输出，不是只对本串流会话生效（Windows 没有后者这种 API）

### MouseModeModule ✅
识别当前应该用绝对模式（桌面）还是相对模式（游戏捕获指针），通过 CmdID=103
推给声明了 `"mouse_mode":true` 的客户端；未声明的老客户端不受影响。服务端只给建议，
不注入鼠标，最终切换由安卓端执行。
- 250ms 兜底轮询 + 事件唤醒：CursorModule 的低级鼠标钩子（任何鼠标输入，
  含客户端注入）与 `EVENT_SYSTEM_FOREGROUND` 会立即唤醒采样，按优先级判定：
  - 全屏应用（`QUNS_BUSY` / `QUNS_RUNNING_D3D_FULL_SCREEN`）中
    `GetCursorInfo` 的 `CURSOR_SHOWING` 位已清（游戏隐藏了光标）→ `relative`
  - `GetClipCursor` 的裁剪矩形面积 ≤ 显示器 90% 且至少一维 ≤ 95% → `relative`
  - 光标隐藏且指针被限制在前台窗口内 → `relative`（窗口化 3D 游戏）：裁剪矩形
    与前台上层窗口的客户区/整窗吻合（大窗口不再受 90%/95% 面积阈值限制），
    或前台线程的 `GUITHREADINFO.hwndCapture` 非空（只 `SetCapture` 不裁剪
    指针的引擎）。两类都复用 `cursor_clipped` 原因，细分原因只写服务端日志；
    光标可见时（拖动窗口/滚动条等临时捕获）一律不触发
  - 光标可见且未被裁剪 → `absolute`，即使 `SHQueryUserNotificationState` 仍报
    全屏（任务视图、游戏内菜单、无边框全屏都会误报；用户看得到光标时应能指哪点哪）
  - 非全屏环境光标隐藏 → `absolute`：多半是 Windows"键入时隐藏指针"，
    不能据此暂停本地光标（否则打字时手机端光标会反复闪没）
  - 只有读不到光标状态时，才用全屏标志兜底
- 前台是桌面/任务栏/任务视图等 shell 表面、或没有前台窗口（锁屏/UAC 安全桌面）时保持 `absolute`
- 采样是事件驱动的（鼠标钩子 + 前台 WinEvent 立即唤醒，限频 50ms），
  去抖确认窗只覆盖一个采样节拍：前台变化 40ms；光标可见性/裁剪变化
  60ms。游戏内 UI（Roblox 菜单/顶栏）会真实地解锁/重新捕获指针，
  一两个节拍内就跟随；单次异常读数仍会因下一个节拍不一致被丢弃
- 模式变化时推送；新客户端连上约 1 秒后（等 HELLO 能力声明）补推一次当前建议

### 未来模块 💡
- `SunshineModule` - 通过本地 `sunshine.conf` 读写配置
- `ProcessModule` - 进程查询/启动
- `ShortcutModule` - 自定义快捷键脚本

## 运行形态

**这是一个跟随用户会话的常驻进程，不是 Windows 服务** —— 这一点是刻意的。

Windows 服务自 Vista 起运行在 Session 0，与交互桌面隔离。跑在 Session 0 里的话：

- `GetCursorInfo` 和全局钩子抓不到用户桌面 → 光标功能失效
- `ChangeDisplaySettingsEx` / `SetDisplayConfig` 作用于 Session 0 的桌面而非用户实际
  在用的桌面 → 显示器控制失效

也就是说做成服务会让两个功能同时报废。要开机自启，请用**托盘右键菜单里的"开机自启"**
（写 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`，不需要管理员），
或用任务计划程序建一个"登录时触发"的任务。

托盘菜单还提供"打开日志""打开配置文件""退出"。

## 配置

首次运行会在 exe 同目录生成 `moonlight_sideband.ini`：

```ini
port=5005
loopback_only=false
log_level=INFO
log_max_bytes=5242880
token=<首次运行随机生成的 128 bit 令牌>
```

日志写在 exe 同目录的 `moonlight_sideband.log`，超过 `log_max_bytes` 后轮转为 `.log.1`。

日志分级约定（新增日志时照此判断，避免 INFO 又变成垃圾场）：

| 级别 | 放什么 | 例子 |
|---|---|---|
| `TRACE` | 逐帧/逐包细节 | 默认永不开启 |
| `DEBUG` | 诊断细节，频率跟随事件 | 显示器枚举明细、收到的每条指令、各工作线程启停 |
| `INFO` | 低频状态变化 + 用户操作的**结果** | 进程/模块启停、客户端连接、"已切换到 XXX" |
| `WARN` | 异常但已处理，服务仍正常 | API 失败有回退、认证失败、客户端失速被断开 |
| `ERROR` | 功能真的坏了，需要人介入 | 初始化失败、模块启动失败、请求执行失败、崩溃 |

判断 INFO 的标准是：**回头查"刚才发生了什么"时，想看到的就是这几行**。
显示器枚举明细一次切换会打十几行，属于 DEBUG；排查切换问题时把 `log_level`
设成 `DEBUG` 即可看到完整过程。

命令行参数仍可临时覆盖配置（`-p PORT` / `-l LEVEL` / `--loopback`）。
注意程序是 `/SUBSYSTEM:WINDOWS`，**没有控制台**，所以不会有任何 stdout 输出，
诊断信息一律看日志文件。

## 编译

### 依赖
- CMake 3.15+
- **Visual Studio 2019+ (MSVC)** —— 目前只支持 MSVC：
  代码用到 `#pragma comment(lib, ...)`、`localtime_s`、`_strtoui64`、
  以及 `/SUBSYSTEM:WINDOWS` 等 MSVC 专有设施，MinGW-w64 无法直接编译
- Windows SDK（目标 `_WIN32_WINNT=0x0601`，WSAPoll 需要）

### 步骤

```powershell
cd D:\SRC\cpp\moonlight-sideband
cmake -S . -B build
cmake --build build --config Release
```

生成 `build\moonlight_sideband.exe`。

### 单元测试（可选）

只覆盖与平台无关的纯逻辑（JSON 字段解析、协议包构造）——
这两块最容易出静默错误，又完全不需要真机验证。

```powershell
cmake -S . -B build -DSIDEBAND_BUILD_TESTS=ON
cmake --build build --target sideband_tests
ctest --test-dir build
```

## 与原 windows-cursor-streamer 的关系

| 维度 | windows-cursor-streamer | moonlight-sideband |
|---|---|---|
| 架构 | 单体 main.cpp | 模块化（ISidebandModule） |
| 通信 | 单向 PC→Android | 双向 |
| 协议 | 光标 + 文本光标 | 光标 + 文本光标 + 控制指令 |
| 安全 | 无 | 状态变更指令需令牌 |
| 扩展 | 需改主程序 | 注册新模块即可 |
| 兼容 | - | 完全兼容前者协议 |

原项目保留作为参考实现，新项目是它的超集。

## Android 端集成路线图

1. **阶段 1（已完成）**：现有 `CursorServiceManager` 无需修改即可工作
2. **阶段 2**：扩展 `CursorServiceManager` 增加 `sendCommand()` 双向通信能力
3. **阶段 3**：在 `GameMenu` 中添加"显示器控制"子菜单
   —— 需要在发送 CmdID 12/16/17 之前先发一次 `AUTH_REQ`(4) 提交 ini 里的令牌
4. **阶段 4**：根据需求添加更多功能菜单

## 设计文档

- [Android 端接入分级授权改动方案](docs/ANDROID_AUTH_INTEGRATION.md)
- [Windows 文本光标探测：覆盖场景与边界说明](docs/CARET_COVERAGE_SCENARIOS.md) — 各 Windows UI 框架/典型应用覆盖率预估、`WindTerm`/`Tai`/`v2rayN`/`Unity`/`Roblox`/锁屏等实测场景归因与排查
- [隐藏式 Windows 隐形输入法光标探针设计方案（UI-Less TSF TIP / IMM32）](docs/HIDDEN_IME_CARET_PROBE.md) — 针对 `WindTerm` / `Unity` 等纯自绘且无 UIA 文本接口应用，以及手机端 `VK_PACKET` 直出中文不弹系统候选框场景的进阶方案与边界说明

## 许可证

继承自 moonlight-cjcxj 项目。
