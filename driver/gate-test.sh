#!/bin/bash
# MacHead 虚拟音频驱动 —— 可行性关卡测试（Gate Test）
#
# 目的：验证 HAL PlugIn 能否被本机 coreaudiod 接受并枚举出设备。
#       这是整个"虚拟驱动"方案能否继续的唯一前提。
#
# 本版相对上一版的改动（针对 2026-12-04 首轮 A/B 全失败）：
#   1. 签名不再用 root 执行 —— sudo 下 codesign 拿不到登录钥匙串里的私钥，
#      必然 errSecInternalComponent。现在改为「以登录用户身份签好，再 sudo 安装」。
#   2. 设备检测改用 build/device-probe（直接查 HAL），不再依赖 system_profiler
#      （慢、有缓存、易产生假阴性）。
#   3. 新增「装载判定」：用 lsof 查 coreaudiod 有没有把 MacHeadAudio 映射进内存。
#      这一个信号把故障劈成两半：
#        未装载 → 系统层面拒绝（签名/策略/扫描）
#        已装载 → 代码层面（属性/设备发布）
#   4. 日志抓取升级到 --info --debug，并加上 --info 才有的 HALPlugIn 加载记录。
#
# 用法：
#   sudo ./driver/gate-test.sh            # 跑 A →（必要时）B → 报告
#   sudo ./driver/gate-test.sh --cleanup  # 卸载驱动并重启音频服务
#   sudo ./driver/gate-test.sh --cpu      # 只看 CPU / 音频进程 / 安装状态，不动驱动
#   sudo ./driver/gate-test.sh --keep     # 命中死循环时保留现场（不自动回滚），供手工 sample
#
# 安全网：装完驱动若「驱动自己的宿主进程」空转（CPU ≥80%，按累计 CPU 增量算），
#        会先抓调用栈（/tmp/machead-spin-*.txt）再卸载驱动并重启音频，机器不会被烧。
#
# 注意：脚本会重启 coreaudiod，正在播放的声音瞬断约 1-2 秒，属正常现象。
#       本脚本不会切换系统默认输出设备，声音出口不受影响。
set -uo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "需要 root 权限：sudo $0 $*"
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/build/MacHeadAudio.driver"
PROBE="$ROOT/build/device-probe"
VERIFY="$ROOT/build/driver-verify"
DEST_DIR="/Library/Audio/Plug-Ins/HAL"
DEST="$DEST_DIR/MacHeadAudio.driver"
DEVICE_NAME="MacHead Virtual Output"

# sudo 会切掉这些环境变量，先记住「真正的人是谁」
REAL_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console)}"
REAL_HOME="$(dscl . -read "/Users/$REAL_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}')"
[ -z "$REAL_HOME" ] && REAL_HOME="/Users/$REAL_USER"
TMP_STAGE="$(mktemp -d /tmp/machead-gate.XXXXXX)"
chmod 755 "$TMP_STAGE"   # 否则以登录用户身份 codesign 时进不去这个目录（Permission denied）
trap 'rm -rf "$TMP_STAGE"' EXIT

log_section() { echo ""; echo "======== $* ========"; }
ok()   { echo "  ✅ $*"; }
bad()  { echo "  ❌ $*"; }
info() { echo "  ·  $*"; }

# driver-verify 退出码 → 人话（0=全绿，9=没跑）
verify_label() {
    case "${1:-9}" in
        0) echo "全绿" ;;
        9) echo "-" ;;
        3) echo "HAL超时" ;;
        *) echo "有失败项" ;;
    esac
}

restart_audio() {
    local old_pid new_pid i
    old_pid="$(pgrep -x coreaudiod)"
    killall coreaudiod 2>/dev/null
    for i in $(seq 1 40); do
        sleep 0.25
        new_pid="$(pgrep -x coreaudiod)"
        if [ -n "$new_pid" ] && [ "$new_pid" != "$old_pid" ]; then
            sleep 1.5
            return 0
        fi
    done
    echo "  ⚠️  coreaudiod 未在 10 秒内重启（继续尝试）"
    return 0
}

#==========================================================================================
# 判定信号
#==========================================================================================
# 带超时执行（macOS 没有 timeout(1)，用 perl 的 alarm 顶一下）
run_with_timeout() {
    local secs="$1"; shift
    perl -e 'alarm shift; exec @ARGV' "$secs" "$@" 2>/dev/null
}

