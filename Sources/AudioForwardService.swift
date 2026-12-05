import Foundation
import CoreAudio
import Combine

/// 虚拟音频转发的生命周期管理。
///
/// 背景：`MacHead Virtual Output` 是 HAL 插件，它只把 App 播放的音频写进共享内存环
/// （`/tmp/com.machead.audio.ring`），并不会发声。必须有一个用户态进程把环里的样本
/// 送到真正的物理设备（DELL P2415Q）。这个进程就是 bundle 内的 `machead-forward`。
///
/// 为什么用 LaunchAgent 而不是 App 内子进程：
///   - MacHead 是菜单栏 App，用户会随手退出；子进程跟着死，声音立刻中断；
///   - 登录时系统音频就已经可用，用户不该先开一次 App 才有声音；
///   - LaunchAgent 崩溃自动拉起，且日志固定落盘，排障成本低。
/// App 在这里承担的是「安装 / 迁移 / 健康检查 / 一键修复」，不是转发本身。
final class AudioForwardService: ObservableObject {

    static let shared = AudioForwardService()

    // MARK: - 对外状态

    enum Status: Equatable {
        case disabled          // 用户关掉了开关
        case helperMissing     // App 包里没有转发器（构建不完整）
        case driverMissing     // HAL 驱动没装，虚拟设备不存在
        case stopped           // 配置在、服务没跑起来
        case running           // 正在转发
        case failed(String)    // 上一步操作失败

        var isRunning: Bool { self == .running }
    }

    @Published private(set) var status: Status = .disabled
    /// 最近 3 秒实测转发帧率；0 表示当前没有音频在播（不是故障）
    @Published private(set) var forwardingRate: Double = 0
    @Published private(set) var lastError: String?

    /// 用户开关。默认值不写死：老用户之前用脚本装过 Agent，首次启动应识别为已启用。
    @Published var isEnabled: Bool {
        didSet {
            guard oldValue != isEnabled else { return }
            UserDefaults.standard.set(isEnabled, forKey: Self.enabledKey)
            isEnabled ? enable() : disable()
        }
    }

    // MARK: - 常量

    private static let enabledKey = "AudioForwardEnabled"
    private static let label = "com.machead.forward"
    private let shmPath = "/tmp/com.machead.audio.ring"
    private let deviceNameHint = "MacHead Virtual Output"

    private var timer: Timer?
    private var lastSample: (frames: UInt64, at: Date)?

    // MARK: - 路径

    /// bundle 内的转发器。绝不回退到源码目录：安装到 /Applications 后源码路径不存在。
    var helperURL: URL {
        Bundle.main.bundleURL
            .appendingPathComponent("Contents")
            .appendingPathComponent("Helpers")
            .appendingPathComponent("machead-forward")
    }

