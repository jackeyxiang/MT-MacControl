//  DDCControl.swift
//  MacHead - 外接显示器 DDC/CI 读写层
//
//  Apple Silicon 路径基于 IOAVService（DCPAVServiceProxy + IORegistry 匹配），
//  Intel 路径基于 IOKit IOI2CInterface。
//  实现参考 MonitorControl (MIT License, https://github.com/MonitorControl/MonitorControl)
//  作者版权归原项目所有，此处按 MacHead 需要做了精简与重写。

import Foundation
import CoreGraphics
import IOKit
import IOKit.i2c
import Darwin
import os.log

/// VESA MCCS 控制码（只保留 MacHead 实际使用的子集）
enum DisplayControlCommand: UInt8 {
    case brightness = 0x10   // Luminance
    case contrast = 0x12
    case volume = 0x62       // Audio Speaker Volume
    case mute = 0x8D         // Audio Mute / Screen Blank
}

/// DDC/CI 读写结果：(当前值, 最大值)
typealias DDCValues = (current: UInt16, max: UInt16)

// MARK: - Intel 平台 I2C 实现

/// 精简版 Intel DDC/CI，参考 MonitorControl 的 IntelDDC。
private final class MHIntelDDC {
    private let framebuffer: io_service_t
    private let replyTransactionType: IOOptionBits

    init?(displayID: CGDirectDisplayID) {
        guard CGDisplayIsBuiltin(displayID) == 0,
              let port = MHIntelDDC.framebufferPort(for: displayID),
              let replyType = MHIntelDDC.supportedReplyTransactionType() else { return nil }
        self.framebuffer = port
        self.replyTransactionType = replyType
    }

    deinit {
        if framebuffer != IO_OBJECT_NULL { _ = IOObjectRelease(framebuffer) }
    }

    func write(command: UInt8, value: UInt16) -> Bool {
        var data = [UInt8](repeating: 0, count: 7)
        data[0] = 0x51
        data[1] = 0x84
        data[2] = 0x03
        data[3] = command
        data[4] = UInt8(value >> 8)
        data[5] = UInt8(value & 0xFF)
        data[6] = 0x6E ^ data[0] ^ data[1] ^ data[2] ^ data[3] ^ data[4] ^ data[5]

        var success = false
        for _ in 0..<2 {
            usleep(10_000)
            var request = IOI2CRequest()
            request.commFlags = 0
            request.sendAddress = 0x6E
            request.sendTransactionType = IOOptionBits(kIOI2CSimpleTransactionType)
            request.sendBuffer = withUnsafePointer(to: &data[0]) { vm_address_t(bitPattern: $0) }
            request.sendBytes = UInt32(data.count)
            request.replyTransactionType = IOOptionBits(kIOI2CNoTransactionType)
            if MHIntelDDC.send(request: &request, to: framebuffer) { success = true }
        }
        return success
    }

    func read(command: UInt8, tries: Int = 3) -> DDCValues? {
        var data = [UInt8](repeating: 0, count: 5)
        data[0] = 0x51
        data[1] = 0x82
        data[2] = 0x01
        data[3] = command
        data[4] = 0x6E ^ data[0] ^ data[1] ^ data[2] ^ data[3]

        for _ in 0..<max(1, tries) {
            usleep(10_000)
            var reply = [UInt8](repeating: 0, count: 11)
            var request = IOI2CRequest()
            request.commFlags = 0
            request.sendAddress = 0x6E
            request.sendTransactionType = IOOptionBits(kIOI2CSimpleTransactionType)
            request.sendBuffer = withUnsafePointer(to: &data[0]) { vm_address_t(bitPattern: $0) }
            request.sendBytes = UInt32(data.count)
            request.minReplyDelay = 10
            request.replyAddress = 0x6F
            request.replySubAddress = 0x51
            request.replyTransactionType = replyTransactionType
            request.replyBytes = UInt32(reply.count)
            request.replyBuffer = withUnsafePointer(to: &reply[0]) { vm_address_t(bitPattern: $0) }

            guard MHIntelDDC.send(request: &request, to: framebuffer) else { continue }
            var calculated: UInt8 = 0x50
            for byte in reply.dropLast() { calculated ^= byte }
            guard calculated == reply.last, reply[2] == 0x02, reply[3] == 0x00 else { continue }
            return (UInt16(reply[8]) << 8 | UInt16(reply[9]), UInt16(reply[6]) << 8 | UInt16(reply[7]))
        }
        return nil
    }

