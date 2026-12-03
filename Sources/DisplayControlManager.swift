//  DisplayControlManager.swift
//  MacHead - 显示器亮度 / 音量统一控制层
//
//  外接屏：DDC/CI 硬件亮度、音量、静音（不支持时降级为 Gamma 软件调光）
//  内屏 / Apple 屏：DisplayServices 原生亮度 + 系统输出音量
//  所有设置按显示器持久化，可在菜单栏、偏好设置、Web 控制台与 CLI 中使用。

import Foundation
import CoreGraphics
import CoreAudio
import SwiftUI
import os.log

extension Notification.Name {
    static let displayControlStateChanged = Notification.Name("com.waffle.MacHead.displayControlStateChanged")
}

enum DisplayControlKind: String {
    case appleNative
    case ddc
    case software
}

struct DisplayControlState: Identifiable, Equatable {
    let id: CGDirectDisplayID
    let stableID: String
    let name: String
    let kind: DisplayControlKind
    let isBuiltIn: Bool
    let isVirtual: Bool
    var brightness: Double
    var brightnessMax: UInt16
    var volume: Double
    var volumeMax: UInt16
    var isMuted: Bool
    var supportsBrightness: Bool
    var supportsVolume: Bool
    /// DDC 音量不可读时切换为系统输出（音箱接在 Mac 或显示器 USB Hub 上）
    var volumeViaSystem: Bool
    var detail: String
}

/// DisplayServices 是私有框架，且部分系统里没有独立的 dylib 文件。
/// 使用 dlopen + dlsym 动态获取原生亮度函数，避免强链接依赖。
private final class NativeBrightness {
    static let shared = NativeBrightness()

    private typealias GetFunction = @convention(c) (CGDirectDisplayID, UnsafeMutablePointer<Float>?) -> Int32
    private typealias SetFunction = @convention(c) (CGDirectDisplayID, Float) -> Int32

    private let getter: GetFunction?
    private let setter: SetFunction?

    private init() {
        guard let handle = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY) else {
            getter = nil
            setter = nil
            NSLog("MacHead DDC: 无法加载 DisplayServices 框架")
            return
        }
        getter = dlsym(handle, "DisplayServicesGetBrightness").map { unsafeBitCast($0, to: GetFunction.self) }
        setter = dlsym(handle, "DisplayServicesSetBrightness").map { unsafeBitCast($0, to: SetFunction.self) }
    }

    func read(_ displayID: CGDirectDisplayID) -> Double? {
        guard let getter else { return nil }
        var brightness: Float = 0
        guard getter(displayID, &brightness) == 0 else { return nil }
        return Double(brightness)
    }

    @discardableResult
    func write(_ displayID: CGDirectDisplayID, _ value: Double) -> Bool {
        guard let setter else { return false }
        let status = setter(displayID, Float(min(max(value, 0), 1)))
        if status != 0 { NSLog("MacHead DDC: DisplayServicesSetBrightness 失败 (%d)", status) }
        return status == 0
    }
}

private let displayControlReconfigCallback: CGDisplayReconfigurationCallBack = { _, flags, _ in
    guard flags.contains([.addFlag, .removeFlag, .setModeFlag, .enabledFlag, .disabledFlag]) else { return }
    DDCControl.shared.invalidateCache()
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) {
        DisplayControlManager.shared.refresh()
    }
}

final class DisplayControlManager: ObservableObject {
    static let shared = DisplayControlManager()

    @Published private(set) var displays: [DisplayControlState] = []
    @Published private(set) var isRefreshing = false

