//  DisplayControlView.swift
//  MacHead - 显示器亮度 / 音量控制 UI（菜单栏 Popover 与偏好共用）

import SwiftUI

struct DisplayControlPanel: View {
    @ObservedObject private var control = DisplayControlManager.shared
    @ObservedObject private var l10n = LocalizationManager.shared
    @State private var volumeProxyEnabled = DisplayControlManager.volumeProxyEnabled
    var compact: Bool = false

    var body: some View {
        VStack(alignment: .leading, spacing: compact ? 10 : 14) {
            HStack(spacing: 6) {
                Image(systemName: "display.and.arrow.down")
                    .font(.system(size: compact ? 11 : 13, weight: .semibold))
                    .foregroundColor(.blue)
                Text(L("显示器亮度与音量", "Display Brightness & Volume"))
                    .font(.system(size: compact ? 11 : 13, weight: .semibold))
                Spacer()
                Button(action: { control.refresh() }) {
                    Image(systemName: "arrow.clockwise")
                        .font(.system(size: compact ? 10 : 12, weight: .medium))
                        .foregroundColor(.secondary)
                }
                .buttonStyle(PlainButtonStyle())
                .help(L("重新检测显示器", "Rescan displays"))
            }

            if control.displays.isEmpty {
                Text(L("未检测到可控制的显示器", "No controllable displays detected"))
                    .font(.caption)
                    .foregroundColor(.secondary)
            } else {
                ForEach(control.displays) { display in
                    DisplayControlRow(display: display, compact: compact)
                }
            }

            if !compact {
                Toggle(isOn: $volumeProxyEnabled) {
                    Text(L("音量代理：DDC 音量不可用时，拖滑块自动切换声音到可写设备",
                           "Volume proxy: when DDC volume is uncontrollable, switch audio to a writable device on slider drag"))
                        .font(.caption2)
                }
                .toggleStyle(SwitchToggleStyle())
                .onChange(of: volumeProxyEnabled) { newValue in
                    DisplayControlManager.volumeProxyEnabled = newValue
                    control.refresh()
                }

                Text(L("外接显示器通过 DDC/CI 硬件调节；不支持 DDC 时使用 Gamma 软件调光。音量控制显示器扬声器，内屏使用系统输出音量。",
                       "External displays use DDC/CI hardware control; displays without DDC fall back to gamma dimming. Volume controls monitor speakers, while built-in displays use system output volume."))
                    .font(.caption2)
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)

                Divider().padding(.vertical, 2)

                AudioForwardRow()
            }
        }
        .onAppear {
            volumeProxyEnabled = DisplayControlManager.volumeProxyEnabled
            control.refresh()
            AudioForwardService.shared.refresh()
        }
    }
}

/// 虚拟输出 → 物理显示器 的转发服务状态行。
/// 这块解决的是「选了 MacHead Virtual Output 却没声音」：虚拟设备只写共享内存，
/// 必须有常驻进程把样本送到 DELL。以前要手动开终端跑，现在由这里安装与修复。
private struct AudioForwardRow: View {
    @ObservedObject private var forward = AudioForwardService.shared

    private var statusColor: Color {
        switch forward.status {
        case .running: return .green
        case .stopped, .failed: return .orange
        case .driverMissing, .helperMissing: return .red
        case .disabled: return .secondary
        }
    }

    private var statusText: String {
        switch forward.status {
        case .disabled:
            return L("已关闭", "Off")
        case .helperMissing:
            return L("App 包内缺少转发器，请重新构建或重新安装 MacHead",
                     "Forwarder missing from the app bundle — rebuild or reinstall MacHead")
        case .driverMissing:
            return L("未检测到 MacHead Virtual Output —— HAL 驱动还没装",
                     "MacHead Virtual Output not found — the HAL driver is not installed")
        case .stopped:
            return L("服务未运行，点「修复」重新拉起",
                     "Service is not running — click Repair")
        case .running:
            if forward.forwardingRate > 1000 {
                return L(String(format: "运行中 · 正在转发 %.0f 帧/秒", forward.forwardingRate),
                         String(format: "Running · forwarding %.0f frames/s", forward.forwardingRate))
            }
            return L("运行中 · 待机（当前没有音频播放）",
                     "Running · idle (nothing playing)")
        case .failed(let message):
            return message.isEmpty ? L("启动失败", "Failed to start") : message
        }
    }

