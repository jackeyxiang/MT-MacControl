# MacHead 显示器亮度与音量控制

在 MacHead 中新增的外接显示器控制能力：通过 DDC/CI 硬件调节显示器亮度、音量与静音，内置屏 / Apple 屏使用原生亮度接口，系统输出音量走 CoreAudio。所有入口（菜单栏、偏好设置、Web 控制台、CLI）共用同一套控制层。

## 1. 功能范围

| 显示器类型 | 亮度 | 音量 / 静音 | 实现方式 |
|---|---|---|---|
| Apple Silicon 外接屏 | ✅ 硬件 | ✅ 硬件（显示器扬声器） | IOAVService + IORegistry 匹配（DDC/CI） |
| Intel Mac 外接屏 | ✅ 硬件 | ✅ 硬件 | IOKit IOI2CInterface（DDC/CI） |
| 内置屏 / Apple 显示器 | ✅ 原生 | ✅ 系统输出 | DisplayServices（dlsym）+ CoreAudio |
| 不支持 DDC 的外接屏 | ⚠️ Gamma 软件调光 | ✅ 系统输出 | CGSetDisplayTransferByTable + CoreAudio |
| 虚拟屏（含无头模式占位屏） | — 不显示 | — 不显示 | 已从控制列表排除 |

限制：

- 虚拟屏（例如纯无头模式下 MacHead 创建的 `MacHead Virtual Display`）没有物理面板，亮度 / Gamma 与 DDC 调节均无实际意义，已从菜单栏、偏好设置、Web 控制台和 CLI 的显示器列表中统一排除。该过滤仅作用于控制 UI，不影响无头模式的虚拟屏创建与保活。

- DDC/CI 需要显示器本身支持并在 OSD 菜单中开启；部分 HDMI 口（特别是 M1/M2 Mac 的内置 HDMI）不支持 DDC，需改用 USB-C / DisplayPort。
- 音量控制针对**显示器自己的扬声器**。如果显示器没有音箱，DDC 音量值可能始终为 0；此时可用系统输出音量。
- Gamma 软件调光降低的是图像亮度而非背光，可能影响色彩准确度；亮度下限限制在约 15%。
- 亮度 / 音量值按「显示器名称 + 厂商 + 型号 + 序列号」持久化，重启后可恢复。

## 2. 使用方式

### 菜单栏

- 左键点击菜单栏图标 → 弹出面板中的「显示器亮度与音量」区域，每台显示器各有亮度滑块、音量滑块和静音按钮。
- 右键点击菜单栏图标 → 「显示器控制」子菜单，可对首选显示器快速 ±10% 调节。

### 偏好设置

「显示器与状态」页签 → 「显示器亮度与音量控制」：

- 启用 / 关闭显示器控制
- 启动时恢复上次设置
- 与菜单栏相同的实时滑块

### Web 控制台（需先在偏好设置中启用 Web 服务）

```
GET  /api/displays
POST /api/display/brightness   id=<显示器ID|all>&value=<0-100>
POST /api/display/volume       id=<显示器ID|all>&value=<0-100>
POST /api/display/mute         id=<显示器ID|all>
```

同时接受 JSON 请求体，例如 `{"id": 2, "value": 60}`。控制台首页会自动显示显示器控制卡片。

### CLI

```
machead displays                     # 列出显示器、控制方式与当前亮度/音量
machead ddc                          # 诊断：打印每个外接屏的 DDC 原始 current/max（排查回读问题）
machead brightness 2 60              # 指定显示器亮度 60%
machead brightness all 40            # 所有显示器亮度 40%
machead volume 2 30                  # 显示器音量 30%
machead mute 2                       # 切换静音
```

CLI 直接访问 DDC/CI，不要求 MacHead 主程序正在运行。

## 3. 实现要点

- `Sources/DDCControl.swift`
  - Apple Silicon：遍历 IORegistry 中的 `AppleCLCD2` / `IOMobileFramebufferShim` 获取 EDID、序列号、显示路径，与 `DCPAVServiceProxy`（Location=External）创建的 `IOAVService` 做加权匹配；通过 `IOAVServiceWriteI2C` / `IOAVServiceReadI2C` 读写 VCP 码。
  - Intel：`CGSServiceForDisplayNumber` 或 `IOFRAMEBUFFER_CONFORMSTO` 匹配 framebuffer port，通过 `IOI2CSendRequest` 读写 DDC/CI。
  - VCP 码：亮度 `0x10`、对比度 `0x12`、音量 `0x62`、静音 `0x8D`。
  - 所有 I2C 操作在单一串行队列上执行，带重试与校验和验证。