    private static func supportedReplyTransactionType() -> IOOptionBits? {
        var iterator = io_iterator_t()
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceNameMatching("IOFramebufferI2CInterface"), &iterator) == KERN_SUCCESS else { return nil }
        defer { _ = IOObjectRelease(iterator) }
        while true {
            let service = IOIteratorNext(iterator)
            if service == IO_OBJECT_NULL { break }
            defer { _ = IOObjectRelease(service) }
            var props: Unmanaged<CFMutableDictionary>?
            guard IORegistryEntryCreateCFProperties(service, &props, kCFAllocatorDefault, IOOptionBits()) == KERN_SUCCESS,
                  let props else { continue }
            let dict = props.takeRetainedValue() as NSDictionary
            guard let types = dict[kIOI2CTransactionTypesKey] as? UInt64 else { continue }
            if (1 << kIOI2CDDCciReplyTransactionType) & types != 0 { return IOOptionBits(kIOI2CDDCciReplyTransactionType) }
            if (1 << kIOI2CSimpleTransactionType) & types != 0 { return IOOptionBits(kIOI2CSimpleTransactionType) }
        }
        return nil
    }

    private static func framebufferPort(for displayID: CGDirectDisplayID) -> io_service_t? {
        // CGSServiceForDisplayNumber 为私有弱符号：Swift 无法直接判空 weak_import 函数，
        // 用 dlsym 动态查找，符号缺失时安全回退到 IORegistry 匹配。
        typealias ServiceForDisplay = @convention(c) (CGDirectDisplayID, UnsafeMutablePointer<io_service_t>?) -> Void
        if let symbol = dlsym(nil, "CGSServiceForDisplayNumber") {
            let lookup = unsafeBitCast(symbol, to: ServiceForDisplay.self)
            var port: io_service_t = 0
            lookup(displayID, &port)
            if port != 0 { return port }
        }

        var iterator = io_iterator_t()
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(IOFRAMEBUFFER_CONFORMSTO), &iterator) == KERN_SUCCESS else { return nil }
        defer { _ = IOObjectRelease(iterator) }
        while true {
            let candidate = IOIteratorNext(iterator)
            if candidate == IO_OBJECT_NULL { break }
            let infoRef: Unmanaged<CFDictionary>? = IODisplayCreateInfoDictionary(candidate, IOOptionBits(kIODisplayOnlyPreferredName))
            guard let infoRef else {
                _ = IOObjectRelease(candidate)
                continue
            }
            let info = infoRef.takeRetainedValue() as NSDictionary
            func value(_ key: String) -> UInt32 {
                guard let number = info[key] as? CFIndex, let converted = Int32(exactly: number) else { return 0 }
                return UInt32(bitPattern: converted)
            }
            guard value(kDisplayVendorID as String) == CGDisplayVendorNumber(displayID),
                  value(kDisplayProductID as String) == CGDisplayModelNumber(displayID),
                  value(kDisplaySerialNumber as String) == CGDisplaySerialNumber(displayID) else {
                _ = IOObjectRelease(candidate)
                continue
            }
            var busCount: IOItemCount = 0
            if IOFBGetI2CInterfaceCount(candidate, &busCount) == KERN_SUCCESS, busCount >= 1 { return candidate }
            _ = IOObjectRelease(candidate)
        }
        return nil
    }

    private static func send(request: inout IOI2CRequest, to framebuffer: io_service_t) -> Bool {
        var busCount: IOItemCount = 0
        guard IOFBGetI2CInterfaceCount(framebuffer, &busCount) == KERN_SUCCESS else { return false }
        for bus: IOOptionBits in 0..<busCount {
            var interface = io_service_t()
            guard IOFBCopyI2CInterfaceForBus(framebuffer, bus, &interface) == KERN_SUCCESS else { continue }
            var connect: IOI2CConnectRef?
            guard IOI2CInterfaceOpen(interface, IOOptionBits(), &connect) == KERN_SUCCESS else { continue }
            defer { IOI2CInterfaceClose(connect, IOOptionBits()) }
            guard IOI2CSendRequest(connect, IOOptionBits(), &request) == KERN_SUCCESS, request.result == KERN_SUCCESS else { continue }
            return true
        }
        return false
    }
}