    private let workQueue = DispatchQueue(label: "com.waffle.MacHead.displayControl", qos: .userInitiated)
    // 写入合并（对齐 MonitorControl 的 writeDDCNextValue / asyncPerformWriteDDCValues）：
    // 滑块拖动每帧都会调用 setBrightness/setVolume，若每次都往 workQueue 塞一个完整
    // 写入任务，DDC 的 I2C 延时会让队列堆积 → 亮度延迟、音量排在后面迟迟不执行。
    // 改为只更新"最新值槽位"，写入任务执行时读取槽位最新值，且与上次写入值相同则跳过。
    private let pendingQueue = DispatchQueue(label: "com.waffle.MacHead.displayControl.pending")
    private var pendingBrightness: [CGDirectDisplayID: Double] = [:]
    private var pendingVolume: [CGDirectDisplayID: Double] = [:]
    private var lastAppliedBrightness: [CGDirectDisplayID: Double] = [:]
    private var lastAppliedVolume: [CGDirectDisplayID: Double] = [:]
    private var gammaOriginals: [CGDirectDisplayID: (red: [CGGammaValue], green: [CGGammaValue], blue: [CGGammaValue], count: UInt32)] = [:]
    private var callbackRegistered = false
    private var started = false

    private init() {}

    // MARK: - 生命周期

    func start() {
        guard !started else { return }
        started = true
        if !callbackRegistered {
            CGDisplayRegisterReconfigurationCallback(displayControlReconfigCallback, nil)
            callbackRegistered = true
        }
        refresh(restoreSaved: true)
    }

    func stop() {
        if callbackRegistered {
            CGDisplayRemoveReconfigurationCallback(displayControlReconfigCallback, nil)
            callbackRegistered = false
        }
        started = false
    }

    /// 重新枚举显示器并读取当前亮度 / 音量
    func refresh(restoreSaved: Bool = false) {
        guard UserDefaults.standard.bool(forKey: "DisplayControlEnabled") else {
            DispatchQueue.main.async { self.displays = [] }
            return
        }

        let shells = Self.buildShells()
        DispatchQueue.main.async {
            self.displays = shells
            self.isRefreshing = true
        }

        workQueue.async {
            var updated = shells
            for index in updated.indices {
                let display = updated[index]
                let savedBrightness = Self.savedValue(.brightness, for: display.stableID)
                let savedVolume = Self.savedValue(.volume, for: display.stableID)
                let savedMute = UserDefaults.standard.object(forKey: Self.key(.mute, for: display.stableID)) as? Bool

                switch display.kind {
                case .appleNative:
                    if let brightness = NativeBrightness.shared.read(display.id) {
                        updated[index].brightness = brightness
                    }
                    updated[index].volume = Self.systemOutputVolume()
                    updated[index].volumeMax = 100
                    updated[index].isMuted = Self.systemOutputMuted()
                    updated[index].brightnessMax = 100
                    updated[index].detail = "DisplayServices + CoreAudio"
                case .ddc:
                    updated[index].detail = "DDC/CI"
                    if let values = DDCControl.shared.read(command: .brightness, displayID: display.id), values.max > 0 {
                        let maximum = min(max(values.max, 1), UInt16(Self.ddcMaxLimit))
                        updated[index].brightnessMax = maximum
                        let ddcNormalized = Double(min(values.current, maximum)) / Double(maximum)
                        updated[index].brightness = Self.joinBrightness(ddc: ddcNormalized, fallback: savedBrightness)
                    } else {
                        // 回读失败不隐藏滑块：保留 DDC 写入能力，UI 用持久化值占位，
                        // 拖动仍会真实写入显示器（很多显示器只写不读）。
                        updated[index].detail = "DDC 亮度不可读，可尝试直接写入"
                    }
                    // 音量按「声音实际出口」动态选通道：
                    // - 默认输出无 VolumeScalar（DP/HDMI 显示器直通，如 DELL P2415Q）→ 走 DDC VCP 0x62，
                    //   这正是显示器喇叭的标准音量通道，无需 eqMac 驱动。
                    // - 默认输出有 VolumeScalar（eqMac 虚拟设备 / USB 声卡 / 内置扬声器）→ 走 CoreAudio。
                    // eqMac 开/关会切换默认输出，故每次 refresh 都重新判断。
                    if Self.preferDDCVolume() {
                        updated[index].volumeViaSystem = false
                        if let values = DDCControl.shared.read(command: .volume, displayID: display.id), values.max > 0 {
                            updated[index].volumeMax = values.max
                            updated[index].volume = Double(values.current) / Double(values.max)
                        }
                        if let mute = DDCControl.shared.read(command: .mute, displayID: display.id) {
                            updated[index].isMuted = mute.current == 1
                        }
                        updated[index].detail = "DDC/CI（显示器音量）"
                    } else {
                        updated[index].volumeViaSystem = true
                        updated[index].volume = Self.systemOutputVolume()
                        updated[index].volumeMax = 100
                        updated[index].isMuted = Self.systemOutputMuted()
                        updated[index].detail = "CoreAudio 系统输出"
                    }
                case .software:
                    updated[index].brightness = savedBrightness ?? 1
                    updated[index].brightnessMax = 100
                    updated[index].volume = Self.systemOutputVolume()
                    updated[index].volumeMax = 100
                    updated[index].isMuted = Self.systemOutputMuted()
                    updated[index].detail = "Gamma 软件调光 + 系统音量"
                }

                if restoreSaved {
                    if let target = savedBrightness { Self.applyBrightnessLocked(Double(target), to: updated[index]) }
                    if let target = savedVolume, updated[index].supportsVolume { Self.applyVolumeLocked(Double(target), to: updated[index]) }
                    if let muted = savedMute, updated[index].supportsVolume, muted != updated[index].isMuted {
                        Self.applyMuteLocked(muted, to: updated[index])
                    }
                    if let target = savedBrightness { updated[index].brightness = target }
                    if let target = savedVolume { updated[index].volume = target }
                    if let muted = savedMute { updated[index].isMuted = muted }
                }
            }

            // 回读后同步"上次写入值"缓存：外部（显示器按键/其他软件）改动亮度后，
            // 用户再拖回该值时应能正常写入，不被去重缓存误判为重复。
            self.pendingQueue.sync {
                for display in updated {
                    self.lastAppliedBrightness[display.id] = display.brightness
                    self.lastAppliedVolume[display.id] = display.volume
                }
            }

            DispatchQueue.main.async {
                self.displays = updated
                self.isRefreshing = false
                NotificationCenter.default.post(name: .displayControlStateChanged, object: nil)
            }
        }
    }

