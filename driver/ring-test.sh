#!/bin/bash
# ring-test.sh —— P1 关卡：验证「虚拟设备 → 共享内存环 → 用户态」这条转发链路
#
# 它做的事：
#   1. 装驱动、重启 coreaudiod
#   2. 用 tone-source 把测试音**定向**送到 MacHead 设备（不改系统默认输出）
#   3. 用 ring-reader 从共享内存里把音频读出来，统计速率/溢出/欠载，并存一份 WAV
#   4. 给出判定
#
# 用法：
#   sudo ./driver/ring-test.sh              # 跑 6 秒
#   sudo ./driver/ring-test.sh --seconds 15
#   sudo ./driver/ring-test.sh --cleanup    # 卸载驱动并重启音频
#
# 安全：全程不碰系统默认输出。Ctrl-C 中断也会清理后台进程。

set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRIVER_SRC="$ROOT/build/MacHeadAudio.driver"
DRIVER_DST="/Library/Audio/Plug-Ins/HAL/MacHeadAudio.driver"
RING_READER="$ROOT/build/ring-reader"
TONE="$ROOT/build/tone-source"
WAV_OUT="/tmp/machead-ring-$(date +%H%M%S).wav"

SECONDS_RUN=6
MODE="run"
RING_RC=1       # 预置：任何一步提前退出都不会触发 set -u
WAV_CHECK=0
KEEP_ON_FAIL=0
DRIVER_INSTALLED=0

while [ $# -gt 0 ]; do
    case "$1" in
        --seconds) SECONDS_RUN="${2:-6}"; shift 2 ;;
        --cleanup) MODE="cleanup"; shift ;;
        --keep)    KEEP_ON_FAIL=1; shift ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "未知参数: $1"; exit 2 ;;
    esac
done

if [ "$EUID" -ne 0 ]; then
    echo "❌ 需要 root（要往 /Library/Audio/Plug-Ins/HAL 写驱动）"
    echo "   请用: sudo ./driver/ring-test.sh"
    exit 1
fi

RUNUSER="${SUDO_USER:-}"
if [ -z "$RUNUSER" ] || [ "$RUNUSER" = "root" ]; then
    echo "⚠️ 找不到原始用户，工具将以 root 运行（共享内存是 0666，功能不受影响）"
    RUNUSER="root"
fi
asuser() { sudo -u "$RUNUSER" "$@"; }

TONE_PID=""
cleanup_proc() {
    if [ -n "$TONE_PID" ] && kill -0 "$TONE_PID" 2>/dev/null; then
        kill "$TONE_PID" 2>/dev/null
        wait "$TONE_PID" 2>/dev/null
    fi
}

# 失败/中断时自动卸载驱动。
# 教训：脚本中途崩掉（例如被一个未定义变量带崩）会把驱动留在系统里，
# 虚拟设备一直挂在 HAL 宿主上，用户就得带着它排查问题。
on_exit() {
    local rc=$?
    cleanup_proc
    if [ "$rc" -ne 0 ] && [ "$DRIVER_INSTALLED" -eq 1 ] && [ "$KEEP_ON_FAIL" -eq 0 ]; then
        echo ""
        echo "======== 自动收拾现场（失败时默认不把驱动留在系统里）========"
        rm -rf "$DRIVER_DST"
        if restart_audio; then echo "✅ 驱动已卸载，音频子系统正常"; else echo "⚠️ 驱动已卸载，但音频子系统响应慢"; fi
        echo "   想保留驱动排查请加 --keep 重跑"
    fi
    return 0
}
trap on_exit EXIT
trap 'exit 130' INT TERM

restart_audio() {
    killall coreaudiod 2>/dev/null
    for _ in $(seq 1 40); do
        if asuser "$ROOT/build/device-probe" >/dev/null 2>&1; then return 0; fi
        sleep 0.25
    done
    return 1
}

driver_present() {
    asuser "$ROOT/build/device-probe" 2>/dev/null | grep -q "MacHead Virtual Output"
}

#--------------------------------------------------------------------------------------------------
# 卸载模式
#--------------------------------------------------------------------------------------------------
if [ "$MODE" = "cleanup" ]; then
    echo "======== 卸载驱动 ========"
    rm -rf "$DRIVER_DST"
    if restart_audio; then echo "✅ 已卸载，音频子系统正常"; else echo "⚠️ 已卸载，但音频子系统响应慢"; fi
    if driver_present; then echo "⚠️ 设备仍在列表里（可能还有缓存，重启后消失）"; else echo "✅ 设备已从列表移除"; fi
    echo "共享内存文件仍留在 /tmp 之外，驱动下次加载会重置它，无需手动清理。"
    exit 0