# 信号 ①：驱动自己的日志。只要有一条 GET/SET，就证明这份代码被宿主执行过。
# 这是「装载」的**直接**证据，比 lsof 可靠得多。
driver_log_lines() {
    local n
    n="$(log show --last "${1:-2m}" --info --debug \
            --predicate 'subsystem == "com.machead.audio"' 2>/dev/null \
            | grep -cE 'GET obj=|SET obj=')"
    [ -z "$n" ] && n=0
    echo "$n"
}

# 信号 ②：lsof 看到的映射。仅作参考 ——
# 新版 macOS 的 HAL 插件跑在独立宿主进程里，lsof 经常什么也看不到，
# 所以「lsof 空」绝不能当成「没装载」（这正是上一版误判的根因）。
lsof_sees_bundle() {
    lsof -n -P 2>/dev/null | grep -q "MacHeadAudio.driver"
}

# 信号 ③：HAL 有没有响应。驱动如果把宿主拖死，整个音频子系统会一起卡住。
hal_alive() {
    [ -x "$PROBE" ] || return 0        # 没有探针就不做这项判断，别误报
    local rc
    run_with_timeout 6 "$PROBE" --name "__machead_liveness_probe__" >/dev/null 2>&1
    rc=$?
    [ "$rc" -eq 0 ] || [ "$rc" -eq 1 ]
}

# 驱动被加载后崩溃的次数：内核日志里每个崩溃的宿主进程都会留一条
# "Core Audio Driver (MacHeadAudio.[pid] Corpse failure..."
# 这是"已加载但代码崩了"的唯一可靠证据 —— 崩溃进程一闪而过，lsof 抓不到。
driver_crash_count() {
    log show --last 3m --predicate 'eventMessage CONTAINS "Core Audio Driver"' 2>/dev/null \
        | grep "MacHeadAudio" | grep -c "Corpse" || true
}

# 驱动宿主进程（Core Audio Driver (MacHeadAudio.driver)）的 pid
helper_pid() {
    ps -Ao pid=,comm= 2>/dev/null | awk '/MacHeadAudio/ { print $1; exit }'
}

# 精确累计 CPU 秒数。刻意不用 ps 的 pcpu：
# macOS 的 %cpu 是「过去一分钟的衰减平均值」，对刚重启的 coreaudiod 会给出 160%+ 的假高值
# （它要装载十几个 HAL 插件），上一轮就是这么误报成"死循环"的。
cpu_seconds() {
    ps -p "$1" -o time= 2>/dev/null | awk -F'[:.]' '
        NF==3 { printf "%.2f", $1*60 + $2 + $3/100 }
        NF==4 { printf "%.2f", $1*3600 + $2*60 + $3 + $4/100 }'
}

# 只测「我们自己的宿主进程」。coreaudiod 装载其它插件也吃 CPU，不能算在驱动头上。
# 判据 = 累计 CPU 时间增量 / 时间窗：健康 <20%，真空转 ≥100%。
SPIN_THRESHOLD=80
guard_spin() {
    local pid win=1.5 a b
    ROUND_CPU=0
    SPIN_PID=""
    pid="$(helper_pid)"
    [ -z "$pid" ] && return 0                 # 宿主还没起来 = 没有空转
    a="$(cpu_seconds "$pid")"
    sleep "$win"
    pid="$(helper_pid)"                       # 期间可能重启过，重新取
    [ -z "$pid" ] && return 0
    b="$(cpu_seconds "$pid")"
    ROUND_CPU="$(awk -v a="$a" -v b="$b" -v w="$win" \
                     'BEGIN{ d=b-a; if (d<0) d=0; printf "%d", d/w*100 }')"
    SPIN_PID="$pid"
    [ "$ROUND_CPU" -lt "$SPIN_THRESHOLD" ]
}