- `Sources/DisplayControlManager.swift`
  - 统一状态模型、稳定性 ID、持久化、软件调光、CoreAudio 系统音量、显示器热插拔重新扫描。
  - `DisplayServices` 是私有框架且部分系统无独立 dylib，使用 `dlopen` + `dlsym` 动态获取原生亮度函数，避免强链接。
  - **混合亮度调光（对齐 MonitorControl combined brightness）**：滑块 0–50% 走 Gamma 软件调光（连续、可到全黑），50–100% 才走 DDC 硬件背光。DDC 回读归一化值经 `joinBrightness()` 反推为滑块值，低段 DDC 恒为 0 时用持久化值还原；DDC 最大值限幅 100（`DDC_MAX_DETECT_LIMIT`），Gamma 系数直接取归一化值（去掉 0.15 下限），因此滑块 0% 能真正全黑、低亮区线性灵敏。纯 DDC 硬件背光有物理下限（多数屏最低仍 15–30%），这是原先"拖到底也不黑、低段不灵敏"的根因。
  - **写入合并（对齐 MonitorControl `writeDDCNextValue` / `asyncPerformWriteDDCValues`）**：滑块拖动每帧调用 setBrightness/setVolume，若每次都往串行队列塞完整写入任务，DDC 的 I2C 延时会堆积 → 亮度延迟、音量排在后面"没反应"。改为只更新"最新值槽位"，写入任务执行时取槽位最新值，与上次写入值相同则跳过；refresh 回读后同步缓存避免误判。音量写入后回读真实设备音量校正 UI，避免滑块卡在乐观假值。
  - **Gamma 低段回读修正**：滑块 <50% 时 DDC 恒写 0，但部分显示器（如 Dell P2415Q）会忽略 0 并把当前亮度当满值回报，`joinBrightness()` 若用该回读会把 UI 跳回 100%。修正为低段无条件采用持久化滑块值，只有 DDC 硬件段才用回读反推 —— 解决"刷新一下滑块跳到最大、实际亮度没变"。
  - **音量按声音出口动态选通道**：每次 refresh 检查默认输出设备是否暴露可写 `VolumeScalar`，据此选通道（eqMac 开/关会切换默认输出，必须动态判断）：
    - 默认输出**无** VolumeScalar（DP/HDMI 显示器直通，如 `DELL P2415Q`）→ 走 **DDC VCP `0x62`**，直接调显示器喇叭音量，这是标准通道，**无需 eqMac 驱动**。实测写 30/60/90 回读一致。
    - 默认输出**有** VolumeScalar（eqMac 虚拟设备 / USB 声卡 / 内置扬声器）→ 走 **CoreAudio**，控制该设备的音量。
    - 修复历史教训：曾因 eqMac 场景把 DDC 音量彻底移除，导致退出 eqMac 后无任何通道；也曾在默认设备有 VolumeScalar 时误走 DDC。现在两者按出口自动切换。UI 提示会标明当前通道与设备名。
- `Sources/DisplayControlView.swift`、`WebServer.swift`、`Dashboard.html`、`main.swift`
  - 分别为菜单栏 / 偏好设置 UI、HTTP API、Web 控制台、CLI 提供入口。

## 4. 构建

```bash
cd MacHead
./build.sh --no-install
```

构建脚本为本功能新增 `-framework CoreDisplay`，并为适配新版 Xcode 的 SwiftUI 宏增加 `-disable-sandbox`。`DisplayServices` 不走链接器，使用运行时动态加载。

## 5. 显示器回读失败的处理与排查

部分显示器（Dell P2415Q 等）DDC/CI 写入正常，但 `Get VCP Feature Reply` 的 `reply[2]/reply[3]` 不符合 MCCS 规范，导致回读失败。本版本已做三处兼容处理：

