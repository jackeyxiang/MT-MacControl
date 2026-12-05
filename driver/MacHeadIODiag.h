/*
 * MacHeadIODiag.h
 * 驱动 <-> 诊断工具：记录 HAL 到底询问/调用了哪些 IO 操作。
 *
 * 目的：定位「WriteMix 未被调用」这类 HAL 行为问题。不改现有 ring 布局，
 *       用独立文件映射，零副作用；转发器和现有工具完全不受影响。
 *
 * 每个操作类型 4 个计数：
 *   willAsked  —— WillDoIOOperation 被询问该操作的次数（HAL 在 StartIO 阶段问）
 *   willTrue   —— 其中我们返回 outWillDo=true 的次数
 *   beginCalled—— BeginIOOperation 收到该操作的次数
 *   doCalled   —— DoIOOperation 实际收到该操作的次数（IO 实时线程，原子递增）
 *
 * v2 追加（2026-12-05）：把三个"只加不读"的死计数暴露出来，让「破音」可量化。
 *   clipSamples    —— 被 ±1.0 硬限幅削平的样本数。非 0 说明混音超过 0 dBFS，
 *                     硬削波本身就是谐波失真（听感即"毛刺/破音"）。
 *   contendedCycles—— WriteMix 抢不到混音锁、整周期被丢掉的次数（每丢一次 = 一段静音）。
 *   ringOverrun    —— 环满丢弃的帧数（写端跑在读端前面，会听成"卡一下"）。
 * 判读：正常运行三者都应为 0；非 0 就是可直接定位的失真源。
 *
 * v3 追加（2026-12-05，方案 A：清空非实时临界区）：
 *   overlapEvents —— StartIO/StopIO 撞见「实时线程正在一个 IO 周期内」的次数。
 *                    这是 gMixLock 存在的**唯一**理由的度量：v3 之后非实时线程
 *                    不再持锁，若此值长期为 0，说明争用窗口从未存在，直写分支
 *                    可以永久删掉；一旦非 0，就必须回退到双缓冲发布（ping-pong）。
 *   maxHoldTicks  —— WriteMix 持锁的最长耗时（mach 绝对时基 ticks）。
 *                    用来看临界区是否还在"几微秒"量级；换算：
 *                    ticks / mach_timebase_info.denom * numer = 纳秒。
 *                    它也是将来若要开启 chunk>1 聚合的余量依据。
 *
 * v4 追加（2026-12-05，P1-7：音量写入者溯源）：
 *   volWriters —— 谁在写虚拟设备的音量。现场观察到的现象是「设备音量在 0.0625
 *                 与 0.120 之间反复跳」「控制中心滑块偶尔自己跳最大」，但 HAL 不告诉
 *                 我们是谁写的，只能靠猜。
 *                 实现依据：AudioServerPlugIn DriverInterface::SetPropertyData 带有
 *                 `inClientProcessID`（pid_t，0 表示 HAL 自己代写）。驱动据此
 *                 proc_pidpath 解析可执行文件，按进程聚合成最多 6 个槽位。
 *                 用途：下次「声音突然变小 / 滑块跳变」直接指到具体进程，不必再猜。
 *
 * P1-8（2026-12-05，写入幂等）不改布局、不改版本号，只把 v4 的 `_reserved` 复用成
 *   volWriters.absorbedWrites：驱动对「值没变」的写入不再 ShmPublish + PropertiesChanged，
 *   只把这个计数 +1。它衡量的是「有多少次写入是 HAL/客户端的回声」——这个数越高，
 *   说明广播→回读→再写的回环越重，也正是滑块来回跳的放大器。
 *
 * v5 追加（2026-12-05，静音读值探针）：回答「静音时把 VolumeScalar 读成 0，会不会
 *   被客户端读-改-写回 0，把真实音量一并烧掉」。
 *   背景：macOS 原生设备静音时音量条保持原位（读的是保留值），而本驱动在静音时
 *   VolumeScalar 返回 0、VolumeDecibels 却返回真实值 —— 两者不对称。若某个客户端
 *   做「读标量 → 加/减一点 → 写回」，读到的 0 就会被写回，gState.volume 真的变成 0；
 *   之后解除静音就是彻底无声，且用户只会觉得「声音丢了」。
 *   P1-9 只观测不改行为，真机结论是「会」：5 次 0 值写入全部落在静音态（最近一次
 *   pid=1299 ControlCenter.app），且自测里原样回写 0 让 Decibels 从 -6.02 掉到 -96.00。
 *   P1-10 据此改语义：静音不再体现在标量值上，只由 Mute 属性表达（对齐原生设备）。
 *   本结构保持不变，改用作文回归监控：改完后再涨就说明还有客户端拿旧 0 在写。
 *
 * 判读口径：
 *   mutedScalarReads         静音态读标量的次数 —— 暴露面有多大
 *   zeroWrites               任何 0 值音量写入（含用户真把滑块拖到底）—— 分母
 *   zeroWritesWhileMuted     **危险信号**：静音下写 0，会把真实音量烧成 0
 *   zeroWritesAfterMutedRead **因果关系**：读标量之后 1 秒内出现 0 值写入
 * 改语义后前两个仍会涨（HAL 照样读、用户照样能拖到底），后两个应为 0。
 */
#ifndef MACHEAD_IODIAG_H
#define MACHEAD_IODIAG_H

#include <stdint.h>