fi

#--------------------------------------------------------------------------------------------------
# 0. 前置检查
#--------------------------------------------------------------------------------------------------
echo "======== 0. 前置检查 ========"
for f in "$DRIVER_SRC" "$RING_READER" "$TONE"; do
    if [ ! -e "$f" ]; then
        echo "❌ 缺少 $f"
        echo "   先跑: ./driver/build-driver.sh"
        exit 1
    fi
done
echo "✅ 构建产物齐全"
echo "   用户态工具将以 $RUNUSER 身份运行"

# 环逻辑自测：环本身有 bug 就别浪费真机时间
if [ -x "$ROOT/build/ring-selftest" ]; then
    if ! "$ROOT/build/ring-selftest" > /tmp/machead-ring-selftest.log 2>&1; then
        echo "❌ 环逻辑自测失败，先修代码："
        tail -5 /tmp/machead-ring-selftest.log
        exit 1
    fi
    echo "✅ 环逻辑自测通过（$(grep '结果:' /tmp/machead-ring-selftest.log | tr -d ' ')）"
fi

echo "当前设备（基线）："
asuser "$ROOT/build/device-probe" 2>/dev/null | head -8

#--------------------------------------------------------------------------------------------------
# 1. 安装驱动
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 1. 安装驱动 ========"
rm -rf "$DRIVER_DST"
cp -R "$DRIVER_SRC" "$DRIVER_DST" || { echo "❌ 拷贝驱动失败"; exit 1; }
DRIVER_INSTALLED=1
echo "已安装到 $DRIVER_DST"

echo "重启 coreaudiod（会有 1~2 秒静音）..."
if ! restart_audio; then
    echo "❌ 音频子系统在 10 秒内没有恢复响应"
    exit 1
fi

for _ in $(seq 1 30); do
    driver_present && break
    sleep 0.5
done

if ! driver_present; then
    echo "❌ 设备没出现在 HAL 列表里 —— 驱动没被加载"
    echo "   诊断: log show --last 2m --predicate 'subsystem == \"com.machead.audio\"'"
    exit 1
fi
echo "✅ 设备已出现"

#--------------------------------------------------------------------------------------------------
# 2. 控制块基线（此时没人播放，回调应为 0）
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 2. 共享内存控制块（播放前）========"
if ! asuser "$RING_READER" --stats-only; then
    echo "❌ 读不到共享内存 —— 驱动侧的 ShmAttach 没成功"
    echo "   诊断: log show --last 2m --predicate 'subsystem == \"com.machead.audio\"' | grep SHM"
    exit 1
fi

#--------------------------------------------------------------------------------------------------
# 3. 定向播放测试音
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 3. 启动测试音（定向到虚拟设备）========"
asuser "$TONE" --seconds $((SECONDS_RUN + 14)) --level 0.25 > /tmp/machead-tone.log 2>&1 &
TONE_PID=$!
sleep 1.5

if ! kill -0 "$TONE_PID" 2>/dev/null; then
    echo "❌ tone-source 启动失败："
    cat /tmp/machead-tone.log
    exit 1
fi
sed -n '1,4p' /tmp/machead-tone.log

#--------------------------------------------------------------------------------------------------
# 4. 读环
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 4. 从共享内存环读取音频 ========"
# --wait-io：reader 先等驱动收到第一帧 IO 再开始计时。
# 音源从启动到 HAL 真正开始拉数据通常要 2~4 秒，不等就会把这段空转算成欠载（会误报 64%）。
asuser "$RING_READER" --seconds "$SECONDS_RUN" --wait-io 20 --wav "$WAV_OUT"
RING_RC=$?

cleanup_proc
TONE_PID=""

#--------------------------------------------------------------------------------------------------
# 4.5 内容校验：确认声道没串、不是静音、音高正确
#--------------------------------------------------------------------------------------------------
WAV_CHECK=0
if [ "$RING_RC" -eq 0 ] && [ -f "$WAV_OUT" ] && command -v python3 >/dev/null 2>&1; then
    echo ""
    echo "======== 4.5 校验 WAV 内容（是否真的是 左440Hz / 右660Hz）========"
    python3 -c '