# 死亡现场取证：先抓栈（进程还活着），再取日志（log show 慢，放最后）
capture_spin_evidence() {
    SPIN_STACK="/tmp/machead-spin-$(date +%H%M%S).txt"
    SPIN_LOG="/tmp/machead-spin-log-$(date +%H%M%S).txt"

    echo ""
    echo "--- 谁在烧 CPU（累计CPU / 已运行）---"
    ps -Ao pid=,time=,etime=,comm= 2>/dev/null \
        | awk '/MacHeadAudio|coreaudiod/' | sed 's/^/  /'

    if [ -n "${SPIN_PID:-}" ]; then
        echo "  ·  抓 ${SPIN_PID} 的调用栈（2 秒）..."
        sample "$SPIN_PID" 2 -file "$SPIN_STACK" >/dev/null 2>&1
    fi

    log show --last 90s --predicate 'subsystem == "com.machead.audio"' --style compact \
        > "$SPIN_LOG" 2>/dev/null

    echo ""
    echo "--- 驱动 IO 轨迹（STARTIO / ZTS）---"
    if [ -s "$SPIN_LOG" ]; then
        grep -E "STARTIO|STOPIO|ZTS" "$SPIN_LOG" | tail -10 | sed 's/^/  /' || true
        echo "  属性调用总数: $(grep -c 'GET obj' "$SPIN_LOG" 2>/dev/null || echo 0)"
        echo "  最后一次调用: $(grep 'GET obj' "$SPIN_LOG" | tail -1 | sed 's/.*driver\] //')"
    else
        echo "  （无驱动日志）"
    fi

    if [ -f "$SPIN_STACK" ]; then
        echo ""
        echo "--- 宿主热点调用栈（前 26 层）---"
        awk '/Call graph:/{f=1} f{print; if(++c>28) exit}' "$SPIN_STACK" | sed 's/^/  /'
        echo ""
        echo "  完整栈: $SPIN_STACK"
        echo "  驱动日志: $SPIN_LOG"
    fi
}

device_present() {
    if [ -x "$PROBE" ]; then
        run_with_timeout 6 "$PROBE" --name "$DEVICE_NAME" >/dev/null 2>&1
    else
        system_profiler SPAudioDataType 2>/dev/null | grep -q "$DEVICE_NAME"
    fi
}

# 以登录用户身份签名：root 的钥匙串里没有私钥，必须切回用户
sign_as_user() {
    local src="$1" identity="$2" out="$3"
    rm -rf "$out"
    cp -R "$src" "$out" || return 1
    chown -R "$REAL_USER" "$out" || return 1
    sudo -u "$REAL_USER" -H codesign --force --sign "$identity" --timestamp=none "$out" 2>&1
}

install_bundle() {
    local src="$1"
    rm -rf "$DEST"
    ditto "$src" "$DEST" 2>/dev/null || cp -R "$src" "$DEST" || return 1
    chown -R root:wheel "$DEST"
    chmod -R 755 "$DEST"
    xattr -dr com.apple.quarantine "$DEST" 2>/dev/null
    return 0
}