    // MARK: - 控制接口

    func setBrightness(_ value: Double, for id: CGDirectDisplayID) {
        guard let index = displays.firstIndex(where: { $0.id == id }) else { return }
        let state = displays[index]
        let normalized = min(max(value, 0), 1)
        let targetID = state.id
        DispatchQueue.main.async {
            // 按 id 重新定位：refresh 可能已替换数组，捕获的 index 不再可靠
            if let current = self.displays.firstIndex(where: { $0.id == targetID }) {
                self.displays[current].brightness = normalized
            }
        }
        // 合并写入：槽位只保留最新值；队列任务执行时取槽位值，且与上次写入相同则跳过
        pendingQueue.sync { self.pendingBrightness[targetID] = normalized }
        workQueue.async {
            guard let latest = self.pendingQueue.sync(execute: { self.pendingBrightness[targetID] }) else { return }
            guard self.lastAppliedBrightness[targetID] != latest else { return }
            Self.applyBrightnessLocked(latest, to: state)
            Self.saveValue(latest, .brightness, for: state.stableID)
            self.pendingQueue.sync { self.lastAppliedBrightness[targetID] = latest }
            self.publishChange()
        }
    }

    func setVolume(_ value: Double, for id: CGDirectDisplayID) {
        guard let index = displays.firstIndex(where: { $0.id == id }) else { return }
        let state = displays[index]
        let normalized = min(max(value, 0), 1)
        let targetID = state.id
        DispatchQueue.main.async {
            if let current = self.displays.firstIndex(where: { $0.id == targetID }) {
                self.displays[current].volume = normalized
                if normalized > 0 { self.displays[current].isMuted = false }
            }
        }
        pendingQueue.sync { self.pendingVolume[targetID] = normalized }
        workQueue.async {
            guard let latest = self.pendingQueue.sync(execute: { self.pendingVolume[targetID] }) else { return }
            guard self.lastAppliedVolume[targetID] != latest else { return }
            Self.applyVolumeLocked(latest, to: state)
            if latest > 0 && state.isMuted {
                Self.applyMuteLocked(false, to: state)
                UserDefaults.standard.set(false, forKey: Self.key(.mute, for: state.stableID))
            }
            Self.saveValue(latest, .volume, for: state.stableID)
            self.pendingQueue.sync { self.lastAppliedVolume[targetID] = latest }

            // 写入后回读校正：系统输出音量可能被其他软件（eqMac/系统声音）即时改写，
            // 或写入未落到目标设备。回读真实值，偏差明显时同步回 UI，避免滑块卡在假值。
            if state.volumeViaSystem || state.kind != .ddc {
                let actual = Self.systemOutputVolume()
                let deviceID = state.id
                DispatchQueue.main.async {
                    if let index = self.displays.firstIndex(where: { $0.id == deviceID }),
                       abs(actual - self.displays[index].volume) > 0.02 {
                        self.displays[index].volume = actual
                    }
                }
            }
            self.publishChange()
        }
    }