#define kMacHeadIODiagPath "/tmp/com.machead.iodiag"
#define kMacHeadIODiagMagic 0x4D484944u  // 'MHID'
#define kMacHeadIODiagVersion 5u

// 音量写入者表（v4）。槽位按「可执行文件名哈希」聚合，同进程换 pid 仍归一。
#define kVolWriterSlots 6
#define kVolPathLen     48

typedef struct {
    volatile uint64_t count;          // 该进程写入次数
    volatile uint64_t lastHostTime;   // 最近一次写入的时刻（mach 绝对时基）
    volatile uint32_t lastPid;
    volatile uint32_t pathHash;       // FNV-1a(path)，用于聚合与去重
    volatile float    lastValue;      // 最近写入的标量音量（静音写入时是当时的音量）
    volatile uint32_t lastMuted;      // 最近一次是否写的是静音属性（0 = 写音量，1 = 写静音）
    char              path[kVolPathLen];
} MacHeadVolWriter;

typedef struct {
    volatile uint64_t totalWrites;    // 所有客户端的音量/静音写入总次数
    volatile uint32_t usedSlots;
    // v4 布局占位（原本 _reserved）。P1-8 起复用为「被吸收的回声写入数」：
    // 写入值与当前状态一致，只记账、不发布、不广播。尺寸不变，旧读取器不受影响。
    volatile uint32_t absorbedWrites;
    MacHeadVolWriter  slots[kVolWriterSlots];
} MacHeadVolWriters;

// 静音读值探针（v5）。全部只在属性线程写，读取器按偏移读，无锁。
//
// 判读口径（关键）：
//   mutedScalarReads         —— 我们「对外发出 0」的次数。量的是暴露面。
//   zeroWrites               —— 任何 0 值音量写入（含用户真把滑块拖到底）。是分母。
//   zeroWritesWhileMuted     —— **危险信号**：在静音状态下写 0，会把真实音量烧成 0。
//   zeroWritesAfterMutedRead —— **因果关系**：发出 0 之后 1 秒内出现 0 值写入。
//                               静音下正常操作不可能产生这种时序，出现即是回写。
// 前两个是背景，后两个才是判据。全为 0 → 理论风险未落地，保持现有语义。
#define kMutedReadWindowNanos (1ull * 1000ull * 1000ull * 1000ull)

typedef struct {
    volatile uint64_t mutedScalarReads;          // 静音时 VolumeScalar/ScalarValue 返回 0 的读取次数
    volatile uint64_t zeroWrites;                // 值 <= 1e-6 的音量写入次数（全集）
    volatile uint64_t zeroWritesWhileMuted;      // 静音状态下写入 0 的生效次数（真·误写回）
    volatile uint64_t zeroWritesAfterMutedRead;  // 发出 0 后 1s 内出现的 0 写入次数（疑似回写）
    volatile uint64_t lastMutedReadHostTime;     // 最近一次静音读 0 的时刻（mach 绝对时基）
    volatile uint64_t lastZeroWriteHostTime;     // 最近一次 0 值写入的时刻
    volatile uint32_t lastZeroWritePid;          // 写 0 的进程
    volatile uint32_t lastZeroWriteWasMuted;     // 写 0 发生时是否处于静音
} MacHeadMuteProbe;

// 10 种 IO 操作，索引即数组下标
enum {
    kIODiag_Thread = 0,
    kIODiag_Cycle,
    kIODiag_ReadInput,
    kIODiag_ConvertInput,
    kIODiag_ProcessInput,
    kIODiag_ProcessOutput,
    kIODiag_MixOutput,
    kIODiag_ProcessMix,
    kIODiag_ConvertMix,
    kIODiag_WriteMix,
    kIODiag_Count
};

typedef struct {
    volatile uint64_t willAsked[kIODiag_Count];
    volatile uint64_t willTrue[kIODiag_Count];
    volatile uint64_t doCalled[kIODiag_Count];
    volatile uint64_t beginCalled[kIODiag_Count];
    volatile uint64_t clipSamples;       // v2
    volatile uint64_t contendedCycles;   // v2
    volatile uint64_t ringOverrun;       // v2
    volatile uint64_t overlapEvents;     // v3
    volatile uint64_t maxHoldTicks;      // v3
    volatile uint32_t magic;
    volatile uint32_t version;
    // v4 追加在 magic/version 之后：这样 v1~v3 的读取器按固定偏移读 magic/version
    // 仍然成立，旧工具遇到 v4 文件不会误判成「不是 MacHead 的诊断文件」。
    MacHeadVolWriters volWriters;        // v4
    MacHeadMuteProbe  muteProbe;         // v5（sizeof 864 → 920）
} MacHeadIODiag;

// 把 HAL 的 four-char operationID 映射到数组下标；未知返回 kIODiag_Count
static inline uint32_t MacHeadIODiagIndex(uint32_t op)
{
    switch (op) {
        case 'thrd': return kIODiag_Thread;
        case 'cycl': return kIODiag_Cycle;
        case 'read': return kIODiag_ReadInput;
        case 'cinp': return kIODiag_ConvertInput;
        case 'pinp': return kIODiag_ProcessInput;
        case 'pout': return kIODiag_ProcessOutput;
        case 'mixo': return kIODiag_MixOutput;
        case 'pmix': return kIODiag_ProcessMix;
        case 'cmix': return kIODiag_ConvertMix;
        case 'rite': return kIODiag_WriteMix;
        default:     return kIODiag_Count;
    }
}

#endif /* MACHEAD_IODIAG_H */