    private var showsRepairButton: Bool {
        switch forward.status {
        case .stopped, .failed: return true
        default: return false
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 6) {
                Circle()
                    .fill(statusColor)
                    .frame(width: 7, height: 7)
                Text(L("DELL 音频转发", "DELL audio forwarding"))
                    .font(.system(size: 12, weight: .medium))
                Spacer()
                if showsRepairButton {
                    Button(L("修复", "Repair")) { forward.repair() }
                        .buttonStyle(.link)
                        .font(.caption2)
                }
                Toggle("", isOn: $forward.isEnabled)
                    .toggleStyle(.switch)
                    .labelsHidden()
                    .controlSize(.mini)
            }

            Text(statusText)
                .font(.caption2)
                .foregroundColor(.secondary)
                .fixedSize(horizontal: false, vertical: true)

            Text(L("虚拟输出本身不发声，需要常驻转发器把音频送回显示器；开启后登录自动启动，退出 App 也不影响。",
                   "The virtual output is silent by itself — a background forwarder sends audio back to the display. Once enabled it starts at login and keeps running after the app quits."))
                .font(.caption2)
                .foregroundColor(.secondary.opacity(0.8))
                .fixedSize(horizontal: false, vertical: true)
        }
    }
}

private struct DisplayControlRow: View {
    let display: DisplayControlState
    let compact: Bool
    @ObservedObject private var control = DisplayControlManager.shared

    private var kindLabel: String {
        switch display.kind {
        case .appleNative: return L("原生", "Native")
        case .ddc: return L("DDC/CI", "DDC/CI")
        case .software: return L("软件", "Software")
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: compact ? 6 : 8) {
            HStack(spacing: 6) {
                Image(systemName: display.isBuiltIn ? "laptopcomputer" : "display")
                    .font(.system(size: compact ? 10 : 12, weight: .medium))
                    .foregroundColor(.secondary)
                Text(display.name)
                    .font(.system(size: compact ? 11 : 13, weight: .medium))
                    .lineLimit(1)
                Spacer()
                Text(kindLabel)
                    .font(.system(size: compact ? 9 : 10, weight: .semibold))
                    .foregroundColor(.secondary)
                    .padding(.horizontal, 5)
                    .padding(.vertical, 2)
                    .background(Color.secondary.opacity(0.10))
                    .cornerRadius(4)
            }

            if display.supportsBrightness {
                HStack(spacing: 8) {
                    Image(systemName: "sun.max.fill")
                        .font(.system(size: compact ? 10 : 12))
                        .foregroundColor(.orange)
                        .frame(width: 16)
                    Slider(value: Binding(
                        get: { display.brightness },
                        set: { control.setBrightness($0, for: display.id) }
                    ), in: 0...1)
                        .frame(maxWidth: .infinity)
                    Text("\(Int((display.brightness * 100).rounded()))%")
                        .font(.system(size: compact ? 10 : 11, weight: .medium, design: .monospaced))
                        .foregroundColor(.secondary)
                        .frame(width: 34, alignment: .trailing)
                }
            }

            if display.supportsVolume {
                HStack(spacing: 8) {
                    Button(action: { control.toggleMute(for: display.id) }) {
                        Image(systemName: display.isMuted ? "speaker.slash.fill" : "speaker.wave.2.fill")
                            .font(.system(size: compact ? 10 : 12))
                            .foregroundColor(display.isMuted ? .red : .blue)
                    }
                    .buttonStyle(PlainButtonStyle())
                    .frame(width: 16)
                    .help(display.isMuted ? L("取消静音", "Unmute") : L("静音", "Mute"))
                    Slider(value: Binding(
                        get: { display.volume },
                        set: { control.setVolume($0, for: display.id) }
                    ), in: 0...1)
                        .frame(maxWidth: .infinity)
                    Text("\(Int((display.volume * 100).rounded()))%")
                        .font(.system(size: compact ? 10 : 11, weight: .medium, design: .monospaced))
                        .foregroundColor(.secondary)
                        .frame(width: 34, alignment: .trailing)
                }
            }

            if display.volumeProxyPending {
                Text(L("⚠ 此屏 DDC 音量不可控；拖动音量滑块会把声音切到「\(DisplayControlManager.volumeControlDeviceName())」并调它的音量",
                       "⚠ This display's DDC volume is uncontrollable; dragging the volume slider will switch audio to \"\(DisplayControlManager.volumeControlDeviceName())\""))
                    .font(.system(size: compact ? 9 : 10))
                    .foregroundColor(.orange)
                    .fixedSize(horizontal: false, vertical: true)
            } else if display.volumeViaSystem {
                Text(L("⚠ 声音走系统输出，此处控制「\(DisplayControlManager.volumeControlDeviceName())」",
                       "Audio goes through system output; this controls \"\(DisplayControlManager.volumeControlDeviceName())\""))
                    .font(.system(size: compact ? 9 : 10))
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else if display.kind == .ddc {
                Text(L("音量经 DDC 直接控制显示器喇叭（无需 eqMac 驱动）",
                       "Volume controls the display speaker via DDC (no eqMac driver needed)"))
                    .font(.system(size: compact ? 9 : 10))
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(.vertical, compact ? 2 : 4)
    }
}