    func toggleMute(for id: CGDirectDisplayID) {
        guard let state = displays.firstIndex(where: { $0.id == id }).map({ displays[$0] }) else { return }
        let muted = !state.isMuted
        DispatchQueue.main.async {
            if let index = self.displays.firstIndex(where: { $0.id == id }) {
                self.displays[index].isMuted = muted
            }
        }
        workQueue.async {
            Self.applyMuteLocked(muted, to: state)
            UserDefaults.standard.set(muted, forKey: Self.key(.mute, for: state.stableID))
            self.publishChange()
        }
    }

    func stepBrightness(_ delta: Double, for id: CGDirectDisplayID) {
        guard let state = displays.first(where: { $0.id == id }) else { return }
        setBrightness(state.brightness + delta, for: id)
    }

    func stepVolume(_ delta: Double, for id: CGDirectDisplayID) {
        guard let state = displays.first(where: { $0.id == id }) else { return }
        setVolume(state.volume + delta, for: id)
    }

    /// 供 Web API / CLI 使用：command = brightness|volume|mute，target = 显示器 ID 或 "all"
    @discardableResult
    func apply(command: String, target: String, percent: Int? = nil) -> Bool {
        let targets: [DisplayControlState]
        if target == "all" || target.isEmpty {
            targets = displays
        } else if let id = CGDirectDisplayID(target), let state = displays.first(where: { $0.id == id }) {
            targets = [state]
        } else if let state = displays.first(where: { $0.stableID == target }) {
            targets = [state]
        } else {
            return false
        }
        guard !targets.isEmpty else { return false }

        for state in targets {
            switch command {
            case "brightness":
                guard let percent else { return false }
                setBrightness(Double(percent) / 100.0, for: state.id)
            case "volume":
                guard let percent else { return false }
                setVolume(Double(percent) / 100.0, for: state.id)
            case "mute":
                toggleMute(for: state.id)
            default:
                return false
            }
        }
        return true
    }

    /// CLI 使用：同步读取显示器当前状态（不依赖 App 主进程）
    func loadSnapshot() {
        var states = Self.buildShells()
        for index in states.indices {
            let display = states[index]
            switch display.kind {
            case .appleNative:
                if let brightness = NativeBrightness.shared.read(display.id) { states[index].brightness = brightness }
                states[index].volume = Self.systemOutputVolume()
                states[index].isMuted = Self.systemOutputMuted()
            case .ddc:
                if let values = DDCControl.shared.read(command: .brightness, displayID: display.id), values.max > 0 {
                    let maximum = min(max(values.max, 1), UInt16(Self.ddcMaxLimit))
                    states[index].brightnessMax = maximum
                    let ddcNormalized = Double(min(values.current, maximum)) / Double(maximum)
                    let fallback = Self.savedValue(.brightness, for: display.stableID)
                    states[index].brightness = Self.joinBrightness(ddc: ddcNormalized, fallback: fallback)
                }
                // 同 refresh：按声音实际出口动态选通道
                if Self.preferDDCVolume() {
                    states[index].volumeViaSystem = false
                    if let values = DDCControl.shared.read(command: .volume, displayID: display.id), values.max > 0 {
                        states[index].volumeMax = values.max
                        states[index].volume = Double(values.current) / Double(values.max)
                    }
                    if let mute = DDCControl.shared.read(command: .mute, displayID: display.id) {
                        states[index].isMuted = mute.current == 1
                    }
                } else {
                    states[index].volumeViaSystem = true
                    states[index].volume = Self.systemOutputVolume()
                    states[index].volumeMax = 100
                    states[index].isMuted = Self.systemOutputMuted()
                }
            case .software:
                states[index].brightness = Self.savedValue(.brightness, for: display.stableID) ?? 1
                states[index].volume = Self.systemOutputVolume()
                states[index].isMuted = Self.systemOutputMuted()
            }
        }
        displays = states
    }