import struct, sys, math
raw = open(sys.argv[1], "rb").read()
i = raw.find(b"data")
if i < 0:
    print("❌ 找不到 data chunk"); sys.exit(1)
n = struct.unpack("<I", raw[i+4:i+8])[0]
v = struct.unpack("<%df" % (n//4), raw[i+8:i+8+n])
L, R = v[0::2], v[1::2]
if len(L) < 9600:
    print("❌ 音频太短（%d 帧），无法校验" % len(L)); sys.exit(1)
def amp(x, f, sr=48000.0):
    w = 2*math.pi*f/sr; c = 2*math.cos(w); s1 = s2 = 0.0
    for t in x:
        s0 = t + c*s1 - s2; s2 = s1; s1 = s0
    return math.sqrt(s1*s1 + s2*s2 - c*s1*s2)/len(x)
seg  = L[2400:2400+16384] if len(L) > 20000 else L
segR = R[2400:2400+16384] if len(R) > 20000 else R
al440, al660 = amp(seg, 440), amp(seg, 660)
ar440, ar660 = amp(segR, 440), amp(segR, 660)
peak = max(max(map(abs, seg)), max(map(abs, segR)))
print("峰值      : %.4f（音源幅度 0.25 × 设备音量，故不必等于 0.25）" % peak)
print("左声道    : 440Hz %.5f / 660Hz %.5f  → %.0f Hz" % (al440, al660, 440 if al440 > al660 else 660))
print("右声道    : 440Hz %.5f / 660Hz %.5f  → %.0f Hz" % (ar440, ar660, 440 if ar440 > ar660 else 660))
# 不能卡绝对峰值：驱动写进环的是「已乘过音量」的样本，音量为 0.11 时峰值只有 0.027。
# 改成音量无关的判据：非静音 + 每个声道的主频必须是另一个频率的 4 倍以上（声道没串）。
ok = peak > 0.002 and al440 > al660 * 4 and ar660 > ar440 * 4
print("判定      :", "✅ 左 440 / 右 660，声道未串、无静音" if ok
      else "❌ 内容不对（静音 / 声道串了 / 音高错）")
sys.exit(0 if ok else 1)
' "$WAV_OUT"
    WAV_CHECK=$?
fi

#--------------------------------------------------------------------------------------------------
# 5. 结果
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 5. 结果 ========"
FAIL_RC=0
if [ "$RING_RC" -ne 0 ] || [ "$WAV_CHECK" -ne 0 ]; then FAIL_RC=1; fi

if [ "$FAIL_RC" -eq 0 ]; then
    echo "✅ P1 关卡通过 —— 音频从驱动连续流到用户态，且内容正确"
    echo ""
    echo "产物：$WAV_OUT"
    echo "  这个 WAV 是「从共享内存里原样读出来」的音频，可以直接播放核对："
    echo "    afplay $WAV_OUT          # 左声道 440Hz / 右声道 660Hz"
    echo "    open -a 'QuickTime Player' $WAV_OUT"
    echo "  听到左右两个不同音高 = 声道没串、数据没乱。"
    echo ""
    echo "下一步（P2）：把这个读循环换成向 DELL 设备推送的 AUHAL 输出。"
else
    if [ "$RING_RC" -ne 0 ]; then
        echo "❌ P1 关卡未通过（ring-reader 退出码 ${RING_RC}，见上面的汇总）"
    else
        echo "❌ P1 关卡未通过（WAV 内容校验失败）"
    fi
    echo ""
    echo "--- 驱动侧 IO 日志（最近 5 分钟）---"
    log show --last 5m --predicate 'subsystem == "com.machead.audio"' 2>/dev/null \
        | grep -E "STARTIO|STOPIO|IO write|SHM" | tail -20
    echo ""
    echo "排查顺序："
    echo "  1. 「从未收到 IO 回调」→ 音源没起来，看 /tmp/machead-tone.log"
    echo "  2. 「有回调但一帧没读到」→ 环写入没生效，看驱动 SHM 日志"
    echo "  3. 「交付率不足」→ 读端消费慢，看每秒 miss 是否持续增长"
    echo "  4. 「速率偏差」→ 宿主时钟漂移，P3 再处理"
fi

echo ""
echo "驱动仍处于安装状态（虚拟设备会留在列表里，但系统默认输出没变）。"
echo "清理：sudo ./driver/ring-test.sh --cleanup"

exit "$FAIL_RC"
