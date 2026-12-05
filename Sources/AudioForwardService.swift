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

    /// 环采样节拍：只读 72 字节共享内存，不碰 CoreAudio，也不起进程
    private static let sampleInterval: TimeInterval = 3.0
    /// 全量健康检查节拍：要起一次 launchctl 进程，压到 10 秒
    private static let healthInterval: TimeInterval = 10.0
    /// 每 N 次健康检查才重新枚举一次设备（10s × 6 = 60s）
    private static let deviceRecheckEvery = 6
    /// 设备增删事件的合并窗口
    private static let eventDebounce: TimeInterval = 1.0

    private var sampleTimer: Timer?
    private var healthTimer: Timer?
    private var lastSample: (frames: UInt64, at: Date)?
    private var lastRingSession: UInt64?
    private var healthTicks = 0
    /// 后台那次 launchctl 还没回来时不再叠加，避免慢机器上堆积进程
    private var agentCheckInFlight = false
    private var deferredRefresh: DispatchWorkItem?
    private var deviceListenerBlock: AudioObjectPropertyListenerBlock?
    private var cachedDeviceID: AudioObjectID?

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
        guard macHeadDeviceID(force: true) != nil else {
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

    /// 全量刷新：用户操作后、UI 出现时调用，语义是「现在立刻看一次世界」。
    func refresh() {
        refresh(forceDevice: true)
    }

    /// - Parameter forceDevice: 是否重新枚举设备。设备枚举会让 coreaudiod 走一遍
    ///   插件列表（上次 91% CPU 风暴正是在这里被放大的），所以轮询路径只在必要时才做。
    ///
    /// 这条同步路径只给「用户刚点了按钮」用：调用方期望函数返回时状态已经更新。
    /// 定时轮询走 `healthTick()`，它把起进程那一步丢到后台，不阻塞主线程。
    private func refresh(forceDevice: Bool) {
        guard isEnabled else { status = .disabled; return }
        guard FileManager.default.fileExists(atPath: helperURL.path) else { status = .helperMissing; return }
        guard macHeadDeviceID(force: forceDevice) != nil else { status = .driverMissing; return }
        applyAgentStatus(agentIsRunning())
        sampleRing()
    }

    /// 起一次 launchctl 判断转发器是否在跑。**会阻塞**（等子进程退出），
    /// 所以只在用户操作路径和后台队列里调用，绝不在主线程定时器里直接调。
    private func agentIsRunning() -> Bool {
        let (code, output) = launchctl(["print", "\(domain)/\(Self.label)"])
        return code == 0 && output.contains("state = running")
    }

    /// 落状态。值没变就不写 `@Published`，避免白通知 SwiftUI 重绘。
    private func applyAgentStatus(_ running: Bool) {
        if running {
            if status != .running { status = .running }
            if lastError != nil { lastError = nil }
        } else if status != .stopped {
            status = .stopped
        }
    }

    /// 读共享内存环，算转发速率。
    /// 注意：没有音频在播时 HAL 不会触发 IO 回调，writeFrame 不增长 ——
    /// 此时速率为 0 是「待机」，不能当成故障。
    private func sampleRing() {
        guard let snapshot = ringSnapshot() else {
            resetRate()
            return
        }
        updateRate(snapshot.writeFrame)
    }

    /// 归零速率并丢弃采样基线。值没变时不写 `@Published`，
    /// 否则待机状态下每 3 秒都会白通知一次 SwiftUI 重绘。
    private func resetRate() {
        if forwardingRate != 0 { forwardingRate = 0 }
        lastSample = nil
    }

    private func updateRate(_ frames: UInt64) {
        let now = Date()
        guard let last = lastSample else {
            lastSample = (frames, now)
            return
        }
        let dt = now.timeIntervalSince(last.at)
        guard dt >= 1.0 else { return }
        let delta = frames >= last.frames ? frames - last.frames : 0
        forwardingRate = Double(delta) / dt
        lastSample = (frames, now)
    }

    private func startPolling() {
        sampleTimer?.invalidate()
        healthTimer?.invalidate()

        sampleTimer = Timer.scheduledTimer(withTimeInterval: Self.sampleInterval, repeats: true) { [weak self] _ in
            self?.sampleTick()
        }
        healthTimer = Timer.scheduledTimer(withTimeInterval: Self.healthInterval, repeats: true) { [weak self] _ in
            self?.healthTick()
        }
        for timer in [sampleTimer, healthTimer].compactMap({ $0 }) {
            RunLoop.main.add(timer, forMode: .common)
        }
        installDeviceListener()
    }

    /// 3 秒一次的便宜节拍：只读 72 字节共享内存。
    ///
    /// 唯一会升级成全量检查的信号是「驱动换了一轮」（`sessionId` 变）：那意味着
    /// coreaudiod 或驱动宿主进程重启了，设备 ID 可能被重新分配，缓存必须作废。
    private func sampleTick() {
        guard isEnabled else {
            if status != .disabled { status = .disabled }
            resetRate()
            lastRingSession = nil
            return
        }
        guard let snapshot = ringSnapshot() else {
            resetRate()
            return
        }
        if let previous = lastRingSession, previous != snapshot.sessionId {
            NSLog("[MacHead] 共享内存 session 变化 %llu → %llu，立即全量刷新",
                  previous, snapshot.sessionId)
            cachedDeviceID = nil
            refresh(forceDevice: true)
        }
        lastRingSession = snapshot.sessionId
        updateRate(snapshot.writeFrame)
    }

    /// 10 秒一次的全量检查。
    ///
    /// 分两截：设备枚举（0.5ms 级）留在主线程；`launchctl print` 要 fork 子进程，
    /// 一旦在定时器里同步调用就是「每 10 秒卡一下」的来源，所以丢到后台队列，
    /// 结果再回主线程落状态。
    ///
    /// 每 6 次（60 秒）额外重新枚举一次设备，兜住可能丢失的 listener 注册
    /// （coreaudiod 重启后，进程侧注册的 listener 会失效且不会自动恢复）。
    private func healthTick() {
        guard isEnabled else { return }
        guard FileManager.default.fileExists(atPath: helperURL.path) else {
            if status != .helperMissing { status = .helperMissing }
            return
        }
        healthTicks += 1
        guard macHeadDeviceID(force: healthTicks % Self.deviceRecheckEvery == 0) != nil else {
            if status != .driverMissing { status = .driverMissing }
            return
        }
        guard !agentCheckInFlight else { return }
        agentCheckInFlight = true
        DispatchQueue.global(qos: .utility).async { [weak self] in
            guard let self else { return }
            let running = self.agentIsRunning()
            DispatchQueue.main.async {
                self.agentCheckInFlight = false
                self.applyAgentStatus(running)
                self.sampleRing()
            }
        }
    }

    // MARK: - 设备变更监听

    /// 监听系统设备列表。虚拟设备被装/卸、显示器插拔、蓝牙连断都会触发。
    ///
    /// 这取代了原来「每 3 秒枚举全部设备并逐个查名字」的做法 —— 后者每次都要
    /// coreaudiod 遍历一遍插件列表，正是上次 CPU 冲到 91% 的放大器。
    private func installDeviceListener() {
        guard deviceListenerBlock == nil else { return }
        var address = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDevices,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let block: AudioObjectPropertyListenerBlock = { [weak self] _, _ in
            self?.deviceListChanged()
        }
        let result = AudioObjectAddPropertyListenerBlock(
            AudioObjectID(kAudioObjectSystemObject), &address, DispatchQueue.main, block)
        if result == noErr {
            deviceListenerBlock = block
        } else {
            NSLog("[MacHead] 设备 listener 注册失败：%d，退回 60 秒兜底枚举", result)
        }
    }

    /// 设备增删常常成串到达（插拔 USB、蓝牙断开重连、驱动加载），合并成一次查询。
    private func deviceListChanged() {
        guard isEnabled else { return }
        cachedDeviceID = nil
        deferredRefresh?.cancel()
        let work = DispatchWorkItem { [weak self] in
            self?.deferredRefresh = nil
            self?.refresh(forceDevice: true)
        }
        deferredRefresh = work
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.eventDebounce, execute: work)
    }

    deinit {
        sampleTimer?.invalidate()
        healthTimer?.invalidate()
        deferredRefresh?.cancel()
        if let block = deviceListenerBlock {
            var address = AudioObjectPropertyAddress(
                mSelector: kAudioHardwarePropertyDevices,
                mScope: kAudioObjectPropertyScopeGlobal,
                mElement: kAudioObjectPropertyElementMain
            )
            AudioObjectRemovePropertyListenerBlock(
                AudioObjectID(kAudioObjectSystemObject), &address, DispatchQueue.main, block)
        }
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
    ///
    /// - Parameter force: false 时优先用缓存。一次设备枚举要 coreaudiod 遍历插件列表，
    ///   代价比读一个属性高一个量级，所以只有 listener 触发、`sessionId` 变化、
    ///   用户操作时才强制重查。
    private func macHeadDeviceID(force: Bool = false) -> AudioObjectID? {
        if !force, let cached = cachedDeviceID { return cached }
        let found = enumerateMacHeadDevice()
        cachedDeviceID = found
        return found
    }

    private func enumerateMacHeadDevice() -> AudioObjectID? {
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

    /// 共享内存里两处需要的东西，一次读回：`sessionId`（偏移 24）与
    /// `writeFrame`（偏移 64）。72 字节足够覆盖到后者结尾。
    private struct RingSnapshot {
        let writeFrame: UInt64
        let sessionId: UInt64
    }

    private func ringSnapshot() -> RingSnapshot? {
        guard let handle = FileHandle(forReadingAtPath: shmPath) else { return nil }
        defer { try? handle.close() }
        guard let data = try? handle.read(upToCount: 72), data.count >= 72 else { return nil }
        return data.withUnsafeBytes { raw in
            RingSnapshot(
                writeFrame: raw.loadUnaligned(fromByteOffset: 64, as: UInt64.self),
                sessionId: raw.loadUnaligned(fromByteOffset: 24, as: UInt64.self)
            )
        }
    }
}
