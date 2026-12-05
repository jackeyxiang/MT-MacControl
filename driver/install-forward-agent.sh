#!/bin/bash
#
# install-forward-agent.sh —— 把转发器装成登录常驻服务（LaunchAgent）
#
# 为什么需要它：
#   虚拟设备只负责把音频写进共享内存环，必须有一个进程把环里的样本送到物理输出。
#   手动开终端跑 `machead-forward` 的用法不可持续：关终端、注销、重启 coreaudiod
#   都会断，用户看到的现象就是「选了 MacHead 但没有声音」。
#   装成 LaunchAgent 后：登录即启动、异常退出自动拉起、日志固定落在
#   ~/Library/Logs/MacHead/forward.log。
#
# 用法：
#   ./driver/install-forward-agent.sh              # 默认目标设备 P2415Q
#   ./driver/install-forward-agent.sh DELL         # 按名字子串匹配其它显示器
#   ./driver/install-forward-agent.sh --uninstall  # 停止并移除
#
# 注意：必须在「已经登录的图形会话」的 Terminal 里执行。
#       在受限的远程/沙箱环境里 launchctl bootstrap 会返回 Input/output error (5)，
#       这不是 plist 有问题，换个正常终端即可。

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BIN="${ROOT}/build/machead-forward"
LABEL="com.machead.forward"
PLIST="${HOME}/Library/LaunchAgents/${LABEL}.plist"
LOG_DIR="${HOME}/Library/Logs/MacHead"
DOMAIN="gui/$(id -u)"

if [ "${1:-}" = "--uninstall" ]; then
    launchctl bootout "${DOMAIN}/${LABEL}" 2>/dev/null
    rm -f "${PLIST}"
    echo "已停止并移除 ${LABEL}"
    echo "  日志保留在 ${LOG_DIR}/forward.log"
    exit 0
fi

DEVICE="${1:-P2415Q}"

if [ ! -x "${BIN}" ]; then
    echo "❌ 找不到可执行文件：${BIN}"
    echo "   先跑 ./driver/build-driver.sh"
    exit 1
fi

mkdir -p "${HOME}/Library/LaunchAgents" "${LOG_DIR}"

cat > "${PLIST}" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>${LABEL}</string>
    <key>ProgramArguments</key>
    <array>
        <string>${BIN}</string>
        <string>--device</string>
        <string>${DEVICE}</string>
        <string>--seconds</string>
        <string>0</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <!-- 异常退出（设备暂时不在、coreaudiod 重启）自动拉起；
         10 秒节流避免设备真不在时疯狂重启。 -->
    <key>KeepAlive</key>
    <dict>
        <key>SuccessfulExit</key>
        <false/>
    </dict>
    <key>ThrottleInterval</key>
    <integer>10</integer>
    <key>ProcessType</key>
    <string>Interactive</string>
    <key>StandardOutPath</key>
    <string>${LOG_DIR}/forward.log</string>
    <key>StandardErrorPath</key>
    <string>${LOG_DIR}/forward.log</string>
</dict>
</plist>
EOF

# 重装时先卸旧的，避免 bootstrap 撞上已存在实例
launchctl bootout "${DOMAIN}/${LABEL}" 2>/dev/null

if ! launchctl bootstrap "${DOMAIN}" "${PLIST}"; then
    echo "❌ launchctl bootstrap 失败（上面的错误码）。"
    echo "   若为 Input/output error，请确认是在图形会话的 Terminal 里执行。"
    echo "   临时可用前台方式验证：${BIN} --device ${DEVICE} --seconds 0"
    exit 2
fi

sleep 1
echo "✅ 已安装并启动 ${LABEL}（目标设备：${DEVICE}）"
launchctl print "${DOMAIN}/${LABEL}" 2>/dev/null | sed -n '1,6p'
echo "--- 日志尾 ---"
tail -5 "${LOG_DIR}/forward.log" 2>/dev/null
echo
echo "停止服务：launchctl bootout ${DOMAIN}/${LABEL}"
echo "卸载配置：./driver/install-forward-agent.sh --uninstall"