    /// CLI 使用：等待所有写入任务结束后再退出
    @discardableResult
    func applyAndWait(command: String, target: String, percent: Int? = nil) -> Bool {
        let ok = apply(command: command, target: target, percent: percent)
        workQueue.sync { }
        return ok
    }

    /// Web API JSON 输出
    func jsonArray() -> String {
        let payload = displays.map { state -> [String: Any] in
            [
                "id": Int(state.id),
                "stableID": state.stableID,
                "name": state.name,
                "kind": state.kind.rawValue,
                "isBuiltIn": state.isBuiltIn,
                "isVirtual": state.isVirtual,
                "brightness": Int((state.brightness * 100).rounded()),
                "volume": Int((state.volume * 100).rounded()),
                "muted": state.isMuted,
                "supportsBrightness": state.supportsBrightness,
                "supportsVolume": state.supportsVolume,
                "detail": state.detail
            ]
        }
        guard let data = try? JSONSerialization.data(withJSONObject: payload, options: []),
              let json = String(data: data, encoding: .utf8) else { return "[]" }
        return json
    }

    // MARK: - 混合亮度映射（对齐 MonitorControl combined brightness）
    //
    // 纯 DDC 硬件背光有物理下限（多数显示器最低仍有 15%~30% 亮度），因此滑块拖到 0
    // 也无法全黑，且低亮区几乎无变化 → 感觉"不灵敏"。MonitorControl 的做法是把滑块
    // 拆成两段：低段用 Gamma 软件调光（连续、可到 0），高段才用 DDC 硬件背光。
    // 这里采用相同的 switching point = 0.5（MonitorControl 默认值）。

    private static let brightnessSwitchPoint = 0.5
    private static let ddcMaxLimit: Double = 100   // DDC_MAX_DETECT_LIMIT，防止异常 max 吞掉整个量程

    /// 滑块归一化值(0~1) → (DDC 归一化值, Gamma 归一化值)
    private static func splitBrightness(_ value: Double) -> (ddc: Double, gamma: Double) {
        let v = min(max(value, 0), 1)
        let point = brightnessSwitchPoint
        if v >= point {
            return ((v - point) / (1 - point), 1)
        }
        return (0, v / point)
    }

    /// DDC 回读归一化值 → 滑块归一化值（低段 DDC 恒为 0，用持久化值反推）
    private static func joinBrightness(ddc: Double, fallback: Double?) -> Double {
        // Gamma 低段（滑块 < 0.5）：DDC 恒写 0，但 Dell 等显示器会忽略 0 并把当前亮度
        // 当满值回报，此时 DDC 回读完全不可信。必须无条件采用持久化滑块值，
        // 否则刷新会把滑块跳回 100%（用户报告"刷新回最大值但亮度没变"）。
        if let saved = fallback, saved < brightnessSwitchPoint {
            return min(max(saved, 0), 1)
        }
        // 硬件段：DDC 回读归一化值反推滑块值
        if ddc > 0.001 { return brightnessSwitchPoint + min(max(ddc, 0), 1) * (1 - brightnessSwitchPoint) }
        return min(max(fallback ?? 0, 0), 1)
    }

