#!/bin/bash
# forward-test.sh —— P2 关卡：验证「虚拟设备 → 共享内存环 → 真实设备(DELL)」整条通路
#
# 与 ring-test.sh 的分工：
#   ring-test  = 环本身通不通（读到数据就算过）
#   forward-test = 数据能否真正推进物理设备的 IO 缓冲（有人消费、且不是静音）
#
# 它做的事：
#   1. 装驱动、重启 coreaudiod
#   2. 用 tone-source 把测试音**定向**送进虚拟设备（不动系统默认输出）
#   3. 等音源预热，再启动转发器，把环里的音频推进 DELL
#   4. 收尾后按「回调数 / 转发帧数 / 音频峰值 / 欠载率」判定
#
# 安全边界：
#   · 全程不切换系统默认输出，Ctrl-C 也不会把你的声音弄丢
#   · 唯一系统级改动是安装 HAL 驱动（--cleanup 可卸载）
#
# 用法：
#   sudo ./driver/forward-test.sh                      # 默认 6 秒
#   sudo ./driver/forward-test.sh --seconds 15
#   sudo ./driver/forward-test.sh --device "P2415Q"
#   sudo ./driver/forward-test.sh --keep               # 失败也保留驱动（默认失败自动卸载）
#   sudo ./driver/forward-test.sh --phys               # 转发时同步用麦克风回录，自动判定空气里有没有声
#   sudo ./driver/forward-test.sh --cpu                # 只看 CPU 归因，不改任何东西
#   sudo ./driver/forward-test.sh --cleanup            # 卸载驱动

set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRIVER_SRC="$ROOT/build/MacHeadAudio.driver"
DRIVER_DST="/Library/Audio/Plug-Ins/HAL/MacHeadAudio.driver"
FORWARD="$ROOT/build/machead-forward"
TONE="$ROOT/build/tone-source"
PROBE="$ROOT/build/device-probe"
FWD_LOG="/tmp/machead-forward.log"
TONE_LOG="/tmp/machead-tone.log"

SECONDS_RUN=6
DEVICE_HINT="DELL"
MODE="run"
KEEP_ON_FAIL=0
FORWARD_RC=1
FWD_PID=""
TONE_PID=""
CPU_PID=""
DRIVER_INSTALLED=0

PIDCPU="$ROOT/build/pid-cpu"
PROCCPU="$ROOT/build/proc-cpu"
SYSCPU="$ROOT/build/sys-cpu"
CPU_LOG="/tmp/machead-cpu.log"
SPIN_THRESHOLD=80

# 物理回录：CoreAudio 只能证明帧被设备取走，证明不了空气里有声。
# --phys 会在转发进行中用本机麦克风录音，事后比对 440/660 两个频点的能量。
PHYS_CHECK=0
PHYS="$ROOT/build/phys-probe"
PHYS_BASE_LOG="/tmp/machead-phys-base.log"
PHYS_PLAY_LOG="/tmp/machead-phys-play.log"
PHYS_PID=""
PHYS_RC=1

while [ $# -gt 0 ]; do
    case "$1" in
        --seconds) SECONDS_RUN="${2:-6}"; shift 2 ;;
        --device)  DEVICE_HINT="${2:-DELL}"; shift 2 ;;
        --cleanup) MODE="cleanup"; shift ;;
        --cpu)     MODE="cpu"; shift ;;
        --keep)    KEEP_ON_FAIL=1; shift ;;
        --phys)    PHYS_CHECK=1; shift ;;
        -h|--help) sed -n '2,26p' "$0"; exit 0 ;;
        *) echo "未知参数: $1"; exit 2 ;;
    esac
done

if [ "$EUID" -ne 0 ]; then
    if [ "$MODE" = "cpu" ]; then
        echo "❌ --cpu 需要 root：音频宿主是 root 进程，普通用户读不到它的 CPU 时间"
        echo "   请用: sudo ./driver/forward-test.sh --cpu（只读，不改任何东西）"
    else
        echo "❌ 需要 root（要往 /Library/Audio/Plug-Ins/HAL 写驱动）"
        echo "   请用: sudo ./driver/forward-test.sh"
    fi
    exit 1
fi

RUNUSER="${SUDO_USER:-}"
if [ -z "$RUNUSER" ] || [ "$RUNUSER" = "root" ]; then
    echo "⚠️ 找不到原始用户，工具将以 root 运行（AUHAL 可能拿不到用户音频会话）"
    RUNUSER="root"