    var plistURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/LaunchAgents/\(Self.label).plist")
    }

    var logURL: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Logs/MacHead/forward.log")
    }

    private var domain: String { "gui/\(getuid())" }

    // MARK: - 初始化

    private init() {
        let defaults = UserDefaults.standard
        if let saved = defaults.object(forKey: Self.enabledKey) as? Bool {
            isEnabled = saved
        } else {
            // 迁移：脚本时代装过 LaunchAgent 的用户，不该看到「未启用」。
            // 这里不能用 plistURL 计算属性 —— init 阶段 self 尚未完全初始化。
            let agent = FileManager.default.homeDirectoryForCurrentUser
                .appendingPathComponent("Library/LaunchAgents/\(Self.label).plist")
            isEnabled = FileManager.default.fileExists(atPath: agent.path)
        }
        refresh()
        startPolling()
    }

    // MARK: - 公开操作

    /// App 启动时调用：把配置对齐到当前 App 路径，必要时拉起。
    /// 单独抽出来是因为用户可能升级 App 换了安装位置，旧 plist 里的路径会失效。
    func syncOnLaunch() {
        guard isEnabled else { refresh(); return }
        if needsMigration() {
            NSLog("[MacHead] 转发器路径变化，重写 LaunchAgent")
            if applyAgent() { refresh() }
        } else {
            refresh()
            if status == .stopped { repair() }
        }
    }

    /// 打开开关：写 plist 并 bootstrap
    func enable() {
        guard FileManager.default.fileExists(atPath: helperURL.path) else {
            status = .helperMissing
            lastError = "App 包内缺少转发器：\(helperURL.path)"
            return
        }
        guard macHeadDeviceID() != nil else {
            status = .driverMissing
            lastError = "HAL 驱动未安装：系统里找不到 \(deviceNameHint)"
            return
        }
        _ = applyAgent()
        refresh()
    }

    /// 关闭开关：停服务并删 plist
    func disable() {
        _ = launchctl(["bootout", "\(domain)/\(Self.label)"])
        try? FileManager.default.removeItem(at: plistURL)
        forwardingRate = 0
        status = .disabled
    }

    /// 一键修复：重建 plist 并重启服务
    func repair() {
        guard FileManager.default.fileExists(atPath: helperURL.path) else {
            status = .helperMissing
            lastError = "App 包内缺少转发器：\(helperURL.path)"
            return
        }
        _ = applyAgent()
        refresh()
    }

    /// 供音量代理在切换默认输出前调用：确保「切过去就有声音」。
    /// 只在用户已启用转发时生效，绝不擅自打开一个用户关掉的功能。
    func ensureRunning() {
        guard isEnabled else { return }
        if status != .running { repair() }
    }

    /// 把系统默认输出切到虚拟设备（转发就绪后才切，避免切过去却没声）
    @discardableResult
    func switchDefaultOutputToVirtual() -> Bool {
        guard let id = macHeadDeviceID() else { return false }
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var device = id
        let result = AudioObjectSetPropertyData(
            AudioObjectID(kAudioObjectSystemObject), &address, 0, nil,
            UInt32(MemoryLayout<AudioObjectID>.size), &device
        )
        return result == noErr
    }

    // MARK: - 状态刷新

    func refresh() {
        guard isEnabled else { status = .disabled; return }
        guard FileManager.default.fileExists(atPath: helperURL.path) else { status = .helperMissing; return }
        guard macHeadDeviceID() != nil else { status = .driverMissing; return }

        let (code, output) = launchctl(["print", "\(domain)/\(Self.label)"])
        if code == 0, output.contains("state = running") {
            status = .running
            lastError = nil
        } else if code == 0 {
            status = .stopped
        } else {
            status = .stopped
        }

        sampleRing()
    }

    /// 读共享内存环，算转发速率。
    /// 注意：没有音频在播时 HAL 不会触发 IO 回调，writeFrame 不增长 ——
    /// 此时速率为 0 是「待机」，不能当成故障。
    private func sampleRing() {
        guard let frames = ringWriteFrame() else {
            forwardingRate = 0
            lastSample = nil
            return
        }
        let now = Date()
        if let last = lastSample {
            let dt = now.timeIntervalSince(last.at)
            if dt >= 1.0 {
                let delta = frames >= last.frames ? frames - last.frames : 0
                forwardingRate = Double(delta) / dt
                lastSample = (frames, now)
            }
        } else {
            lastSample = (frames, now)
        }
    }

    private func startPolling() {
        timer?.invalidate()
        // 3 秒足够反映启停，又不会让 UI 频繁重绘
        timer = Timer.scheduledTimer(withTimeInterval: 3.0, repeats: true) { [weak self] _ in
            self?.refresh()
        }
        if let timer { RunLoop.main.add(timer, forMode: .common) }
    }

    // MARK: - LaunchAgent 落地

    /// 配置版本：改了 plist 里的参数（超时、节流、环境变量）就 +1，
    /// 老用户的 plist 会在下次启动时自动重写，不需要手动删。
    private static let plistVersion = 2

    /// plist 里的 helper 路径与当前 App 不一致，或文件缺失 → 需要重写
    private func needsMigration() -> Bool {
        guard let data = try? Data(contentsOf: plistURL),
              let dict = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
              let args = dict["ProgramArguments"] as? [String],
              let first = args.first
        else { return true }
        if first != helperURL.path { return true }
        // 目标设备可能从 P2415Q 换成别的屏
        if !args.contains(targetDeviceHint()) { return true }
        if (dict["MacHeadPlistVersion"] as? Int) != Self.plistVersion { return true }
        return false
    }

    @discardableResult
    private func applyAgent() -> Bool {
        let logDir = logURL.deletingLastPathComponent()
        try? FileManager.default.createDirectory(at: logDir, withIntermediateDirectories: true)
        try? FileManager.default.createDirectory(
            at: plistURL.deletingLastPathComponent(), withIntermediateDirectories: true)

        let plist: [String: Any] = [
            "Label": Self.label,
            "MacHeadPlistVersion": Self.plistVersion,
            "ProgramArguments": [helperURL.path, "--device", targetDeviceHint(), "--seconds", "0"],
            "RunAtLoad": true,
            // 异常退出自动拉起；设备暂不在时 10 秒节流，避免疯狂重启
            "KeepAlive": ["SuccessfulExit": false],
            // coreaudiod 重启后转发器会主动退出（旧设备 ID 失效），
            // 节流 10 秒会让用户听到明显的静音间隔，压到 2 秒。
            "ThrottleInterval": 2,
            "ProcessType": "Interactive",
            "StandardOutPath": logURL.path,
            "StandardErrorPath": logURL.path
        ]

        do {
            let data = try PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0)
            try data.write(to: plistURL, options: .atomic)
        } catch {
            status = .failed(error.localizedDescription)
            lastError = "写入 LaunchAgent 失败：\(error.localizedDescription)"
            return false
        }

        // 先卸旧的，避免 bootstrap 撞上已经存在的实例（失败属正常，忽略）
        _ = launchctl(["bootout", "\(domain)/\(Self.label)"])
        // 给 launchd 一点时间回收上一个进程持有的音频设备
        Thread.sleep(forTimeInterval: 0.3)

        let (code, output) = launchctl(["bootstrap", domain, plistURL.path])
        if code != 0 {
            status = .failed(output)
            lastError = output.trimmingCharacters(in: .whitespacesAndNewlines)
            return false
        }
        return true
    }

    @discardableResult
    private func launchctl(_ args: [String]) -> (Int32, String) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        process.arguments = args
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = pipe
        do {
            try process.run()
        } catch {
            return (-1, error.localizedDescription)
        }
        // 先读完再 wait，避免子进程因管道写满而卡死
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(data: data, encoding: .utf8) ?? "")
    }

    // MARK: - CoreAudio / 共享内存

    /// 找虚拟设备。驱动没装时返回 nil，UI 据此提示「先安装驱动」。
    private func macHeadDeviceID() -> AudioObjectID? {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(
            AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size) == noErr, size > 0 else { return nil }

        var ids = [AudioObjectID](repeating: 0, count: Int(size) / MemoryLayout<AudioObjectID>.size)
        guard AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, &ids) == noErr else { return nil }

        for id in ids {
            if deviceName(id)?.contains(deviceNameHint) == true { return id }
        }
        return nil
    }

    private func deviceName(_ device: AudioObjectID) -> String? {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioObjectPropertyName,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var nameRef: Unmanaged<CFString>?
        var size = UInt32(MemoryLayout<Unmanaged<CFString>?>.size)
        guard AudioObjectGetPropertyData(device, &address, 0, nil, &size, &nameRef) == noErr,
              let nameRef else { return nil }
        return nameRef.takeRetainedValue() as String
    }

    /// 转发目标：优先带 DELL 的物理输出，否则第一个非虚拟、非内置的输出设备。
    /// 转发器按名字子串匹配，所以这里返回的是「名字里的一段」。
    private func targetDeviceHint() -> String {
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        var size: UInt32 = 0
        guard AudioObjectGetPropertyDataSize(
            AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size) == noErr, size > 0 else {
            return "DELL"
        }
        var ids = [AudioObjectID](repeating: 0, count: Int(size) / MemoryLayout<AudioObjectID>.size)
        guard AudioObjectGetPropertyData(
            AudioObjectID(kAudioObjectSystemObject), &address, 0, nil, &size, &ids) == noErr else {
            return "DELL"
        }

        var fallback: String?
        for id in ids {
            guard let name = deviceName(id), !name.contains(deviceNameHint) else { continue }
            let transport = transportType(id)
            // 'bltn' 内置、'virt' 虚拟（eqMac / Oray 等）都跳过
            if transport == 0x626C746E || transport == 0x76697274 { continue }
            if name.contains("DELL") { return "DELL" }
            if fallback == nil { fallback = name }
        }
        return fallback ?? "DELL"
    }

    private func transportType(_ device: AudioObjectID) -> UInt32 {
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

    /// 只读 128 字节：Header(64) + Writer 前 64。
    /// writeFrame 在 writer 偏移 0，即文件偏移 64。
    private func ringWriteFrame() -> UInt64? {
        guard let handle = FileHandle(forReadingAtPath: shmPath) else { return nil }
        defer { try? handle.close() }
        guard let data = try? handle.read(upToCount: 72), data.count >= 72 else { return nil }
        return data.withUnsafeBytes { raw -> UInt64 in
            raw.loadUnaligned(fromByteOffset: 64, as: UInt64.self)
        }
    }
}