    // MARK: - 底层执行（workQueue）

    private static func applyBrightnessLocked(_ value: Double, to state: DisplayControlState) {
        let normalized = min(max(value, 0), 1)
        switch state.kind {
        case .appleNative:
            NativeBrightness.shared.write(state.id, normalized)
        case .ddc:
            let parts = splitBrightness(normalized)
            // Gamma 低段：DDC 置 0，靠软件调光实现全黑与线性低亮
            // Gamma 高段：Gamma 归一(=1)，DDC 控制背光，max 限幅 100
            let maximum = min(max(state.brightnessMax > 0 ? state.brightnessMax : UInt16(ddcMaxLimit), 1), UInt16(ddcMaxLimit))
            let ddcRaw = UInt16(min(max(parts.ddc * Double(maximum), 0), ddcMaxLimit).rounded())
            _ = DDCControl.shared.write(command: .brightness, value: ddcRaw, displayID: state.id)
            setGammaBrightness(parts.gamma, for: state.id)
        case .software:
            setGammaBrightness(normalized, for: state.id)
        }
    }

    private static func applyVolumeLocked(_ value: Double, to state: DisplayControlState) {
        let normalized = min(max(value, 0), 1)
        switch state.kind {
        case .ddc:
            if state.volumeViaSystem {
                setSystemOutputVolume(Float(normalized))
            } else {
                let maximum = state.volumeMax > 0 ? state.volumeMax : 100
                let vcp = UInt16(max(1, Int((normalized * Double(maximum)).rounded())))
                _ = DDCControl.shared.write(command: .volume, value: vcp, displayID: state.id)
            }
        case .appleNative, .software:
            setSystemOutputVolume(Float(normalized))
        }
    }

    private static func applyMuteLocked(_ muted: Bool, to state: DisplayControlState) {
        switch state.kind {
        case .ddc:
            if state.volumeViaSystem {
                setSystemOutputMuted(muted)
            } else {
                _ = DDCControl.shared.write(command: .mute, value: muted ? 1 : 2, displayID: state.id)
            }
        case .appleNative, .software:
            setSystemOutputMuted(muted)
        }
    }

    private func publishChange() {
        DispatchQueue.main.async {
            NotificationCenter.default.post(name: .displayControlStateChanged, object: nil)
        }
    }

    // MARK: - 显示器枚举与命名

    private static func buildShells() -> [DisplayControlState] {
        var count: UInt32 = 0
        guard CGGetOnlineDisplayList(0, nil, &count) == .success else { return [] }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        guard CGGetOnlineDisplayList(count, &ids, &count) == .success else { return [] }

        // 虚拟屏（含纯无头模式下由 MacHead 创建的 CGVirtualDisplay）没有物理面板，
        // DDC / Gamma 调节均无实际意义。仅从亮度音量控制列表中排除，
        // 不影响无头模式的虚拟屏创建与保活逻辑。
        let physicalIDs = ids.filter { !DisplayManager.isVirtualDisplay($0) }

        return physicalIDs.compactMap { id in
            let isBuiltIn = CGDisplayIsBuiltin(id) != 0
            let isVirtual = DisplayManager.isVirtualDisplay(id)
            let name = displayName(for: id, isBuiltIn: isBuiltIn)
            let vendor = CGDisplayVendorNumber(id)
            let isApple = vendor == 0x05AC
            let native = (isBuiltIn || isApple) && !isVirtual
            let ddc = !native && !isVirtual && DDCControl.shared.isAvailable(for: id)

            let kind: DisplayControlKind = native ? .appleNative : (ddc ? .ddc : .software)
            return DisplayControlState(
                id: id,
                stableID: "\(name)-\(vendor)-\(CGDisplayModelNumber(id))-\(CGDisplaySerialNumber(id))",
                name: name,
                kind: kind,
                isBuiltIn: isBuiltIn,
                isVirtual: isVirtual,
                brightness: 1,
                brightnessMax: 100,
                volume: 0,
                volumeMax: 100,
                isMuted: false,
                supportsBrightness: true,
                supportsVolume: true,
                volumeViaSystem: false,
                detail: native ? "DisplayServices" : (ddc ? "DDC/CI" : "Gamma")
            )
        }
    }