fi
asuser() { sudo -u "$RUNUSER" "$@"; }

# 优雅停掉用户态工具：先 SIGTERM（两个工具都注册了 handler，会正常 AudioUnitUninitialize
# 并触发 StopIO），等 2 秒还没退再 SIGKILL。直接 kill -9 会让 AUHAL 跳过拆解流程，
# 上一次留下"宿主拿着一个没有客户端的设备"就是这么来的。
stop_tool() {
    local pid="$1" name="$2" i
    if [ -z "$pid" ] || ! kill -0 "$pid" 2>/dev/null; then return 0; fi
    kill "$pid" 2>/dev/null
    for i in 1 2 3 4 5 6 7 8; do
        kill -0 "$pid" 2>/dev/null || return 0
        sleep 0.25
    done
    kill -9 "$pid" 2>/dev/null
    echo "   （${name} 没响应 SIGTERM，已强制结束）"
    return 0
}

cleanup_proc() {
    if [ -n "$CPU_PID" ] && kill -0 "$CPU_PID" 2>/dev/null; then
        kill "$CPU_PID" 2>/dev/null
    fi
    CPU_PID=""
    stop_tool "$FWD_PID" "转发器"
    stop_tool "$TONE_PID" "音源"
    stop_tool "$PHYS_PID" "回录"
    # sudo -u 启动的子进程不一定是我们的直接子进程，补一刀兜底
    pkill -u "$RUNUSER" -f "tone-source" 2>/dev/null
    pkill -u "$RUNUSER" -f "machead-forward" 2>/dev/null
    pkill -u "$RUNUSER" -f "phys-probe" 2>/dev/null
    return 0
}

# 卸载驱动 + 重启音频：把机器恢复到"什么都没装"的状态。
# 这条路径必须绝对可靠 —— 用户明确要求不能把机器烧了。
uninstall_driver() {
    rm -rf "$DRIVER_DST"
    DRIVER_INSTALLED=0
    if restart_audio; then
        echo "✅ 驱动已卸载，音频子系统正常"
    else
        echo "⚠️ 驱动已卸载，但音频子系统响应慢（等几秒会自恢复）"
    fi
}

on_exit() {
    local rc=$?
    cleanup_proc
    # 失败/中断时自动卸载：否则驱动会一直留在系统里，宿主也一直挂着
    if [ "$rc" -ne 0 ] && [ "$DRIVER_INSTALLED" -eq 1 ] && [ "$KEEP_ON_FAIL" -eq 0 ]; then
        echo ""
        echo "======== 自动收拾现场（失败时默认不把驱动留在系统里）========"
        uninstall_driver
        echo "   想保留驱动排查请加 --keep 重跑"
    fi
    return 0
}
trap on_exit EXIT
trap 'exit 130' INT TERM

restart_audio() {
    killall coreaudiod 2>/dev/null
    for _ in $(seq 1 40); do
        if asuser "$PROBE" >/dev/null 2>&1; then return 0; fi
        sleep 0.25
    done
    return 1
}

driver_present() {
    asuser "$PROBE" 2>/dev/null | grep -q "MacHead Virtual Output"
}

# 我们自己那个 HAL 宿主进程（ps/comm 里显示为 "Core Audio Driver (MacHeadAudio.driver)"）
helper_pid() {
    pgrep -f "MacHeadAudio.driver" 2>/dev/null | head -1
}

#--------------------------------------------------------------------------------------------------
# CPU 归因模式（只读，不安装/不卸载/不改系统设置）
#   为什么要这个模式：上一轮报"CPU 100%"，但 ps 的 %cpu 是一分钟衰减平均值，会骗人；
#   而音频宿主是 root 进程，普通用户读不到它的 rusage。所以必须在 sudo 下量。
#--------------------------------------------------------------------------------------------------
if [ "$MODE" = "cpu" ]; then
    echo "======== CPU 归因（只读，不改任何东西）========"
    if [ -x "$SYSCPU" ]; then "$SYSCPU" 3; else echo "缺少 build/sys-cpu"; fi
    echo ""
    if [ -x "$PROCCPU" ]; then
        "$PROCCPU" 3 12
    else
        echo "缺少 build/proc-cpu"
    fi
    echo ""
    HP="$(helper_pid)"
    if [ -n "$HP" ] && [ -x "$PIDCPU" ]; then
        echo "--- MacHead 驱动宿主 ---"
        "$PIDCPU" "$HP" 3
    elif [ -n "$HP" ]; then
        echo "MacHead 驱动宿主 pid=${HP}（缺少 build/pid-cpu，无法测量）"
    else
        echo "MacHead 驱动宿主没在跑 —— 驱动当前未加载"
    fi
    echo ""
    echo "判读："
    echo "  · MacHead 宿主 CPU 个位数  → 驱动侧正常"
    echo "  · MacHead 宿主 CPU ≥80%    → 驱动空转，请 sudo ./driver/forward-test.sh --cleanup"
    echo "  · 宿主正常但整机仍忙       → 占用来自别的进程，看上面进程表"
    exit 0