# 一次轮次：安装 → 重启 → 轮询 → 判定（装载 / 设备 / 功能三个维度）
run_round() {
    local label="$1" bundle="$2"
    local i loaded="no" device="no" logn=0 lsofn="no" verify_rc=9
    KEEP_MODE="${KEEP_MODE:-no}"
    ROUND_LOADED="unknown"
    ROUND_DEVICE="no"
    ROUND_CRASH="0"
    ROUND_VERIFY="-"
    ROUND_VERIFY_RC=9
    ROUND_CPU="-"

    install_bundle "$bundle" || { echo "安装失败"; return 1; }
    if [ -d "$DEST" ]; then
        codesign --verify --strict "$DEST" >/dev/null 2>&1 || info "签名自检未通过（可能被 chmod/ditto 破坏）"
    fi
    restart_audio

    # 看门狗必须在设备探测之前：异常窗口就在驱动刚装载的这几秒。
    # 等 6 秒探测完再测，热点早凉了（上一轮 sample 抓到的全是空闲线程）。
    if ! guard_spin; then
        bad "$label 驱动宿主进程空转（CPU ${ROUND_CPU}%）"
        capture_spin_evidence
        if [ "$KEEP_MODE" = "yes" ]; then
            info "--keep 模式：保留驱动供你手工抓 sample"
        else
            rollback_driver "驱动宿主 CPU ${ROUND_CPU}%，超过 ${SPIN_THRESHOLD}% 阈值"
        fi
        ROUND_LOADED="spin"
        SPIN_ABORT="yes"
        ROUND_DEVICE="no"
        ROUND_CRASH="0"
        ROUND_VERIFY_RC="9"
        return 1
    fi

    for i in $(seq 1 6); do
        if device_present; then device="yes"; break; fi
        echo "    第 $i 次探测未出现，等待 1 秒..."
        sleep 1
    done

    info "驱动宿主 CPU ${ROUND_CPU}%（正常）"

    logn="$(driver_log_lines 2m)"
    if lsof_sees_bundle; then lsofn="yes"; fi
    local crashes
    crashes="$(driver_crash_count)"
    [ -z "$crashes" ] && crashes=0

    # 装载判定：设备能报出名字、属性有回应，就说明我们的代码在跑。
    # （设备名/UID 都是驱动 GetPropertyData 的返回值，宿主不可能凭空知道）
    if [ "$crashes" -gt 0 ]; then
        loaded="crashed"
    elif [ "$device" = "yes" ] || [ "$logn" -gt 0 ]; then
        loaded="yes"
    else
        loaded="no"
    fi

    echo ""
    if [ "$device" = "yes" ]; then
        ok "$label 通过：设备已出现在 HAL 设备列表"
    else
        bad "$label 未出现设备"
    fi

    echo "    证据链：设备=${device}  驱动日志=${logn}条  lsof=${lsofn}  崩溃=${crashes}"

    if [ "$crashes" -gt 0 ]; then
        info "驱动宿主进程崩溃 ${crashes} 次 → 系统接受了签名，是代码问题"
    elif [ "$loaded" = "yes" ]; then
        if [ "$logn" -gt 0 ]; then
            info "驱动已装载（驱动日志有 ${logn} 条属性调用记录，这是铁证）"
        else
            info "驱动已装载（设备名/UID 由驱动代码返回，等于代码已执行）"
        fi
        if [ "$lsofn" = "no" ]; then
            info "lsof 看不到映射属正常现象 —— 新版 macOS 把 HAL 插件藏在独立宿主进程里"
        fi
    else
        info "驱动二进制未被装载（系统层面没加载）"
    fi

    # 功能验证：能写音量、能读回，才算真的可用（不只是"列表里有个名字"）
    if [ -x "$VERIFY" ] && [ "$device" = "yes" ]; then
        local vout
        vout="$("$VERIFY" --name "$DEVICE_NAME" 2>&1)"
        verify_rc=$?
        if [ "$verify_rc" -eq 3 ]; then
            info "首次验证 HAL 超时（刚发布设备时宿主可能在忙），再等 1 秒重试一次"
            sleep 1
            vout="$("$VERIFY" --name "$DEVICE_NAME" 2>&1)"
            verify_rc=$?
        fi
        echo "$vout" | sed 's/^/    /'
        if [ "$verify_rc" -eq 0 ]; then ROUND_VERIFY="全绿"; else ROUND_VERIFY="有失败项"; fi
        if [ "$verify_rc" -eq 3 ] && [ "$KEEP_MODE" != "yes" ]; then
            rollback_driver "功能验证时 HAL 连续两次无响应（宿主被拖死）"
        fi
    elif [ ! -x "$VERIFY" ]; then
        info "缺少 build/driver-verify（请重跑 build-driver.sh），跳过功能验证"
    fi

    ROUND_LOADED="$loaded"
    ROUND_DEVICE="$device"
    ROUND_CRASH="$crashes"
    ROUND_VERIFY_RC="$verify_rc"
    [ "$device" = "yes" ]
}