// MARK: - DDC 控制器

final class DDCControl {
    static let shared = DDCControl()

    private static let i2cAddress: UInt8 = 0x37
    private static let dataAddress: UInt8 = 0x51
    private static let queue = DispatchQueue(label: "com.waffle.MacHead.ddc", qos: .userInitiated)

    #if arch(arm64)
    private static let isAppleSilicon = true
    #else
    private static let isAppleSilicon = false
    #endif

    private var armServices: [CGDirectDisplayID: IOAVService] = [:]
    private var intelDisplays: [CGDirectDisplayID: MHIntelDDC] = [:]
    private var lastScan = Date.distantPast

    private init() {}

    /// 显示器热插拔后调用，重新匹配 IOAVService / framebuffer port
    func invalidateCache() {
        Self.queue.sync {
            armServices.removeAll()
            intelDisplays.removeAll()
            lastScan = .distantPast
        }
    }

    func isAvailable(for displayID: CGDirectDisplayID) -> Bool {
        guard CGDisplayIsBuiltin(displayID) == 0 else { return false }
        if Self.isAppleSilicon {
            ensureServicesLocked()
            return armServices[displayID] != nil
        }
        ensureServicesLocked()
        return intelDisplays[displayID] != nil
    }

    func read(command: DisplayControlCommand, displayID: CGDirectDisplayID) -> DDCValues? {
        guard CGDisplayIsBuiltin(displayID) == 0 else { return nil }
        return Self.queue.sync { readLocked(command: command, displayID: displayID) }
    }

    @discardableResult
    func write(command: DisplayControlCommand, value: UInt16, displayID: CGDirectDisplayID) -> Bool {
        guard CGDisplayIsBuiltin(displayID) == 0 else { return false }
        return Self.queue.sync { writeLocked(command: command, value: value, displayID: displayID) }
    }

    // MARK: 内部实现（均在 queue 上执行）

    private func ensureServicesLocked() {
        guard Date().timeIntervalSince(lastScan) > 1.0 else { return }
        lastScan = Date()
        if Self.isAppleSilicon {
            armServices = Self.matchArmServices()
        } else {
            var next: [CGDirectDisplayID: MHIntelDDC] = [:]
            for id in Self.activeDisplayIDs() {
                if let ddc = MHIntelDDC(displayID: id) { next[id] = ddc }
            }
            intelDisplays = next
        }
    }

    private func readLocked(command: DisplayControlCommand, displayID: CGDirectDisplayID) -> DDCValues? {
        ensureServicesLocked()
        if Self.isAppleSilicon {
            guard let service = armServices[displayID] else { return nil }
            return Self.armRead(service: service, command: command.rawValue)
        }
        guard let ddc = intelDisplays[displayID] else { return nil }
        return ddc.read(command: command.rawValue)
    }

    private func writeLocked(command: DisplayControlCommand, value: UInt16, displayID: CGDirectDisplayID) -> Bool {
        ensureServicesLocked()
        if Self.isAppleSilicon {
            guard let service = armServices[displayID] else { return false }
            return Self.armWrite(service: service, command: command.rawValue, value: value)
        }
        guard let ddc = intelDisplays[displayID] else { return false }
        return ddc.write(command: command.rawValue, value: value)
    }

    private static func activeDisplayIDs() -> [CGDirectDisplayID] {
        var count: UInt32 = 0
        guard CGGetOnlineDisplayList(0, nil, &count) == .success else { return [] }
        var ids = [CGDirectDisplayID](repeating: 0, count: Int(count))
        guard CGGetOnlineDisplayList(count, &ids, &count) == .success else { return [] }
        return ids
    }