    private static func displayName(for id: CGDirectDisplayID, isBuiltIn: Bool) -> String {
        if let info = CoreDisplay_DisplayCreateInfoDictionary(id)?.takeRetainedValue() as? NSDictionary,
           let names = info["DisplayProductName"] as? [String: String] {
            let preferred = Locale.current.identifier
            return names[preferred] ?? names["en_US"] ?? names["zh_CN"] ?? names.first?.value ?? "Display \(id)"
        }
        return isBuiltIn ? "Built-in Display" : "Display \(id)"
    }

    // MARK: - Gamma 软件调光

    private static func setGammaBrightness(_ value: Double, for id: CGDirectDisplayID) {
        var count: UInt32 = 0
        var red = [CGGammaValue](repeating: 0, count: 256)
        var green = [CGGammaValue](repeating: 0, count: 256)
        var blue = [CGGammaValue](repeating: 0, count: 256)
        guard CGGetDisplayTransferByTable(id, 256, &red, &green, &blue, &count) == .success, count > 0 else { return }
        // 首次使用时以当前 gamma 表为基准，避免重复叠加
        if shared.gammaOriginals[id] == nil {
            shared.gammaOriginals[id] = (red, green, blue, count)
        }
        guard let base = shared.gammaOriginals[id] else { return }
        // 对齐 MonitorControl：gamma 表直接乘以归一化值，value=0 时全黑。
        // 原来的 0.15 + 0.85*v 下限使屏幕永远无法真正变黑，也无法覆盖完整量程。
        let factor = Float(min(max(value, 0), 1))
        let applyRed = base.red.map { $0 * factor }
        let applyGreen = base.green.map { $0 * factor }
        let applyBlue = base.blue.map { $0 * factor }
        _ = CGSetDisplayTransferByTable(id, base.count, applyRed, applyGreen, applyBlue)
    }

    // MARK: - 系统输出音量（CoreAudio）

