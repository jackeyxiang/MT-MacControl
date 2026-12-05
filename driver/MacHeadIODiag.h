/*
 * MacHeadIODiag.h
 * 驱动 <-> 诊断工具：记录 HAL 到底询问/调用了哪些 IO 操作。
 *
 * 目的：定位「WriteMix 未被调用」这类 HAL 行为问题。不改现有 ring 布局，
 *       用独立文件映射，零副作用；转发器和现有工具完全不受影响。
 *
 * 每个操作类型 3 个计数：
 *   willAsked  —— WillDoIOOperation 被询问该操作的次数（HAL 在 StartIO 阶段问）
 *   willTrue   —— 其中我们返回 outWillDo=true 的次数
 *   doCalled   —— DoIOOperation 实际收到该操作的次数（IO 实时线程，原子递增）
 */
#ifndef MACHEAD_IODIAG_H
#define MACHEAD_IODIAG_H

#include <stdint.h>

#define kMacHeadIODiagPath "/tmp/com.machead.iodiag"
#define kMacHeadIODiagMagic 0x4D484944u  // 'MHID'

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