fi

#--------------------------------------------------------------------------------------------------
# 卸载模式
#--------------------------------------------------------------------------------------------------
if [ "$MODE" = "cleanup" ]; then
    echo "======== 卸载驱动 ========"
    rm -rf "$DRIVER_DST"
    if restart_audio; then echo "✅ 已卸载，音频子系统正常"; else echo "⚠️ 已卸载，但音频子系统响应慢"; fi
    if driver_present; then echo "⚠️ 设备仍在列表里（重启后消失）"; else echo "✅ 设备已从列表移除"; fi
    exit 0
fi

#--------------------------------------------------------------------------------------------------
# 0. 前置检查
#--------------------------------------------------------------------------------------------------
echo "======== 0. 前置检查 ========"
for f in "$DRIVER_SRC" "$FORWARD" "$TONE" "$PROBE"; do
    if [ ! -e "$f" ]; then
        echo "❌ 缺少 $f"
        echo "   先跑: ./driver/build-driver.sh"
        exit 1
    fi
done
echo "✅ 构建产物齐全"
echo "   用户态工具将以 ${RUNUSER} 身份运行"

echo ""
echo "⚠️ 请确认：DELL 显示器已开机、未休眠、音量不是 0 —— 待会儿要人耳确认"
echo "   本脚本不会改动系统默认输出，测试音只定向送进虚拟设备"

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
    exit 1
fi
echo "✅ 设备已出现"

# 音量兜底：新装的虚拟设备，系统可能把音量恢复成极低值（实测出现过 0.0278 ≈ -31 dB）。
# 那种状态下链路全通、回调全绿、峰值 0.25 也正常，但人耳几乎听不到 —— 极易误判成驱动坏了。
VOLUME_TOOL="$ROOT/build/machead-volume"
if [ -x "$VOLUME_TOOL" ]; then
    VOL_LINE="$(asuser "$VOLUME_TOOL" 2>/dev/null | sed -n 's/.*element 0: \([0-9.]*\).*/\1/p' | head -1)"
    if [ -n "$VOL_LINE" ]; then
        echo "当前虚拟设备音量: $VOL_LINE"
        if awk -v v="$VOL_LINE" 'BEGIN{exit !(v < 0.15)}'; then
            echo "⚠️ 音量过低（${VOL_LINE}），低于 0.15 时几乎听不到，先拉到 0.70"
            asuser "$VOLUME_TOOL" 0.70 >/dev/null 2>&1
            echo "   → 已设为 0.70（验证完可以自己拖回想要的值）"
        fi
    fi
fi

#--------------------------------------------------------------------------------------------------
# 2. 先起音源：让环进入"有数据"的稳态，再挂转发器
#    顺序很重要：转发器先起会对着空环补静音，欠载率被预热期拉高，判定会误报
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 2. 启动测试音（定向到虚拟设备）========"
asuser "$TONE" --seconds $((SECONDS_RUN + 20)) --level 0.25 > "$TONE_LOG" 2>&1 &
TONE_PID=$!
sleep 3

if ! kill -0 "$TONE_PID" 2>/dev/null; then
    echo "❌ tone-source 启动失败："
    cat "$TONE_LOG"
    exit 1
fi
sed -n '1,3p' "$TONE_LOG"

# 基线：此刻 tone-source 只在往虚拟设备写环，DELL 那边还没被拉起，应当接近环境噪声
if [ "$PHYS_CHECK" -eq 1 ] && [ -x "$PHYS" ]; then
    echo ""
    echo "--- 物理回录：先录 2 秒基线（DELL 尚未出声）---"
    asuser "$PHYS" --mic 2 > "$PHYS_BASE_LOG" 2>&1
    sleep 0.3
    grep -E "整体 RMS|440Hz=" "$PHYS_BASE_LOG" | sed 's/^/  /'
elif [ "$PHYS_CHECK" -eq 1 ]; then
    echo "⚠️ 没找到 ${PHYS}，跳过物理回录（先跑 ./driver/build-driver.sh）"
    PHYS_CHECK=0