    private static func defaultOutputDevice() -> AudioObjectID {
        var device = AudioObjectID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioObjectID>.size)
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        guard AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, &device) == noErr else {
            return AudioObjectID(kAudioObjectUnknown)
        }
        return device
    }

    /// 判断设备是否暴露可写的主音量标量。
    /// DisplayPort / HDMI 显示器（transport=dprt/hdmi）通常没有该属性，
    /// 系统音量和 eqMac 都无法直接调它 —— 这是显示器音箱音量失效的根因。
    private static func hasVolumeScalar(_ device: AudioObjectID) -> Bool {
        guard device != kAudioObjectUnknown else { return false }
        var address = volumeAddress(element: kAudioObjectPropertyElementMain)
        var writable: DarwinBoolean = false
        guard AudioObjectIsPropertySettable(device, &address, &writable) == noErr else { return false }
        return writable.boolValue
    }

    /// 声音是否走「无音量属性的 DP/HDMI 显示器直通」——此时只能靠 DDC 调该显示器的音量。
    /// eqMac 虚拟设备 / USB 声卡 / 内置扬声器都有可写 VolumeScalar，返回 false（走 CoreAudio）。
    private static func preferDDCVolume() -> Bool {
        let device = defaultOutputDevice()
        guard device != kAudioObjectUnknown else { return false }
        return !hasVolumeScalar(device)
    }

    private static func transportType(_ device: AudioObjectID) -> UInt32 {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyTransportType,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var value: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        guard AudioObjectGetPropertyData(device, &address, 0, nil, &size, &value) == noErr else { return 0 }
        return value
    }

    /// 选择真正能调音量的设备：默认设备若无音量属性（DP/HDMI 显示器），
    /// 回退到内置扬声器，再回退到任意可写音量的设备（含 eqMac/虚拟声卡）。
    private static func volumeControlDevice() -> AudioObjectID {
        let fallback = defaultOutputDevice()
        if hasVolumeScalar(fallback) { return fallback }

        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size) == noErr else {
            return fallback
        }
        var ids = [AudioObjectID](repeating: 0, count: Int(size) / MemoryLayout<AudioObjectID>.size)
        guard AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, &ids) == noErr else {
            return fallback
        }

        let capable = ids.filter { hasVolumeScalar($0) }
        // 'bltn' = built-in，优先用内置扬声器作为音量代理
        if let builtIn = capable.first(where: { transportType($0) == 0x626C746E }) { return builtIn }
        return capable.first ?? fallback
    }

    /// 供 UI 提示当前音量实际控制哪台设备
    static func volumeControlDeviceName() -> String {
        let device = volumeControlDevice()
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioObjectPropertyName,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var nameRef: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        guard AudioObjectGetPropertyData(device, &address, 0, nil, &size, &nameRef) == noErr, let nameRef else {
            return L("系统输出", "System output")
        }
        return nameRef.takeRetainedValue() as String
    }

    private static func volumeAddress(element: AudioObjectPropertyElement = kAudioObjectPropertyElementMain) -> AudioObjectPropertyAddress {
        AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyVolumeScalar,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: element
        )
    }

    private static func systemOutputVolume() -> Double {
        let device = volumeControlDevice()
        guard device != kAudioObjectUnknown else { return 0 }
        for element in [kAudioObjectPropertyElementMain, 1] {
            var address = volumeAddress(element: element)
            var value: Float32 = 0
            var size = UInt32(MemoryLayout<Float32>.size)
            if AudioObjectGetPropertyData(device, &address, 0, nil, &size, &value) == noErr {
                return Double(value)
            }
        }
        return 0
    }

    private static func setSystemOutputVolume(_ value: Float) {
        let device = volumeControlDevice()
        guard device != kAudioObjectUnknown else { return }
        let clamped = min(max(value, 0), 1)
        for element in [kAudioObjectPropertyElementMain, 1] {
            var address = volumeAddress(element: element)
            var writable: DarwinBoolean = false
            guard AudioObjectIsPropertySettable(device, &address, &writable) == noErr, writable.boolValue else { continue }
            var newValue = clamped
            if AudioObjectSetPropertyData(device, &address, 0, nil, UInt32(MemoryLayout<Float32>.size), &newValue) == noErr { return }
        }
    }

    private static func systemOutputMuted() -> Bool {
        let device = volumeControlDevice()
        guard device != kAudioObjectUnknown else { return false }
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyMute,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var value: UInt32 = 0
        var size = UInt32(MemoryLayout<UInt32>.size)
        guard AudioObjectGetPropertyData(device, &address, 0, nil, &size, &value) == noErr else { return false }
        return value != 0
    }

    private static func setSystemOutputMuted(_ muted: Bool) {
        let device = volumeControlDevice()
        guard device != kAudioObjectUnknown else { return }
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioDevicePropertyMute,
            mScope: kAudioObjectPropertyScopeOutput,
            mElement: kAudioObjectPropertyElementMain
        )
        var value: UInt32 = muted ? 1 : 0
        _ = AudioObjectSetPropertyData(device, &address, 0, nil, UInt32(MemoryLayout<UInt32>.size), &value)
    }

    // MARK: - 持久化

    private enum ValueKey: String {
        case brightness = "DisplayControl.Brightness."
        case volume = "DisplayControl.Volume."
        case mute = "DisplayControl.Mute."
    }

    private static func key(_ kind: ValueKey, for stableID: String) -> String { kind.rawValue + stableID }

    private static func savedValue(_ kind: ValueKey, for stableID: String) -> Double? {
        let value = UserDefaults.standard.double(forKey: key(kind, for: stableID))
        return UserDefaults.standard.object(forKey: key(kind, for: stableID)) == nil ? nil : value
    }

    private static func saveValue(_ value: Double, _ kind: ValueKey, for stableID: String) {
        UserDefaults.standard.set(value, forKey: key(kind, for: stableID))
    }
}