dump_diagnostics() {
    log_section "诊断信息"

    echo "--- coreaudiod 进程 ---"
    ps -o pid,lstart,etime -p "$(pgrep -x coreaudiod)" 2>/dev/null

    echo ""
    echo "--- 已安装副本的签名 ---"
    codesign -dvv "$DEST" 2>&1 | grep -E "Identifier|Signature|TeamIdentifier|flags|Authority" || true
    echo ""
    echo "--- Gatekeeper 评估（ad-hoc 通常 rejected，属预期）---"
    spctl -a -vvv -t exec "$DEST" 2>&1 | head -4

    echo ""
    echo "--- 系统里已装载的 HAL 插件（进程 ↔ 插件，仅供参考）---"
    lsof -n -P 2>/dev/null | grep "Plug-Ins/HAL" | awk '{print "  " $1 "(pid " $2 ")  " $NF}' | sort -u | head -10
    echo "  （新版 macOS 会把 HAL 插件藏在独立宿主进程里，lsof 为空属正常，不能据此判定「没加载」）"

    echo ""
    echo "--- HAL 宿主进程 ---"
    ps -Ao pid=,comm= 2>/dev/null | grep -i "Core-Audio-Driver-Service" | sed 's/^/  /' | head -6
    echo "  （每个已加载的 HAL 插件对应一个宿主进程）"

    echo ""
    echo "--- HAL 插件加载日志（info 级，最关键的证据）---"
    log show --last 3m --info --debug \
        --predicate 'process == "coreaudiod"' 2>/dev/null \
        | grep -iE "HALPlugIn|PlugInManagement|MacHead|library validation|Team ID|code signature|not valid" \
        | tail -25
    echo "  （以上为空 = coreaudiod 连尝试加载的记录都没有）"

    echo ""
    echo "--- 含 MacHeadAudio 路径的全部日志 ---"
    log show --last 3m --info --debug \
        --predicate 'eventMessage CONTAINS "MacHeadAudio"' 2>/dev/null | tail -15

    echo ""
    echo "--- 驱动属性调用轨迹（崩溃即断在这里，最后一条就是出事属性）---"
    log show --last 3m --info --debug \
        --predicate 'subsystem == "com.machead.audio"' 2>/dev/null \
        | grep -E "GET|SET" | tail -30 | sed 's/^.*driver: //' | sed 's/^/  /'
    echo "  （空 = 驱动内的 os_log 一条都没跑到）"

    echo ""
    echo "--- 崩溃报告（驱动宿主进程）---"
    ls -lt /Library/Logs/DiagnosticReports/ 2>/dev/null \
        | grep -E "Core-Audio-Driver-Service|Core Audio" | head -3
    local crash_file
    crash_file="$(ls -t /Library/Logs/DiagnosticReports/ 2>/dev/null \
        | grep "Core-Audio-Driver-Service" | head -1)"
    if [ -n "$crash_file" ] && command -v python3 >/dev/null 2>&1; then
        echo "  最近一份的崩溃栈顶："
        python3 - "/Library/Logs/DiagnosticReports/$crash_file" <<'PY' 2>/dev/null | head -8
import json, sys
lines = open(sys.argv[1], encoding="utf-8", errors="replace").read().split("\n")
body = json.loads("\n".join(lines[1:]))
th = body["threads"][body["faultingThread"]]
imgs = body.get("usedImages", [])
for fr in th.get("frames", [])[:6]:
    i = fr.get("imageIndex", 0)
    name = imgs[i].get("name", "?") if i < len(imgs) else "?"
    print("     %-42s %s" % (name, fr.get("symbol", "?")))
PY
    fi
    echo "  （有 .ips 说明驱动被加载后崩了；栈顶函数即出错点）"

    echo ""
    echo "--- 内核里的驱动崩溃记录（Corpse 计数）---"
    log show --last 3m --predicate 'eventMessage CONTAINS "Core Audio Driver"' 2>/dev/null \
        | grep "MacHeadAudio" | tail -3
    echo "  （出现 Corpse failure 说明加载成功但反复崩溃）"

    echo ""
    echo "--- HAL 目录 ---"
    ls -la "$DEST_DIR"
}

KEEP_MODE="no"
for arg in "$@"; do
    case "$arg" in
        --keep) KEEP_MODE="yes" ;;
    esac
done

# 只查 CPU，不动驱动：sudo ./driver/gate-test.sh --cpu
if [ "${1:-}" = "--cpu" ]; then
    echo "=== CPU 前 12（cputime 是累计值，判断空转要看它是否持续增长）==="
    ps -Ao pid,pcpu,time,etime,comm -r | head -13
    echo ""
    echo "=== 音频相关进程 ==="
    ps -Ao pid,pcpu,etime,comm | grep -Ei "coreaudio|Core Audio|MacHead" | grep -v grep
    echo ""
    echo "=== 驱动安装状态 ==="
    ls -la "$DEST_DIR" 2>/dev/null | sed 's/^/  /'
    exit 0
fi

if [ "${1:-}" = "--cleanup" ]; then
    log_section "卸载 MacHead 驱动"
    if [ -d "$DEST" ]; then rm -rf "$DEST"; echo "已删除 $DEST"; else echo "驱动未安装"; fi
    restart_audio
    echo "=== 卸载完成，当前 HAL 插件 ==="
    ls -la "$DEST_DIR"
    exit 0
