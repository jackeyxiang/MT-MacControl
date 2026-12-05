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
 */
#ifndef MACHEAD_IODIAG_H
#define MACHEAD_IODIAG_H

#include <stdint.h>

#define kMacHeadIODiagPath "/tmp/com.machead.iodiag"
#define kMacHeadIODiagMagic 0x4D484944u  // 'MHID'
#define kMacHeadIODiagVersion 3u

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