- **回读校验只验 checksum**（对齐 MonitorControl 的 ARM 实现），不再强制 `reply[2]==0x02`、`reply[3]==0x00`；数值区 `max==0` 仍判为不支持。
- **回读失败不隐藏滑块**：亮度滑块保留，拖动仍直接写入显示器；音量回读失败时自动切换为**系统输出**，`mute` 一并走 CoreAudio，滑块旁显示提示。
- **DP/HDMI 显示器音箱（eqMac 同类问题）**：CoreAudio 探测证实 DisplayPort 显示器（transport=`dprt`）不暴露 `VolumeScalar` / `VolumeDecibels`，系统音量与 DDC 都读不到写不进 —— 这正是 eqMac 用虚拟声卡 + 软件增益接管的原因。本版本采用轻量方案：当默认输出设备无音量属性时，自动回退到**内置扬声器**（或任意可写音量的设备，含 eqMac/虚拟声卡）作为音量代理，滑块旁显示实际控制的设备名；仅当默认输出设备本身可写音量时才走 DDC 显示器音量。参考：[bitgapp/eqMac](https://github.com/bitgapp/eqMac)（`Output.swift` / `Volume.swift` / `VolumeConverter.swift`）。

排查步骤（在接了目标显示器的机器上）：

```bash
./build.sh --no-install
./MacHead.app/Contents/MacOS/MacHead displays     # 看类型是否 DDC/CI、亮度是否可读
./MacHead.app/Contents/MacOS/MacHead ddc          # 关键：打印原始 current/max，确认 DDC 回读是否达标
./MacHead.app/Contents/MacOS/MacHead brightness <id> 55
./MacHead.app/Contents/MacOS/MacHead displays     # 回读是否为 55%
./MacHead.app/Contents/MacOS/MacHead volume <id> 30
```

**"亮度显示 100% 却不是最亮 / 拖到底不黑 / 不灵敏"**：本版本已改为混合调光（0–50% Gamma 低亮全黑、50–100% DDC 背光），滑块 0% 应能全黑、100% 应最亮。若仍不对，先跑 `machead ddc` 看亮度原始值：

- 滑块 0% 时 `brightness current` 应为 0；滑块 100% 时 `current` 应等于 `max`。
- 若 `max` 远大于 100（如 65535），说明该屏回包异常，代码已限幅到 100，滑块应仍能覆盖全程。
- 若 `current` 始终不随写入变化，是 DDC 写入被该屏忽略（DDC/CI 未真正开启，或走的是 HDMI/USB-C 转接），需在显示器 OSD 里开启 DDC/CI。

若 `displays` 里类型是"软件"而非 DDC/CI，说明 `IOAVService` 没匹配上该显示器（EDID/序列号/IORegistry 路径评分不足）；若类型是 DDC/CI 但亮度回读失败，多半是回包格式问题，可直接用 `brightness` 写入验证是否生效。音量旁出现"显示器无音量通道，此处控制「XXX」"提示属正常降级，不代表故障 —— 拖动滑块会改变提示中那台设备的真实音量。

验证音量代理是否生效（macOS 内置扬声器为例）：

```bash
# 设置前后分别读内置扬声器音量，应随滑块变化
swift -e 'import CoreAudio; var a=AudioObjectPropertyAddress(mSelector:kAudioDevicePropertyVolumeScalar,mScope:kAudioObjectPropertyScopeOutput,mElement:0); var v:Float32=0; var z=UInt32(4); AudioObjectGetPropertyData(105,&a,0,nil,&z,&v); print(v)'
./MacHead.app/Contents/MacOS/MacHead volume all 60
```

## 6. 本机验证记录（2026-12-03）

- 环境：macOS 27.2.1 / Apple Silicon（iMac21,2），外接 PHL 272P7V。
- DDC 读取：VCP 0x10 返回 current=17 / max=100（首次探针），后续读取 35%。
- CLI：`machead displays` 正确识别 DDC/CI 类型与亮度/音量；`machead brightness 2 35` 与 `machead brightness all 35` 写入成功并回读一致。
- 通用二进制（arm64 + x86_64）构建通过。
- 音量代理验证（同日 20:55）：默认输出 PHL 272P7V（transport=dprt）无 VolumeScalar；`volume all 73` 后内置扬声器音量从 0.311 → 0.73，`displays` 回读 73%，一致；测试后恢复 31%。此验证覆盖 eqMac 同类场景。
- 混合调光验证（同日 21:10）：PHL 272P7V 滑块写入 0/25/50/75/100%，DDC 原始 current 依次为 0/0/0/50/100（max=100），符合 0–50% Gamma、50–100% DDC 的两段映射；`displays` 回读与写入值逐档一致（0/25/50/75/100%），闭环正确。新增 `machead ddc` 诊断命令可用。
- 写入合并 + 音量回读校正验证（同日 21:20）：音量 `volume all 55` 后 CoreAudio 真实设备 scalar=0.55（写入落到目标设备）；亮度 0/30/50/80/100% 逐档回读一致；测试后恢复 42%/31%。用户现象"亮度延迟、音量没反应（Dell 36% vs 内置屏 45%）"根因为写入任务堆积 + UI 乐观值未回读校正，已修复。
- 低段回读 + 音量通道修正验证（同日 21:45）：亮度写入 0/15/30/49/50/75/100% 后跨进程刷新回读逐档一致，Gamma 低段不再跳 100%；音量 `volume all 47` 后 CoreAudio 回退设备 scalar=0.47。用户装 eqMac 后其音量旋钮生效，但 MacHead 无效 —— 根因为 eqMac 虚拟设备有 VolumeScalar，旧逻辑却判定走 DDC。测试后恢复 42%/31%。
- 动态音量通道验证（同日 22:00）：DDC 探针实测 PHL 272P7V 音量写 30/60/90 回读全部一致，证明 DP 显示器支持 VCP `0x62`。改为按默认输出动态选通道后，本机默认输出 PHL（无 VolumeScalar）走 DDC：`volume 2 65` → 显示器 VCP=65、`displays` 回读 65%，同时内置扬声器保持 0.31 不变（未误写系统音量）；独立探针确认 VCP=31（恢复后）。用户场景：eqMac 开→默认输出为 eqMac 虚拟设备→走 CoreAudio；eqMac 关→默认输出为 Dell 物理屏→走 DDC，两种情况均可控。

## 7. 版权与致谢

DDC/CI 协议处理思路参考 [MonitorControl](https://github.com/MonitorControl/MonitorControl)（MIT License，Copyright © MonitorControl contributors）。MacHead 本身采用 Apache License 2.0，完整第三方归因见 `NOTICE`。