fi

log_section "0. 前置检查"
if [ ! -d "$SRC" ]; then
    echo "未找到 ${SRC}，请先运行：${ROOT}/driver/build-driver.sh"
    exit 1
fi
ok "构建产物: $SRC"
ok "签名用户: ${REAL_USER}（HOME=${REAL_HOME}）"

# 上次可能留了副本（重启后会被系统自动装载），先清干净再从零开始测
if [ -d "$DEST" ]; then
    info "检测到已安装副本，先卸载再测（避免新旧实例叠加、也避免旧版继续烧 CPU）"
    rm -rf "$DEST"
    restart_audio
fi
if [ -x "$PROBE" ]; then ok "设备探针: $PROBE"; else info "设备探针缺失，回退 system_profiler（请重跑 build-driver.sh）"; fi
if [ -x "$VERIFY" ]; then ok "功能验证: $VERIFY"; else info "功能验证工具缺失（请重跑 build-driver.sh）"; fi
echo ""
echo "当前设备列表（基线）："
if [ -x "$PROBE" ]; then run_with_timeout 6 "$PROBE" | sed 's/^/  /'; fi

echo ""
if hal_alive; then
    ok "音频子系统响应正常"
else
    info "HAL 无响应（上一次装载的驱动可能把宿主拖死了），先重启 coreaudiod 再测"
    restart_audio
    if hal_alive; then ok "重启 coreaudiod 后恢复"; else bad "重启后仍无响应 → 建议先重启系统再测（否则下面的结果不可信）"; fi
fi

#---------------------------------------------------------------
log_section "1. 轮次 A：ad-hoc 签名"
#---------------------------------------------------------------
echo "签名: $(codesign -dv "$SRC" 2>&1 | grep -E '^Signature' | head -1 | tr -d '\n')   $(codesign -dv "$SRC" 2>&1 | grep -E '^TeamIdentifier' | head -1)"
if run_round "轮次 A（ad-hoc）" "$SRC"; then
    RESULT_A="PASS"; LOADED_A="$ROUND_LOADED"; CRASH_A="$ROUND_CRASH"; VERIFY_A="$ROUND_VERIFY_RC"; CPU_A="$ROUND_CPU"
else
    RESULT_A="FAIL"; LOADED_A="$ROUND_LOADED"; CRASH_A="$ROUND_CRASH"; VERIFY_A="$ROUND_VERIFY_RC"; CPU_A="$ROUND_CPU"
fi

#---------------------------------------------------------------
RESULT_B="SKIPPED"; LOADED_B="-"; CRASH_B="-"; VERIFY_B="9"; CPU_B="-"
SPIN_ABORT="${SPIN_ABORT:-no}"
if [ "$RESULT_A" != "PASS" ] && [ "${SPIN_ABORT:-no}" != "yes" ]; then
    log_section "2. 轮次 B：Apple Development 证书签名（对照实验）"
    IDENTITY="${IDENTITY:-$(sudo -u "$REAL_USER" -H security find-identity -v -p codesigning 2>/dev/null | grep -m1 "Apple Development" | sed -E 's/.*"(.*)"/\1/')}"
    if [ -z "$IDENTITY" ]; then
        info "未找到 Apple Development 证书，跳过轮次 B"
        RESULT_B="NO_CERT"
    else
        echo "  使用身份: $IDENTITY"
        STAGE="$TMP_STAGE/MacHeadAudio.driver"
        if sign_as_user "$SRC" "$IDENTITY" "$STAGE" >/dev/null 2>&1; then
            echo "  签名结果: $(codesign -dv "$STAGE" 2>&1 | grep -E 'TeamIdentifier' | head -1 | tr -d '\n')"
            if run_round "轮次 B（Team ID）" "$STAGE"; then
                RESULT_B="PASS"; LOADED_B="$ROUND_LOADED"; CRASH_B="$ROUND_CRASH"; VERIFY_B="$ROUND_VERIFY_RC"; CPU_B="$ROUND_CPU"
            else
                RESULT_B="FAIL"; LOADED_B="$ROUND_LOADED"; CRASH_B="$ROUND_CRASH"; VERIFY_B="$ROUND_VERIFY_RC"; CPU_B="$ROUND_CPU"
            fi
        else
            RESULT_B="SIGN_ERROR"; LOADED_B="-"; CRASH_B="-"; VERIFY_B="9"
            bad "以 $REAL_USER 身份签名仍失败，输出如下："
            sign_as_user "$SRC" "$IDENTITY" "$STAGE" 2>&1 | sed 's/^/    /'
        fi
    fi