fi

#--------------------------------------------------------------------------------------------------
# 3. 启动转发器
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 3. 启动转发器（→ ${DEVICE_HINT}）========"
asuser "$FORWARD" --device "$DEVICE_HINT" --seconds $((SECONDS_RUN + 2)) > "$FWD_LOG" 2>&1 &
FWD_PID=$!

# 等它打出 READY（找到设备并启动 IO）
ready=0
for _ in $(seq 1 40); do
    if grep -q "^READY" "$FWD_LOG" 2>/dev/null; then ready=1; break; fi
    if ! kill -0 "$FWD_PID" 2>/dev/null; then break; fi
    sleep 0.25
done
if [ "$ready" -ne 1 ]; then
    echo "❌ 转发器没能启动，日志："
    cat "$FWD_LOG"
    echo ""
    echo "常见原因："
    echo "  1. 没找到设备 → 用 ./build/machead-forward --list 看可用设备名"
    echo "  2. 设备被独占 → 关掉占用 DELL 的程序"
    exit 1
fi
grep -E "目标设备|设备采样率|^READY" "$FWD_LOG"

# 转发已经跑起来了，同步开录 —— 这一段才是有声音的
if [ "$PHYS_CHECK" -eq 1 ]; then
    asuser "$PHYS" --mic "$SECONDS_RUN" > "$PHYS_PLAY_LOG" 2>&1 &
    PHYS_PID=$!
    echo "🎤 已开始物理回录（${SECONDS_RUN} 秒）"
fi

echo ""
echo "转发中（每秒一行）："

# 看门狗：边转发边量 MacHead 宿主的真实 CPU（累计时间增量，不是 ps 的衰减平均）。
# 一旦空转立刻中止 —— 用户的硬要求是「不能把机器烧了」。
HOST_PID="$(helper_pid)"
: > "$CPU_LOG"
if [ -n "$HOST_PID" ] && [ -x "$PIDCPU" ]; then
    "$PIDCPU" --monitor "$HOST_PID" 1 $((SECONDS_RUN + 6)) > "$CPU_LOG" 2>&1 &
    CPU_PID=$!
fi

SPIN_CPU=""
for _ in $(seq 1 "$SECONDS_RUN"); do
    sleep 1
    tail -1 "$FWD_LOG"
    LAST_CPU="$(sed -n 's/^t=[0-9]* cpu=\([0-9.]*\)$/\1/p' "$CPU_LOG" 2>/dev/null | tail -1)"
    if [ -n "$LAST_CPU" ] && awk -v c="$LAST_CPU" -v t="$SPIN_THRESHOLD" 'BEGIN{exit !(c>t)}'; then
        SPIN_CPU="$LAST_CPU"
        echo ""
        echo "❌ 驱动宿主 CPU ${LAST_CPU}%（阈值 ${SPIN_THRESHOLD}%）—— 判定空转，立即中止"
        break
    fi
    if ! kill -0 "$FWD_PID" 2>/dev/null; then break; fi
done

if [ -n "$CPU_PID" ] && kill -0 "$CPU_PID" 2>/dev/null; then kill "$CPU_PID" 2>/dev/null; fi
CPU_PID=""

if [ -n "$SPIN_CPU" ]; then
    # 先抓调用栈再卸载：卸载会把宿主杀掉，栈就没了
    if [ -n "$HOST_PID" ]; then
        echo "--- 抓调用栈（前 40 行）---"
        sample "$HOST_PID" 2 -file "/tmp/machead-spin-${SPIN_CPU}.txt" >/dev/null 2>&1
        grep -m 40 -E "^\s+[0-9]+ " "/tmp/machead-spin-${SPIN_CPU}.txt" 2>/dev/null | head -20
        echo "完整栈：/tmp/machead-spin-${SPIN_CPU}.txt"
    fi
    echo ""
    echo "宿主 CPU 轨迹（每秒）："
    cat "$CPU_LOG"
    exit 1
fi

# 转发器自己会到点退出并打印汇总；这里等它把 SUMMARY 写完
wait "$FWD_PID" 2>/dev/null
FORWARD_RC=$?

cleanup_proc
TONE_PID=""

#--------------------------------------------------------------------------------------------------
# 4. 结果
#--------------------------------------------------------------------------------------------------
echo ""
echo "======== 4. 转发器汇总 ========"
sed -n '/--- 汇总 ---/,$p' "$FWD_LOG"