    // MARK: Apple Silicon - IOAVService

    private struct IORegCandidate {
        var edidUUID: String = ""
        var productName: String = ""
        var serial: Int64 = 0
        var ioPath: String = ""
        var service: IOAVService?
    }

    private static func matchArmServices() -> [CGDirectDisplayID: IOAVService] {
        var candidates: [IORegCandidate] = []
        let root = IORegistryGetRootEntry(kIOMainPortDefault)
        defer { _ = IOObjectRelease(root) }
        var iterator = io_iterator_t()
        defer { _ = IOObjectRelease(iterator) }
        guard IORegistryEntryCreateIterator(root, "IOService", IOOptionBits(kIORegistryIterateRecursively), &iterator) == KERN_SUCCESS else { return [:] }

        var current = IORegCandidate()
        while true {
            let entry = IOIteratorNext(iterator)
            guard entry != IO_OBJECT_NULL else { break }
            defer { _ = IOObjectRelease(entry) }

            let namePointer = UnsafeMutablePointer<CChar>.allocate(capacity: MemoryLayout<io_name_t>.size)
            defer { namePointer.deallocate() }
            guard IORegistryEntryGetName(entry, namePointer) == KERN_SUCCESS else { continue }
            let name = String(cString: namePointer)

            if name == "AppleCLCD2" || name == "IOMobileFramebufferShim" {
                current.edidUUID = stringProperty(entry, "EDID UUID") ?? ""
                current.ioPath = registryPath(entry)
                if let attrs = dictProperty(entry, "DisplayAttributes"),
                   let product = attrs["ProductAttributes"] as? NSDictionary {
                    current.productName = product["ProductName"] as? String ?? ""
                    current.serial = product["SerialNumber"] as? Int64 ?? 0
                }
            } else if name == "DCPAVServiceProxy" {
                if stringProperty(entry, "Location") == "External" {
                    current.service = IOAVServiceCreateWithService(kCFAllocatorDefault, entry)?.takeRetainedValue()
                }
                if current.service != nil { candidates.append(current) }
                current = IORegCandidate()
            }
        }

        var matches: [CGDirectDisplayID: IOAVService] = [:]
        for displayID in activeDisplayIDs() where CGDisplayIsBuiltin(displayID) == 0 {
            guard let info = CoreDisplay_DisplayCreateInfoDictionary(displayID)?.takeRetainedValue() as? NSDictionary else { continue }
            let vendor = info[kDisplayVendorID] as? Int64 ?? 0
            let productID = info[kDisplayProductID] as? Int64 ?? 0
            let serial = info[kDisplaySerialNumber] as? Int64 ?? 0
            let location = info[kIODisplayLocationKey] as? String ?? ""

            var best: (score: Int, service: IOAVService)? = nil
            for candidate in candidates {
                guard let service = candidate.service else { continue }
                var score = 0
                if candidate.edidUUID.count >= 8 {
                    let vendorHex = String(candidate.edidUUID.prefix(4))
                    let productHex = String(candidate.edidUUID.dropFirst(4).prefix(4))
                    if let value = UInt16(vendorHex, radix: 16), Int64(value) == vendor { score += 2 }
                    if let high = UInt8(String(productHex.prefix(2)), radix: 16),
                       let low = UInt8(String(productHex.suffix(2)), radix: 16),
                       Int64(UInt16(low) << 8 | UInt16(high)) == productID { score += 2 }
                }
                if serial != 0, candidate.serial == serial { score += 3 }
                if !location.isEmpty, candidate.ioPath == location { score += 5 }
                if !candidate.productName.isEmpty,
                   let names = info["DisplayProductName"] as? [String: String],
                   names.values.contains(where: { $0.lowercased() == candidate.productName.lowercased() }) { score += 1 }
                if score > 0, score > (best?.score ?? 0) { best = (score, service) }
            }
            if let best { matches[displayID] = best.service }
        }
        NSLog("MacHead DDC: 匹配到 %d 个 Apple Silicon 显示器服务", matches.count)
        return matches
    }

