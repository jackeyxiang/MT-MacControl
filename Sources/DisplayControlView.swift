//  DisplayControlView.swift
//  MacHead - 显示器亮度 / 音量控制 UI（菜单栏 Popover 与偏好共用）

import SwiftUI

struct DisplayControlPanel: View {
    @ObservedObject private var control = DisplayControlManager.shared
    @ObservedObject private var l10n = LocalizationManager.shared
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
                Text(L("外接显示器通过 DDC/CI 硬件调节；不支持 DDC 时使用 Gamma 软件调光。音量控制显示器扬声器，内屏使用系统输出音量。",
                       "External displays use DDC/CI hardware control; displays without DDC fall back to gamma dimming. Volume controls monitor speakers, while built-in displays use system output volume."))
                    .font(.caption2)
                    .foregroundColor(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .onAppear { control.refresh() }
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

            if display.volumeViaSystem {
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