PULLED=0; UNDER=0; CALLS=0; PEAK=0
SUMMARY_LINE="$(grep -m1 '^SUMMARY' "$FWD_LOG" 2>/dev/null)"
if [ -n "$SUMMARY_LINE" ]; then
    PULLED="$(echo "$SUMMARY_LINE" | sed -n 's/.*pulled=\([0-9]*\).*/\1/p')"
    UNDER="$(echo "$SUMMARY_LINE"  | sed -n 's/.*under=\([0-9]*\).*/\1/p')"
    CALLS="$(echo "$SUMMARY_LINE"  | sed -n 's/.*calls=\([0-9]*\).*/\1/p')"
    PEAK="$(echo "$SUMMARY_LINE"   | sed -n 's/.*peak=\([0-9.]*\).*/\1/p')"
    SKIP="$(echo "$SUMMARY_LINE"   | sed -n 's/.*skip=\([0-9]*\).*/\1/p')"
fi
: "${PULLED:=0}"; : "${UNDER:=0}"; : "${CALLS:=0}"; : "${PEAK:=0}"; : "${SKIP:=0}"

FAIL_RC=0
REASON=""
if [ -z "$SUMMARY_LINE" ]; then
    FAIL_RC=1; REASON="转发器没打出汇总行（进程可能被信号打断）"
elif [ "${CALLS}" -eq 0 ]; then
    FAIL_RC=1; REASON="目标设备一次都没回调 —— 绑定失败或被独占"
elif [ "${PULLED}" -eq 0 ]; then
    FAIL_RC=1; REASON="一帧都没转发出去"
elif awk -v p="$PEAK" 'BEGIN{exit !(p < 0.005)}'; then
    FAIL_RC=1; REASON="转发出去的全程静音（峰值 ${PEAK}）——环里没有音频"
fi

echo ""
echo "======== 4.5 物理回录判定（空气里到底有没有声）========"
if [ "$PHYS_CHECK" -eq 1 ]; then
    if [ -n "$PHYS_PID" ] && kill -0 "$PHYS_PID" 2>/dev/null; then
        wait "$PHYS_PID" 2>/dev/null
    fi
    PHYS_PID=""

    b440="$(sed -n 's/.*440Hz=\([0-9.]*\).*/\1/p' "$PHYS_BASE_LOG" 2>/dev/null | tail -1)"
    b660="$(sed -n 's/.*660Hz=\([0-9.]*\).*/\1/p' "$PHYS_BASE_LOG" 2>/dev/null | tail -1)"
    p440="$(sed -n 's/.*440Hz=\([0-9.]*\).*/\1/p' "$PHYS_PLAY_LOG" 2>/dev/null | tail -1)"
    p660="$(sed -n 's/.*660Hz=\([0-9.]*\).*/\1/p' "$PHYS_PLAY_LOG" 2>/dev/null | tail -1)"

    if [ -z "$p440" ] || [ -z "$p660" ]; then
        echo "⚠️ 回录日志里没有频点数据，物理判定跳过"
        grep -E "样本是否全为 0|整体 RMS" "$PHYS_PLAY_LOG" 2>/dev/null | sed 's/^/  /'
        PHYS_CHECK=0
    elif grep -q "样本是否全为 0: 是" "$PHYS_PLAY_LOG" 2>/dev/null; then
        echo "❌ 录到的全是 0 —— 麦克风权限没给，不是没声音"
        echo "   去「系统设置 → 隐私与安全性 → 麦克风」给终端/WorkBuddy 授权后重跑"
        PHYS_RC=1
    else
        # 判定口径：基线有效时看倍数（≥10 倍），基线缺失/为 0 时退回绝对值（≥0.002）。
        # 绝不能拿 1e-9 当分母 —— 那会把任何噪声都算成「放大几亿倍」。
        if [ -n "${b440:-}" ] && awk -v a="${b440:-0}" 'BEGIN{exit !(a+0>0)}'; then
            r440="$(awk -v a="$b440" -v b="$p440" 'BEGIN{ printf "%.1f", b/a }')"
            m440="$(awk -v a="$b440" -v b="$p440" 'BEGIN{ exit !(b/a>=10) }' && echo 1 || echo 0)"
        else
            r440="$(awk -v b="$p440" 'BEGIN{ printf "%.1f", b/0.0001 }')"
            m440="$(awk -v b="$p440" 'BEGIN{ exit !(b+0>=0.002) }' && echo 1 || echo 0)"
        fi
        if [ -n "${b660:-}" ] && awk -v a="${b660:-0}" 'BEGIN{exit !(a+0>0)}'; then
            r660="$(awk -v a="$b660" -v b="$p660" 'BEGIN{ printf "%.1f", b/a }')"
            m660="$(awk -v a="$b660" -v b="$p660" 'BEGIN{ exit !(b/a>=10) }' && echo 1 || echo 0)"
        else
            r660="$(awk -v b="$p660" 'BEGIN{ printf "%.1f", b/0.0001 }')"
            m660="$(awk -v b="$p660" 'BEGIN{ exit !(b+0>=0.002) }' && echo 1 || echo 0)"
        fi

        printf "左声道 440Hz : 基线 %s → 转发中 %s  (%.1f 倍, %s)\n" \
               "${b440:-缺失}" "$p440" "$r440" "$([ "$m440" -eq 1 ] && echo 有声 || echo 未检出)"
        printf "右声道 660Hz : 基线 %s → 转发中 %s  (%.1f 倍, %s)\n" \
               "${b660:-缺失}" "$p660" "$r660" "$([ "$m660" -eq 1 ] && echo 有声 || echo 未检出)"

        if [ "$m440" -eq 1 ] && [ "$m660" -eq 1 ]; then
            echo "🎉 双音都听到了 —— 端到端成立：驱动 → 环 → 转发 → ${DEVICE_HINT} → 空气"
            PHYS_RC=0
        elif [ "$m440" -eq 1 ] || [ "$m660" -eq 1 ]; then
            echo "⚠️ 只有一路明显 —— 另一声道可能在环或转发里丢了，查 WAV 左右声道"
            PHYS_RC=1
        else
            echo "❌ 两个频点都没抬升 —— 帧送到了但空气里没声（音箱/LINE-OUT/静音）"
            PHYS_RC=1
        fi
    fi
