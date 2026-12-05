#!/bin/bash
# 构建 MacHead 虚拟音频驱动（HAL PlugIn bundle）
#
# 用法：./driver/build-driver.sh
# 产物：build/MacHeadAudio.driver
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/MacHeadAudio.driver"
BIN="$OUT/Contents/MacOS/MacHeadAudio"

echo "=== 构建 MacHead 虚拟音频驱动 ==="

# --- 闸门：脚本里的中文标点会吃掉变量名 ---
# macOS 自带的是 bash 3.2，它按**字节**解析变量名。变量后面直接跟全角括号时，
# 括号的首字节会被吃进变量名，于是 set -u 下报 "VAR?: unbound variable"，
# 而且报错信息还看不出所以然（已经被咬过两次）。规则：变量后紧跟中文一律用花括号形式。
echo "--- 校验脚本变量引用 ---"
lint_fail=0
for f in "$ROOT"/driver/*.sh; do
    hits="$(perl -ne 'print "$.: $_" if /\$[A-Za-z_][A-Za-z0-9_]*(?=[^\x00-\x7f])/' "$f")"
    if [ -n "$hits" ]; then
        echo "❌ $(basename "$f") 里变量后面直接跟了非 ASCII 字符（bash 3.2 会吃掉变量名）："
        echo "$hits" | sed 's/^/   /'
        lint_fail=1
    fi
done
if [ "$lint_fail" -ne 0 ]; then
    echo "   改法：把 \$VAR 写成 \${VAR} 后重跑。"
    exit 1
fi
echo "✅ 脚本变量引用检查通过"

rm -rf "$OUT"
mkdir -p "$OUT/Contents/MacOS"

echo "--- 编译 (arm64 + x86_64) ---"
# -Wno-unused-parameter：vtable 里的函数签名由 ABI 固定，用不到的入参不能删，
# 关掉这条噪音，避免真正的错误被 57 条告警淹没。
clang -bundle \
      -o "$BIN" \
      "$ROOT/driver/MacHeadAudioDriver.c" \
      -arch arm64 -arch x86_64 \
      -mmacosx-version-min=11.0 \
      -O2 -Wall -Wextra -Wno-unused-parameter \
      -framework CoreAudio \
      -framework CoreFoundation

echo "--- 拷贝 Info.plist ---"
cp "$ROOT/driver/Info.plist" "$OUT/Contents/Info.plist"

echo "--- 校验 plist ---"
plutil -lint "$OUT/Contents/Info.plist"

echo "--- Ad-hoc 签名 ---"
codesign --force --sign - --timestamp=none "$OUT"

echo "--- 签名结果 ---"
codesign -dv "$OUT" 2>&1 | grep -E "Identifier|Format|Signature|CDHash" || true

echo "--- 导出符号检查 (Create) ---"
nm -gU "$BIN" 2>/dev/null | grep -i " _Create$" || echo "警告：未找到 Create 导出符号"

echo "--- 构建设备探针 build/device-probe ---"
clang -o "$ROOT/build/device-probe" "$ROOT/driver/device-probe.c" \
      -framework CoreAudio -framework CoreFoundation -Wall -O2

echo "--- 构建 bundle 注册探针 build/bundle-probe ---"
clang -o "$ROOT/build/bundle-probe" "$ROOT/driver/bundle-probe.c" \
      -framework CoreAudio -framework CoreFoundation -Wall -O2

echo "--- 构建功能验证工具 build/driver-verify ---"
# 通过 HAL 真写一次音量再读回：这是「驱动装了、还能调音量」的唯一硬证据
clang -o "$ROOT/build/driver-verify" "$ROOT/driver/driver-verify.c" \
      -framework CoreAudio -framework CoreFoundation -Wall -Wextra -O2

echo "--- 构建环逻辑自测 build/ring-selftest ---"
# 纯内存自测：不装驱动、不要 sudo，验证 SPSC 环的跨界读写/满丢弃/部分读
clang -o "$ROOT/build/ring-selftest" "$ROOT/driver/ring-selftest.c" -Wall -Wextra -O2
"$ROOT/build/ring-selftest" | tail -2

echo "--- 构建环读取工具 build/ring-reader ---"
clang -o "$ROOT/build/ring-reader" "$ROOT/driver/ring-reader.c" \
      -framework CoreAudio -framework CoreFoundation -Wall -Wextra -O2

echo "--- 构建测试音源 build/tone-source ---"
# AUHAL 定向播放：只影响 MacHead 虚拟设备，绝不改动系统默认输出
clang -o "$ROOT/build/tone-source" "$ROOT/driver/tone-source.c" \
      -framework CoreAudio -framework AudioToolbox -framework CoreFoundation -Wall -Wextra -O2

echo "--- 构建模拟写端 build/ring-feeder（调试用）---"
# 不装驱动也能往环里灌正弦，用来端到端验证 ring-reader 自己是否靠谱
clang -o "$ROOT/build/ring-feeder" "$ROOT/driver/ring-feeder.c" -Wall -Wextra -O2

echo "--- 构建转发器 build/machead-forward（P2）---"
# 把环里的音频推到真实物理设备（DELL）。--ring-only 模式可完全离线自测读环逻辑
clang -o "$ROOT/build/machead-forward" "$ROOT/driver/machead-forward.c" \
      -framework CoreAudio -framework AudioToolbox -framework CoreFoundation -Wall -Wextra -O2

echo "--- 构建音量工具 build/machead-volume ---"
# 为什么要它：新装虚拟设备的音量可能被系统恢复成极低值（实测 0.0278 ≈ -31 dB），
# 此时链路全通、日志全绿，但人耳听不到，极易误判成驱动没工作。
clang -o "$ROOT/build/machead-volume" "$ROOT/driver/machead-volume.c" \
      -framework CoreAudio -framework CoreFoundation -Wall -Wextra -O2

echo "--- 构建静音读值探针 build/mute-probe ---"
# 为什么需要它：静音时 VolumeScalar 读成 0、Decibels 读成真实值，这个不对称会不会被
# 客户端「读-改-写」回来，只能从客户端侧观察。它既能读三条路径，也能故意模拟
# 一个回声客户端（--echo-back），用来证明驱动的探针计数器真的有效。
clang -o "$ROOT/build/mute-probe" "$ROOT/driver/mute-probe.c" \
      -framework CoreAudio -framework CoreFoundation -Wall -Wextra -O2

echo "--- 构建物理回录探针 build/phys-probe ---"
# 为什么需要：CoreAudio 只能证明「帧被设备 IO 线程取走」，证明不了「空气里有声」。
# 中间还隔着 DP 音频解码、显示器 line-out、外接音箱电源与旋钮。
# 唯一能跨过这段的客观手段就是本机麦克风回录 + 频率分析。
clang -o "$ROOT/build/phys-probe" "$ROOT/driver/phys-probe.c" \
      -framework CoreAudio -framework AudioUnit -framework CoreFoundation -framework AudioToolbox \
      -Wall -Wextra -Wno-unused-parameter -O2

echo "--- 构建 CPU 归因工具 build/pid-cpu build/proc-cpu build/sys-cpu ---"
# 为什么要自建：macOS 的 ps %cpu 是一分钟衰减平均值（会给出 130%+ 的假高值），
# 而音频宿主是 root 进程，普通用户读不到它的 rusage。这三个工具用 libproc 精确测量。
clang -o "$ROOT/build/pid-cpu"  "$ROOT/driver/pid-cpu.c"  -Wall -Wextra -O2
clang -o "$ROOT/build/proc-cpu" "$ROOT/driver/proc-cpu.c" -Wall -Wextra -O2
clang -o "$ROOT/build/sys-cpu"  "$ROOT/driver/sys-cpu.c"  -Wall -Wextra -O2

echo "--- 构建 IO 诊断读取工具 build/iodiag-read ---"
# 一条命令输出：HAL 十种 IO 操作计数 + 失真三计数（clip / contend / overrun）+ 环水位。
clang -o "$ROOT/build/iodiag-read" "$ROOT/driver/iodiag-read.c" -Wall -Wextra -O2

echo "--- 构建并运行冒烟测试 build/driver-smoke ---"
# 不需要 sudo：在本进程里 dlopen，按宿主调用顺序走一遍 vtable
# -Wno-nonnull：Initialize/CreateDevice 故意传 NULL（模拟没有 host 的极简场景）
clang -o "$ROOT/build/driver-smoke" "$ROOT/driver/driver-smoke.c" \
      -framework CoreAudio -framework CoreFoundation -Wall -Wno-unused-parameter -Wno-nonnull -O2
"$ROOT/build/driver-smoke" "$OUT" | tail -3
echo "--- 校验 bundle 注册（coreaudiod 同路径）---"
"$ROOT/build/bundle-probe" "$OUT"

echo "--- 当前 HAL 设备 ---"
# 限时 8 秒：万一 HAL 宿主被上一版驱动拖死，别让整个构建卡在这里
perl -e 'alarm 8; exec @ARGV' "$ROOT/build/device-probe" 2>/dev/null \
    || echo "（设备枚举超时或无响应，可能 HAL 需要重启：sudo killall coreaudiod）"

echo "=== 构建完成: $OUT ==="