    private static func stringProperty(_ entry: io_service_t, _ key: String) -> String? {
        // IORegistryEntryCreateCFProperty 返回隐式解包可选，属性不存在时实际为 nil，必须先判定
        let property: Unmanaged<CFTypeRef>? = IORegistryEntryCreateCFProperty(
            entry, key as CFString, kCFAllocatorDefault, IOOptionBits(kIORegistryIterateRecursively)
        )
        guard let property else { return nil }
        return property.takeRetainedValue() as? String
    }

    private static func dictProperty(_ entry: io_service_t, _ key: String) -> NSDictionary? {
        let property: Unmanaged<CFTypeRef>? = IORegistryEntryCreateCFProperty(
            entry, key as CFString, kCFAllocatorDefault, IOOptionBits(kIORegistryIterateRecursively)
        )
        guard let property else { return nil }
        return property.takeRetainedValue() as? NSDictionary
    }

    private static func registryPath(_ entry: io_service_t) -> String {
        let pointer = UnsafeMutablePointer<CChar>.allocate(capacity: MemoryLayout<io_string_t>.size)
        defer { pointer.deallocate() }
        guard IORegistryEntryGetPath(entry, kIOServicePlane, pointer) == KERN_SUCCESS else { return "" }
        return String(cString: pointer)
    }

    private static func checksum(_ seed: UInt8, _ data: inout [UInt8], upTo end: Int) -> UInt8 {
        var result = seed
        if end >= 0 { for index in 0...end where index < data.count { result ^= data[index] } }
        return result
    }

    private static func armWrite(service: IOAVService, command: UInt8, value: UInt16) -> Bool {
        let send: [UInt8] = [command, UInt8(value >> 8), UInt8(value & 0xFF)]
        var packet: [UInt8] = [0x80 | UInt8(send.count + 1), UInt8(send.count)] + send + [0]
        packet[packet.count - 1] = checksum((i2cAddress << 1) ^ dataAddress, &packet, upTo: packet.count - 2)
        var success = false
        for _ in 0..<3 {
            for _ in 0..<2 {
                usleep(10_000)
                if IOAVServiceWriteI2C(service, UInt32(i2cAddress), UInt32(dataAddress), &packet, UInt32(packet.count)) == 0 {
                    success = true
                }
            }
            if success { break }
            usleep(20_000)
        }
        return success
    }

    private static func armRead(service: IOAVService, command: UInt8) -> DDCValues? {
        let send: [UInt8] = [command]
        var packet: [UInt8] = [0x80 | UInt8(send.count + 1), UInt8(send.count)] + send + [0]
        packet[packet.count - 1] = checksum(i2cAddress << 1, &packet, upTo: packet.count - 2)

        for _ in 0..<4 {
            usleep(10_000)
            guard IOAVServiceWriteI2C(service, UInt32(i2cAddress), UInt32(dataAddress), &packet, UInt32(packet.count)) == 0 else {
                usleep(20_000)
                continue
            }
            usleep(50_000)
            var reply = [UInt8](repeating: 0, count: 11)
            guard IOAVServiceReadI2C(service, UInt32(i2cAddress), 0, &reply, UInt32(reply.count)) == 0 else {
                usleep(20_000)
                continue
            }
            // 对齐 MonitorControl Arm64DDC.performDDCCommunication：只校验 checksum。
            // 部分显示器（如 Dell P2415Q）的 Get VCP Feature Reply 在 reply[2]/reply[3]
            // 上不严格遵循 MCCS 规范，但 checksum 与数值区有效，额外校验会误杀合法回包。
            guard checksum(0x50, &reply, upTo: reply.count - 2) == reply[reply.count - 1] else {
                usleep(20_000)
                continue
            }
            // 数值区全 0 / max 为 0 视为不支持，交给上层降级处理
            let maxValue = UInt16(reply[6]) << 8 | UInt16(reply[7])
            let currentValue = UInt16(reply[8]) << 8 | UInt16(reply[9])
            guard maxValue > 0 else {
                usleep(20_000)
                continue
            }
            return (currentValue, maxValue)
        }
        return nil
    }
}