else
    echo "（未启用，加 --phys 可在转发时同步回录）"
fi

echo ""
echo "======== 5. 判定 ========"
printf "回调次数   : %s\n" "$CALLS"
printf "转发帧数   : %s 帧 = %s 秒音频\n" "$PULLED" "$(awk -v n="$PULLED" 'BEGIN{printf "%.2f", n/48000}')"
printf "欠载补静音 : %s 帧\n" "$UNDER"
printf "积压丢弃   : %s 帧（非 0 = 环里堆过延迟，已自动压回 ~68ms）\n" "$SKIP"
printf "音频峰值   : %s（>0.005 说明真的把音频推过去了，不是补静音）\n" "$PEAK"

# 开了 --phys 就以物理回录为准：软件全绿但空气里没声，仍然是失败
if [ "$FAIL_RC" -eq 0 ] && [ "$PHYS_CHECK" -eq 1 ] && [ "$PHYS_RC" -ne 0 ]; then
    FAIL_RC=1
    REASON="软件链路正常，但物理回录没验到双音 —— 见 4.5 节"
fi

if [ "$FAIL_RC" -eq 0 ]; then
    echo ""
    echo "✅ P2 关卡通过 —— 音频已从虚拟设备经共享内存推进 ${DEVICE_HINT} 的 IO 缓冲"
    if [ "$PHYS_CHECK" -eq 1 ]; then
        echo ""
        echo "🎉 而且物理回录也听到了双音 —— 整条链路闭环，不再是「只能人耳」。"
        echo "   P3 可以放心做：launchd 托管 + 心跳健康后再切系统默认输出。"
    else
        echo ""
        echo "还差最后一件事（只能人耳）：刚才那 ${SECONDS_RUN} 秒里，DELL 应该响过"
        echo "  左声道 440Hz / 右声道 660Hz 的双音。听到了 = 整条链路成立。"
        echo "  想让脚本自己证明，重跑时加 --phys（会用麦克风回录并自动判定）。"
    fi
    echo ""
    echo "下一步（P3）：把虚拟设备设为系统默认输出，让所有 App 的声音都走这条路。"
    echo "  ⚠️ 切默认输出前必须保证转发器常驻（launchd 托管），否则会静音。"
else
    echo ""
    echo "❌ P2 关卡未通过：${REASON}"
    echo ""
    echo "--- 转发器完整日志 ---"
    cat "$FWD_LOG"
fi

echo ""
echo "驱动仍处于安装状态（虚拟设备会留在列表里，系统默认输出没变）。"
echo "清理：sudo ./driver/forward-test.sh --cleanup"
echo "看 CPU 归因：sudo ./driver/forward-test.sh --cpu"
exit "$FAIL_RC"