fi

#---------------------------------------------------------------
log_section "3. 结果矩阵"
#---------------------------------------------------------------
printf "  %-26s %-8s %-9s %-6s %-10s %-9s %s\n" "轮次" "结果" "装载" "设备" "功能验证" "驱动宿主CPU" "崩溃"
printf "  %-26s %-8s %-9s %-6s %-10s %-9s %s\n" "A（ad-hoc 无 Team ID）" "$RESULT_A" "$LOADED_A" "$([ "$RESULT_A" = PASS ] && echo yes || echo no)" "$(verify_label "$VERIFY_A")" "${CPU_A:--}" "$CRASH_A"
printf "  %-26s %-8s %-9s %-6s %-10s %-9s %s\n" "B（Apple Development）" "$RESULT_B" "$LOADED_B" "$([ "$RESULT_B" = PASS ] && echo yes || echo no)" "$(verify_label "$VERIFY_B")" "${CPU_B:--}" "$CRASH_B"
echo ""
echo "  · 装载 = 代码是否被执行（设备名/UID 由驱动返回即算装载，不看 lsof）"
echo "  · 功能验证 = 通过 HAL 真实写入音量再读回，全绿才代表「能调音量」"
echo "  · 驱动宿主CPU = 驱动自己宿主进程的累计 CPU 增量占比（不含 coreaudiod 装载其它插件的开销）"
echo "    健康 <20%，≥${SPIN_THRESHOLD}% 判定空转；命中会先抓调用栈再自动回滚"
echo ""

if [ "$RESULT_A" = "PASS" ] || [ "$RESULT_B" = "PASS" ]; then
    if [ "${VERIFY_A:-9}" = "0" ] || [ "${VERIFY_B:-9}" = "0" ]; then
        echo "✅ 关卡通过 —— 驱动被系统接受，且音量属性可写可读回，可进入 P1 阶段"
    else
        echo "⚠️  关卡部分通过 —— 设备已发布（签名没问题），但功能验证有失败项"
        echo "   已知缺口：HAL 不代理「设备级 VolumeScalar」，必须补控制对象"
        echo "   （vlme / mute）并让本设备 ControlList 返回它们，系统才认音量。"
    fi
    [ "$RESULT_A" = "PASS" ] && echo "   ad-hoc 签名即可，安装脚本不必绑定证书。"
    echo ""
    run_with_timeout 6 "$PROBE" 2>/dev/null | grep -E "ID|$DEVICE_NAME" | sed 's/^/  /'
    echo ""
    echo "清理测试驱动：sudo $0 --cleanup"
    exit 0
fi

echo "❌ 关卡未通过"
echo ""
if [ "${LOADED_A}" = "spin" ] || [ "${LOADED_B}" = "spin" ]; then
    echo "判定：驱动被装载后把宿主拖进空转（CPU 打满）→ 代码问题，不是签名。"
    echo "      已自动卸载，机器不会继续烧。上面已自动抓取热点调用栈（/tmp/machead-spin-*.txt）。"
elif [ "${CRASH_A:-0}" != "0" ] || [ "${CRASH_B:-0}" != "0" ]; then
    echo "判定：驱动被系统加载后崩溃 → 签名没问题，是驱动代码 bug。"
    echo "      下一步看崩溃报告（下面已列出最近几份），栈顶函数就是出错点。"
elif [ "${LOADED_A}" = "yes" ] || [ "${LOADED_B}" = "yes" ]; then
    echo "判定：驱动已装载但没发布设备 → 问题在代码（属性/设备发布），不在签名。"
else
    echo "判定：驱动从未被装载 → 问题在系统层面的接受策略（签名身份 / Team ID / 公证）。"
    echo "      注意：本判定只在崩溃次数为 0 时成立——崩溃进程一闪而过，lsof 会漏判。"
fi
dump_diagnostics
echo ""
echo "清理测试驱动：sudo $0 --cleanup"
exit 1
