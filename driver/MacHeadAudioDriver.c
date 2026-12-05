/*
 * MacHeadAudioDriver.c
 * MacHead 虚拟音频驱动（AudioServerPlugIn / HAL PlugIn）
 *
 * 阶段目标（P0 Gate）：
 *   提供一个能被 coreaudiod 加载的虚拟输出设备，暴露可写音量/静音属性，
 *   并在 IO 回调里对混音结果施加软件增益（gain）。
 *   本阶段不转发音频到物理设备，因此作为默认输出时表现为静音——仅用于验证
 *   "驱动能否在本机被系统接受加载"这一决定性问题。
 *
 * 阶段 P1 将在此基础上加入共享内存环形缓冲（与 eqMac 同架构），
 * 由 MacHead App 进程把音频转发到真实输出设备（DELL P2415Q）。
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <pthread.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <libproc.h>

#include "MacHeadSharedMemory.h"
#include "MacHeadIODiag.h"

//==================================================================================================
#pragma mark 常量
//==================================================================================================

// 本驱动对外发布的音频对象 ID（固定，便于 HAL 稳定引用）
enum
{
    kObjectID_PlugIn        = kAudioObjectPlugInObject, // 1
    kObjectID_Device        = 2,
    kObjectID_Stream_Output = 3,
    kObjectID_VolumeControl = 4,
    kObjectID_MuteControl   = 5
};

// 设备标识：UID 必须稳定，MacHead App 靠它找到虚拟设备
#define kDeviceUID          "MacHeadVirtualAudioDevice_UID"
#define kDeviceModelUID     "MacHeadVirtualAudioDevice_ModelUID"
#define kDeviceName         "MacHead Virtual Output"
#define kDeviceManufacturer "MacHead"

#define kSampleRate         48000.0
#define kNumChannels        2
#define kBytesPerFrame      (kNumChannels * sizeof(Float32))

// 设备对外声明只支持 512 帧的 IO 缓冲。
// 注意：IO 缓冲帧数与零时间戳周期是两件独立的事——后者恒为 48000（见 gZeroPeriod），
// SDK 只要求它 >= 10923，与缓冲无关。旧版把两者绑在一起（period=lowbit(buffer)）
// 是根本性错误，导致 HAL 把 IO 拖到几秒一次。
#define kPreferredBufferFrames 512u
static const AudioValueRange kBufferFrameSizeRange = { 512.0, 512.0 };

// 声道布局：立体声
static const AudioChannelLayout kChannelLayout =
{
    .mChannelLayoutTag = kAudioChannelLayoutTag_Stereo,
    .mChannelBitmap = 0,
    .mNumberChannelDescriptions = 0
};
#define kChannelLayoutSize (sizeof(AudioChannelLayout) - sizeof(AudioChannelDescription))

static const AudioStreamBasicDescription kStreamFormat =
{
    .mSampleRate       = kSampleRate,
    .mFormatID         = kAudioFormatLinearPCM,
    .mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
    .mBytesPerPacket   = (UInt32)kBytesPerFrame,
    .mFramesPerPacket  = 1,
    .mBytesPerFrame    = (UInt32)kBytesPerFrame,
    .mChannelsPerFrame = kNumChannels,
    .mBitsPerChannel   = 32,
    .mReserved         = 0
};

static const AudioValueRange kSampleRateRange = { kSampleRate, kSampleRate };
static const AudioValueRange kVolumeDecibelRange = { -96.0, 0.0 };

//==================================================================================================
#pragma mark 状态
//==================================================================================================

typedef struct
{
    UInt32                      refCount;
    AudioServerPlugInHostRef    host;
    Float64                     volume;     // 0.0 ~ 1.0
    Boolean                     muted;
    Boolean                     ioRunning;
    UInt64                      anchorHostTime;
    UInt64                      seed;
    UInt64                      ioCycleCount;
    Float64                     lastZeroSampleTime;   // 已发出的零时间戳（保证单调不减）
} MacHeadDriverState;

static MacHeadDriverState gState =
{
    .refCount = 1,
    .host = NULL,
    .volume = 1.0,
    .muted = false,
    .ioRunning = false,
    .anchorHostTime = 0,
    .seed = 0,
    .ioCycleCount = 0,
    .lastZeroSampleTime = 0.0
};

static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static UInt64 gGetLogCount = 0;   // GetPropertyData 调用计数（仅用于日志限流）
static UInt64 gSetLogCount = 0;   // SetPropertyData 调用计数
static Float64 gHostTicksToSeconds = 0.0;

// P1：驱动与用户态转发引擎之间的共享内存环。
// 只有 Initialize 会赋值，IO 回调只读这个指针，不再加锁。
// 实时路径（GetZeroTimeStamp / ProcessOutput）只能读这些原子镜像，绝不能碰 gLock。
// 原因：HAL 可能在自己的命令门内调用这些回调，一旦在实时路径上等锁，
// 就可能和持锁的属性线程形成环路，把整个 coreaudiod 拖死（已实际发生过）。
static uint32_t gIOIsRunning = 0;
static uint64_t gIOAnchorHostTime = 0;
static uint64_t gIOSeed = 0;
static uint64_t gIOCycleCount = 0;

// 零时间戳周期：SDK（AudioServerPlugIn.h, kAudioDevicePropertyZeroTimeStampPeriod）
// 的唯一硬约束是 minimum = 10923 帧；并规定「下一个时间戳 = 上一个 + period」。
// 生产级虚拟声卡框架 tympan-aspl 直接取 period = sample_rate（1 秒 = 48000 帧），
// 这是经过真机验证的值。
//
// 历史教训（2026-12-04）：曾错误地认为 period 必须「≤ IO 缓冲帧数」且
// 「整除缓冲」，于是把它压到 lowbit(24)=8。这严重违反 10923 下限，
// HAL 的 IO 线程据此调度，结果每 6 秒才跑 1 个周期（doCalled 十几秒内只有个位数），
// 写环冻结、转发器满速补静音（杂音/大叔声）。「≤ 缓冲 / 整除缓冲」是误读，
// SDK 从无此要求。现在固定为合规的 48000，与缓冲帧数彻底解耦。
static uint32_t gZeroPeriod = 48000;       // 合规零时间戳周期（帧）= 1 秒，恒定
static uint32_t gLastIOBufferFrames = 0;   // 最近一次 IO 缓冲帧数，仅诊断用

static MacHeadSharedMemory* gShm = NULL;

// IO 操作诊断（独立文件，零副作用）。实时线程只做原子递增，不分配、不加锁。
static MacHeadIODiag* gIODiag = NULL;

// 原子递增诊断计数：gIODiag 在 Initialize 后只读，NULL 时直接跳过。
static inline void IODiagCount(volatile uint64_t* p)
{
    if (gIODiag != NULL) __atomic_add_fetch(p, 1, __ATOMIC_RELAXED);
}

// MHLog 定义在下方诊断日志区，这里先声明（混音区要打日志）
static os_log_t MHLog(void);

//==================================================================================================
#pragma mark 输出捕获（WriteMix）
//==================================================================================================

// 【2026-12-04 根本性修正】输出捕获必须用 WriteMix，不能用 ProcessOutput。
//
// Apple AudioServerPlugIn 的输出 IO 链（见 AudioServerPlugIn.h 的 IO Operation IDs）：
//   ProcessOutput  —— 每个 client、每周期各调用一次，在 HAL 混音**之前**，
//                     ioMainBuffer 只含该 client 自己的数据。
//   ProcessMix     —— 处理「full mix of all clients' data」。
//   ConvertMix     —— 完整混音转成设备原生格式。
//   WriteMix       —— 每周期一次，ioMainBuffer 已是**所有 client 混好的完整混音**，
//                     插件只需把它搬进设备缓冲。这是给虚拟设备抓输出的唯一正确位置。
//   MixOutput      —— 插件自己混音，实现了它则本周期不再有其他输出操作。
//
// 三方独立证据：
//   1. Apple 文档：WriteMix "puts the data into the device's ring buffer for
//      consumption of the hardware"，是输出链的最后一环；
//   2. BlackHole（最成熟开源虚拟声卡）：写方向用 kAudioServerPlugInIOOperationWriteMix，
//      从 ioMainBuffer memcpy 到自己的 ring buffer；
//   3. Mixoto（基于 Apple 官方 NullAudio）："One HAL WriteMix operation publishes
//      the mixed output"。
//
// 之前我们错误地在 ProcessOutput（per-client）里用 clientID 去重 + gap 猜周期来
// "假装"合并多路，那是在错误的层重复 HAL 的混音工作。后果（十余轮实测）：
//   - 每增加一个 client 就多写一份 → 写入量翻倍 → 100Hz 变 50Hz「大叔声」；
//   - clientID/周期边界误判 → 样本错位 → 电流声/炸裂。
// 现在改到 WriteMix：HAL 已混好，我们只做「乘音量 + 限幅 + 写环」，
// 每周期恰好一次，写入量恒等于采样率，与客户端数量无关。
#define kMaxIOMixFrames 8192u

static Float32 gMixBuf[kMaxIOMixFrames * kNumChannels];
static UInt32  gMixFrames  = 0;          // 本周期待写帧数
static UInt64  gMixWriteCount = 0;
static UInt64  gMixContended = 0;        // IO 线程抢锁失败丢掉的周期数（诊断）
static UInt64  gMixClipped = 0;          // 被限幅的样本数（诊断）
static pthread_mutex_t gMixLock = PTHREAD_MUTEX_INITIALIZER;
// 1 = 实时线程正处于一个 IO 周期的临界区内。
// StartIO/StopIO 在 v3 方案 A 之后不再持锁，改为读这个标志：若撞见 1，
// 说明 HAL 真的会在 IO 未停时调 StopIO —— 那时必须回退到双缓冲发布。
static volatile uint32_t gRTInCycle = 0;

// ==== 写环粒度：跟随 IO 周期，不做固定大块聚合 ====
// 2026-12-04 21:50 实测：曾把这里聚合成 512 帧大块，结果反而更糟——
//   · HAL 把插件设备的 IO 缓冲压到 24 帧（0.5ms），512 帧要攒 21 个周期才写一次，
//     环里数据以 10ms 大块、不均匀到达；转发器按 48000 帧/s 恒定消费，
//     块与块之间的空窗直接变成 25% 的欠载补静音（听感发抖/爆音）。
//   · 实测写端 46588 帧/s 对比读端 47787 帧/s，长期必然欠载。
// 现在每个 IO 周期写一次，写入节奏与 HAL 时钟完全一致，环里始终有连续小块。
// 大块聚合留成可选钩子（MACHEAD_OUTPUT_CHUNK=N），生产默认 1。
#define kOutputChunkFrames 1u
static Float32 gOutBuf[kMaxIOMixFrames * kNumChannels];
static UInt32  gOutFrames = 0;           // gOutBuf 里已攒的帧数
// 由 Initialize 读环境变量 MACHEAD_OUTPUT_CHUNK 覆盖；实时线程只读。
static UInt32  gOutputChunkFrames = kOutputChunkFrames;

// 调用者必须持有 gMixLock
static void ShmWriteLocked(const Float32* buf, UInt32 frames)
{
    if (gShm == NULL || frames == 0) return;
    const uint32_t written = mh_write(gShm, buf, frames);
    // 环满 → mh_write 整批丢弃新数据。这会让听感"卡一下"，必须能在诊断里看到。
    if (written < frames && gIODiag != NULL)
        __atomic_add_fetch(&gIODiag->ringOverrun, (uint64_t)(frames - written), __ATOMIC_RELAXED);
    gShm->writer.lastWriteHostTime = mach_absolute_time();
    gShm->writer.ioCallbackCount++;      // 一次有效写出（聚合后不再等于 IO 周期数）
    gMixWriteCount++;
}

// 调用者必须持有 gMixLock
static void MixFlushLocked(void)
{
    if (gMixFrames == 0) return;

    const UInt32 total = gMixFrames * kNumChannels;
    UInt32 clipped = 0;
    for (UInt32 i = 0; i < total; i++)
    {
        Float32 v = gMixBuf[i];
        if (v > 1.0f)       { gMixBuf[i] = 1.0f;  clipped++; }
        else if (v < -1.0f) { gMixBuf[i] = -1.0f; clipped++; }
    }
    // 硬限幅是谐波失真（听感=毛刺/破音）。这里按"每次 flush 一次原子加"聚合，
    // 不逐样本原子操作；同时写进 IO 诊断文件，让"是否还在削波"可被外部量化。
    if (clipped != 0)
    {
        __atomic_add_fetch(&gMixClipped, clipped, __ATOMIC_RELAXED);
        if (gIODiag != NULL) __atomic_add_fetch(&gIODiag->clipSamples, clipped, __ATOMIC_RELAXED);
    }

    // 追加到输出缓冲；攒满一块再写环（见 kOutputChunkFrames 的说明）
    if (gOutFrames + gMixFrames > kMaxIOMixFrames)
    {
        ShmWriteLocked(gOutBuf, gOutFrames);   // 溢出保护：先清空
        gOutFrames = 0;
    }
    memcpy(gOutBuf + (size_t)gOutFrames * kNumChannels, gMixBuf,
           (size_t)total * sizeof(Float32));
    gOutFrames += gMixFrames;

    if (gOutFrames >= gOutputChunkFrames)
    {
        ShmWriteLocked(gOutBuf, gOutFrames);
        gOutFrames = 0;
        // 注意：这里曾用 os_log 打印 MIX 统计，已移除。
        // 该函数会被实时 IO 线程调用，而 os_log 在日志子系统拥塞时会阻塞，
        // 导致 HAL 持有设备锁不释放（实测整机音频卡死）。诊断只保留计数。
    }

    gMixFrames = 0;
    // 只清本周期用到的长度，别每周期 memset 64KB。
    memset(gMixBuf, 0, (size_t)total * sizeof(Float32));
}

// 把 gOutBuf 里剩的不足一块的数据也推出去（StopIO / 长时间空闲时调用）
static void FlushOutputLocked(void)
{
    if (gOutFrames == 0) return;
    ShmWriteLocked(gOutBuf, gOutFrames);
    gOutFrames = 0;
}

// 前置声明：QueryInterface 需要引用接口表本身
static AudioServerPlugInDriverInterface gDriverInterface;

// 惰性创建的 CFString（生命周期与驱动一致，无需释放）
// 关键：必须是「永生」常量字符串（CFSTR），不能用 CFStringCreateWithCString 建堆对象。
//
// 实测证据（2026-12-04 08:24 崩溃日志）：宿主先问 obj=2 sel=lnam 一次（成功），
// 295 微秒后再问一次，随即在 pack_property_data → CFStringGetLength 里 PAC 崩溃。
// 说明宿主把返回值当成「+1 拥有」，打包完就 CFRelease 掉了；
// 我们用 CreateWithCString 建的堆字符串（refcount=1）在第一次取值后就被释放，
// 第二次拿到的是悬垂指针，读到的头字段是 malloc 空闲链表的 PAC 签名值 → 校验失败被 SIGKILL。
//
// CFSTR 生成的是常量字符串，retain/release 都是空操作，与 Apple 官方 HAL 样例一致。
static CFStringRef gDeviceNameRef   = CFSTR("MacHead Virtual Output");
static CFStringRef gManufacturerRef = CFSTR("MacHead");
static CFStringRef gDeviceUIDRef    = CFSTR("MacHeadVirtualAudioDevice_UID");
static CFStringRef gModelUIDRef     = CFSTR("MacHeadVirtualAudioDevice_ModelUID");
static CFStringRef gEmptyStringRef  = CFSTR("");
static CFStringRef gVolumeNameRef   = CFSTR("Volume");
static CFStringRef gMuteNameRef     = CFSTR("Mute");

static void EnsureStrings(void)
{
    // 常量字符串在首次使用时由 CF 运行时登记，无需手工创建。
    // 保留这个函数是为了让"字符串已就绪"这件事在调用点显式可见。
}

//==================================================================================================
#pragma mark 诊断日志
//==================================================================================================

// 崩溃定位用：把每一次属性调用打到统一日志里。
// 驱动一旦崩溃，进程内的 printf 无从查看，只有 os_log 会留在系统日志中，
// 用 `log show --predicate 'subsystem == "com.machead.audio"'` 即可回放崩溃前的最后一次调用。
static os_log_t MHLog(void)
{
    static os_log_t log = NULL;
    if (log == NULL) log = os_log_create("com.machead.audio", "driver");
    return log;
}

static void FourCCToString(UInt32 code, char out[5])
{
    out[0] = (char)((code >> 24) & 0xFF);
    out[1] = (char)((code >> 16) & 0xFF);
    out[2] = (char)((code >> 8) & 0xFF);
    out[3] = (char)(code & 0xFF);
    out[4] = '\0';
    for (int i = 0; i < 4; i++)
    {
        if (out[i] < 0x20 || out[i] > 0x7E) out[i] = '.';
    }
}

//==================================================================================================
#pragma mark 工具函数
//==================================================================================================

static void InitTimebase(void)
{
    if (gHostTicksToSeconds != 0.0) return;
    mach_timebase_info_data_t tb;
    if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.denom != 0)
    {
        gHostTicksToSeconds = ((Float64)tb.numer / (Float64)tb.denom) / 1000000000.0;
    }
    else
    {
        gHostTicksToSeconds = 1.0e-9;
    }
}

static UInt64 SecondsToHostTime(Float64 inSeconds)
{
    if (inSeconds <= 0.0) return 0;
    return (UInt64)(inSeconds / gHostTicksToSeconds);
}

//==================================================================================================
#pragma mark 共享内存环（P1）
//==================================================================================================

// 建立/接管共享内存。
//
// 只在这里做一次，IO 回调拿到的永远是一个有效指针或 NULL —— 回调里绝不 mmap、绝不加锁。
// 用「文件 + MAP_SHARED」而不是 shm_open：macOS 不支持对 shm 对象 ftruncate，
// 详见 MacHeadSharedMemory.h 顶部说明。
// 宿主进程（Core-Audio-Driver-Service.helper）以 root 运行，创建出来的文件带 umask，
// 所以显式 fchmod 0666，否则普通用户态的 reader 连读都打不开。
// 环文件路径：默认 kMacHeadShmPath，可用 MACHEAD_SHM_PATH 覆盖。
// 覆盖只影响「本进程内 dlopen 的驱动实例」—— 冒烟测试靠它把环隔离到临时文件，
// 否则测试会连上线上环：既被正在播放的音频干扰（每 4ms 被写入 192 帧），
// 又会污染用户正在听的音频。
// coreaudiod 由 launchd 拉起，不会设置这个变量，生产行为不受影响。
static const char* ShmPath(void)
{
    static const char* cached = NULL;
    if (cached == NULL)
    {
        const char* env = getenv("MACHEAD_SHM_PATH");
        cached = (env != NULL && env[0] != '\0') ? env : kMacHeadShmPath;
    }
    return cached;
}

// IO 诊断文件路径：生产用固定路径；若设了 MACHEAD_SHM_PATH（冒烟测试），
// 派生出 <path>.iodiag，避免测试污染真实诊断数据。
static const char* IODiagPath(void)
{
    static char buf[512];
    static int built = 0;
    if (!built)
    {
        const char* env = getenv("MACHEAD_SHM_PATH");
        if (env != NULL && env[0] != '\0')
            snprintf(buf, sizeof(buf), "%s.iodiag", env);
        else
            snprintf(buf, sizeof(buf), "%s", kMacHeadIODiagPath);
        built = 1;
    }
    return buf;
}

static void IODiagAttach(void)
{
    if (gIODiag != NULL) return;
    int fd = open(IODiagPath(), O_CREAT | O_RDWR, 0666);
    if (fd < 0) return;
    fchmod(fd, 0666);
    if (ftruncate(fd, (off_t)sizeof(MacHeadIODiag)) != 0) { close(fd); return; }
    void* p = mmap(NULL, sizeof(MacHeadIODiag), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return;
    gIODiag = (MacHeadIODiag*)p;
    // 清零整个映射：ftruncate 只保证"够长"，不保证"内容新"。旧版本（v1/v2）的诊断
    // 文件布局更短，其 magic/version 正好落在 v3 的 overlapEvents/maxHoldTicks 位置上。
    // 不清零的话，从未累加过的计数会读到上一个版本的残留字节（实测读成 98 亿次）。
    memset(p, 0, sizeof(MacHeadIODiag));
    __atomic_store_n(&gIODiag->magic, kMacHeadIODiagMagic, __ATOMIC_RELAXED);
    __atomic_store_n(&gIODiag->version, kMacHeadIODiagVersion, __ATOMIC_RELAXED);
}

// === P1-7：音量写入者溯源 ===
//
// 现场症状：虚拟设备音量在 0.0625 与 0.120 之间反复跳（-24dB 与 -18dB），控制中心
// 滑块偶尔自己跳到最大，但驱动侧只能看到「值变了」，不知道是谁写的。
//
// 可靠依据：DriverInterface::SetPropertyData 带 inClientProcessID（pid_t）。
//   - pid != 0  → 真实客户端进程，proc_pidpath 可解析出可执行文件
//   - pid == 0  → HAL 自己代写（kAudioServerPlugInHostClientID 的约定）
// 据此按「可执行文件名」聚合成最多 kVolWriterSlots 个槽位，写进诊断文件。
static pthread_mutex_t gVolDiagLock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t Fnv1a32(const char* s)
{
    uint32_t h = 2166136261u;
    for (; *s != '\0'; s++) { h ^= (uint32_t)(uint8_t)*s; h *= 16777619u; }
    return h;
}

// "/Applications/QQMusic.app/Contents/MacOS/QQMusic" → "QQMusic.app"
// "/usr/bin/afplay"                                 → "afplay"
// 优先取 .app 名：同一条链路里 Contents/MacOS 下的可执行名往往不好认。
static void VolWriterName(const char* full, char* out, size_t outSize)
{
    const char* app = strstr(full, ".app/");
    if (app != NULL)
    {
        const char* start = app;
        while (start > full && start[-1] != '/') start--;
        size_t len = (size_t)(app - start) + 4;     // 含 ".app"
        if (len >= outSize) len = outSize - 1;
        memcpy(out, start, len);
        out[len] = '\0';
        return;
    }
    const char* base = strrchr(full, '/');
    snprintf(out, outSize, "%s", (base != NULL) ? base + 1 : full);
}

// 非实时路径（HAL 命令线程），可以安全持锁；台账本身是几个原子写。
static void RecordVolumeWrite(pid_t pid, Float32 value, Boolean isMute)
{
    if (gIODiag == NULL) return;

    // 同一个 pid 的路径只解析一次：拖动滑块时属性会按刷新率持续被写，
    // proc_pidpath 是系统调用，不能每帧都做。
    static pid_t cachedPid = -1;
    static char  cachedName[kVolPathLen];

    char name[kVolPathLen];
    memset(name, 0, sizeof(name));

    pthread_mutex_lock(&gVolDiagLock);

    if (pid == 0)
    {
        snprintf(name, sizeof(name), "coreaudiod(host)");
    }
    else if (pid == cachedPid)
    {
        memcpy(name, cachedName, sizeof(name));
    }
    else
    {
        char full[4096];
        if (proc_pidpath(pid, full, sizeof(full)) <= 0)
            // 进程可能已退出，或被沙箱/权限挡住；不臆测原因，只如实标注
            snprintf(name, sizeof(name), "pid %d（路径不可得）", (int)pid);
        else
            VolWriterName(full, name, sizeof(name));
        cachedPid = pid;
        memcpy(cachedName, name, sizeof(cachedName));
    }

    const uint32_t hash = Fnv1a32(name);
    MacHeadVolWriters* vw = &gIODiag->volWriters;
    __atomic_add_fetch(&vw->totalWrites, 1, __ATOMIC_RELAXED);

    uint32_t used = vw->usedSlots;
    MacHeadVolWriter* s = NULL;
    for (uint32_t i = 0; i < used && i < kVolWriterSlots; i++)
    {
        if (vw->slots[i].pathHash == hash) { s = &vw->slots[i]; break; }
    }
    if (s == NULL)
    {
        if (used < kVolWriterSlots)
        {
            s = &vw->slots[used];
            vw->usedSlots = used + 1;      // 新槽位，下方 count==0 分支负责初始化
        }
        else
        {
            // 表满：覆盖「最久没写过」的槽位。持续写入的进程不会因此被挤掉。
            s = &vw->slots[0];
            for (uint32_t i = 1; i < kVolWriterSlots; i++)
                if (vw->slots[i].lastHostTime < s->lastHostTime) s = &vw->slots[i];
            s->count = 0;
            s->lastHostTime = 0;
        }
    }
    if (s->count == 0)
    {
        memset((void*)s->path, 0, sizeof(s->path));
        memcpy((void*)s->path, name, sizeof(s->path));
        s->pathHash = hash;
    }
    s->lastPid     = (uint32_t)pid;
    s->lastValue   = value;
    s->lastMuted   = isMute ? 1u : 0u;
    s->lastHostTime = mach_absolute_time();
    __atomic_add_fetch(&s->count, 1, __ATOMIC_RELAXED);

    pthread_mutex_unlock(&gVolDiagLock);
}

static void ShmAttach(void)
{
    if (gShm != NULL) return;

    // 清掉早期版本留下的 0 字节 POSIX shm 对象，避免以后排查时误判
    shm_unlink("/MacHeadAudioRing");

    int fd = open(ShmPath(), O_CREAT | O_RDWR, 0666);
    if (fd < 0)
    {
        os_log_error(MHLog(), "SHM open failed path=%{public}s errno=%{public}d",
                     ShmPath(), errno);
        return;
    }
    fchmod(fd, 0666);

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size != kMacHeadShmPayloadSize)
    {
        if (ftruncate(fd, (off_t)kMacHeadShmPayloadSize) != 0)
        {
            os_log_error(MHLog(), "SHM truncate failed errno=%{public}d target=%{public}zu",
                         errno, kMacHeadShmPayloadSize);
            close(fd);
            return;
        }
    }

    void* p = mmap(NULL, kMacHeadShmPayloadSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
    {
        os_log_error(MHLog(), "SHM mmap failed errno=%{public}d", errno);
        return;
    }

    gShm = (MacHeadSharedMemory*)p;

    // 每次驱动（重）加载都重置：读写指针归零 + 换 sessionId。
    // 用户态 reader 发现 sessionId 变了，会把 readFrame 直接拉到 writeFrame，
    // 不会因为指针回退算出天文数字的可用帧数。
    memset((void*)&gShm->header, 0, sizeof(gShm->header));
    memset((void*)&gShm->writer, 0, sizeof(gShm->writer));
    memset((void*)&gShm->reader, 0, sizeof(gShm->reader));

    gShm->header.magic          = kMacHeadShmMagic;
    gShm->header.version        = kMacHeadShmVersion;
    gShm->header.sampleRate     = (uint32_t)kSampleRate;
    gShm->header.channels       = kMacHeadChannels;
    gShm->header.bytesPerFrame  = (uint32_t)kMacHeadBytesPerFrame;
    gShm->header.capacityFrames = kMacHeadRingFrames;
    gShm->header.sessionId      = (UInt64)mach_absolute_time() ^ ((UInt64)getpid() << 33);
    gShm->header.createHostTime = mach_absolute_time();
    gShm->header.driverPid      = (uint64_t)getpid();

    union { Float32 f; uint32_t u; } v;
    v.f = (Float32)gState.volume;
    gShm->writer.volumeBits = v.u;

    os_log(MHLog(), "SHM ready path=%{public}s size=%{public}zu session=%{public}llu pid=%{public}d",
           ShmPath(), kMacHeadShmPayloadSize,
           (unsigned long long)gShm->header.sessionId, (int)getpid());
}

// 把当前音量/静音镜像到控制块：用户态转发引擎据此做增益，也能看到系统音量条的真实值
// 实时 IO 线程专用增益缓存。
// IO 线程（coreaudiod 的实时线程）绝不能执行 pthread_mutex_lock：
// 它拿着 HAL 的设备锁，一旦被阻塞，HAL 就永远不释放该锁 →
// 整个 CoreAudio 一起卡死（实测：afplay、属性读取、设备枚举全部挂住，无崩溃报告）。
// 所以增益用原子变量传递，属性线程写、IO 线程读。
// 用位模式存放，因为 C11 原子操作不接受 float*
static uint32_t gIOGainBits = 0x3F800000u;   // 1.0f

static inline void StoreIOGain(Float32 f)
{
    union { Float32 f; uint32_t u; } v;
    v.f = f;
    __atomic_store_n(&gIOGainBits, v.u, __ATOMIC_RELAXED);
}

static inline Float32 LoadIOGain(void)
{
    union { Float32 f; uint32_t u; } v;
    v.u = __atomic_load_n(&gIOGainBits, __ATOMIC_RELAXED);
    return v.f;
}

static void ShmPublishVolume(void)
{
    union { Float32 f; uint32_t u; } v;
    v.f = gState.muted ? 0.0f : (Float32)gState.volume;
    // 先更新 IO 线程用的原子增益：即使共享内存还没映射上，音量也必须生效
    StoreIOGain(v.f);
    if (gShm == NULL) return;
    gShm->writer.volumeBits = v.u;
    gShm->writer.muted = gState.muted ? 1u : 0u;
}

static Float32 ScalarToDecibels(Float32 inScalar)
{
    if (inScalar <= 0.0f) return -96.0f;
    Float32 db = 20.0f * log10f(inScalar);
    return db < -96.0f ? -96.0f : db;
}

static Float32 DecibelsToScalar(Float32 inDecibels)
{
    if (inDecibels <= -96.0f) return 0.0f;
    return powf(10.0f, inDecibels / 20.0f);
}

// === P1-8：音量写入幂等（治「滑块自己来回跳」）===
//
// P1-7 把「谁在写」查清楚了：ControlCenter.app（pid 1299，系统音量键/控制中心，
// 走 1/16 网格）与 MacHead.app（pid 61191，自己的滑块/启动恢复，连续值）都在写同一
// 个属性，coreaudiod(host) 只在启动时写 2 次。也就是说这是**两个 UI 各写各的**，
// 不是驱动在自己抖。
//
// 但驱动在放大它：每一次 SetPropertyData（哪怕值一模一样）都会
//   ShmPublishVolume() + PropertiesChanged()；
// HAL 收到广播会做一次 Reconcile —— 按自己的曲线回读，必要时**再写回一次**。
// 于是「A 写 → 广播 → HAL 回读 → 写回 → 广播 → B 写 …」可以一直拉锯。
//
// 幂等规则（只决定「要不要发布/广播」，诊断台账照旧记账）：
//   1. |新值 - 旧值| <= 1e-6  → 回声，不发布、不广播，absorbedWrites++
//   2. 静音状态下收到 >0 的音量 → 用户要解除静音，仍然发布/广播
//   3. mute 布尔与当前一致   → 不发布、不广播
// 注意：值本身仍然写入诊断台账，所以「有多少次是回声」事后可查。
#define kVolumeEpsilon 1e-6f

static void CountAbsorbedWrite(void)
{
    if (gIODiag == NULL) return;
    __atomic_add_fetch(&gIODiag->volWriters.absorbedWrites, 1, __ATOMIC_RELAXED);
}

// === P1-9 / P1-10：静音读值探针 ===
//
// 要回答的问题：静音时 VolumeScalar 被读成 0，会不会被某个客户端「读-改-写」回 0，
// 把真实音量一起烧掉（之后解除静音彻底无声）。
//
// P1-9 只装仪表、不动行为，真机结论是「会」：
//   · 5 次 0 值写入全部落在静音态，最近一次 pid=1299（ControlCenter.app）；
//   · 自测里「读到 0 再原样写回」直接把 Decibels 从 -6.02 打到 -96.00 ——
//     gState.volume 真的被烧成 0，伤害机制得到验证。
// P1-10 据此改语义：静音不再体现在标量值上，只由 Mute 属性表达（对齐原生设备，
//   静音时音量条保持原位）。探针则转为回归监控：
//   · mutedScalarReads 仍是「静音态读标量」的次数 —— 暴露面有多大；
//   · zeroWritesWhileMuted / zeroWritesAfterMutedRead 改完后再涨，说明还有客户端
//     拿着旧的 0 在写，需要继续追 pid。
static inline uint64_t MuteProbeNowNanos(void)
{
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return mach_absolute_time() / (tb.denom ? tb.denom : 1) * tb.numer;
}

static void RecordMutedScalarRead(void)
{
    if (gIODiag == NULL) return;
    __atomic_add_fetch(&gIODiag->muteProbe.mutedScalarReads, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&gIODiag->muteProbe.lastMutedReadHostTime,
                     MuteProbeNowNanos(), __ATOMIC_RELAXED);
}

static void RecordZeroWrite(Float32 v, pid_t pid, bool wasMuted)
{
    if (gIODiag == NULL || v > kVolumeEpsilon) return;
    const uint64_t nowNs = MuteProbeNowNanos();
    __atomic_add_fetch(&gIODiag->muteProbe.zeroWrites, 1, __ATOMIC_RELAXED);
    if (wasMuted)
        __atomic_add_fetch(&gIODiag->muteProbe.zeroWritesWhileMuted, 1, __ATOMIC_RELAXED);
    const uint64_t lastRead = __atomic_load_n(&gIODiag->muteProbe.lastMutedReadHostTime,
                                              __ATOMIC_RELAXED);
    if (lastRead != 0 && nowNs >= lastRead && (nowNs - lastRead) <= kMutedReadWindowNanos)
        __atomic_add_fetch(&gIODiag->muteProbe.zeroWritesAfterMutedRead, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&gIODiag->muteProbe.lastZeroWriteHostTime, nowNs, __ATOMIC_RELAXED);
    __atomic_store_n(&gIODiag->muteProbe.lastZeroWritePid, (uint32_t)pid, __ATOMIC_RELAXED);
    __atomic_store_n(&gIODiag->muteProbe.lastZeroWriteWasMuted, wasMuted ? 1u : 0u, __ATOMIC_RELAXED);
}

// 返回 true 表示状态真的变了（调用方据此决定 ShmPublishVolume + NotifyVolumeChanged）
static bool SetVolumeScalarIdempotent(Float32 v, pid_t pid)
{
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;

    bool dirty = false;
    bool wasMuted = false;
    pthread_mutex_lock(&gLock);
    const Float32 old = (Float32)gState.volume;
    wasMuted = gState.muted;

    // P1-11：静音态写 0 一律视为「技术性归零」，不动真实音量。
    //
    // 真机残留：改完 P1-10 后静音态 0 值写入从 5 次降到 1 次，且**0 次伴随读后写**
    // （zeroWritesAfterMutedRead=0）。那 1 次来自 ControlCenter 拖滑块 —— 它会先写一个
    // 0 再写目标值（防爆音），随后写回 0.5260。也就是说它不是在回写我们的读数，
    // 只是路过 0。但对 gState.volume 来说，路过一次就把音量烧平了。
    //
    // 判断依据：静音下「把滑块拖到 0」的意图本来就等价于静音本身，没有额外信息量；
    // 而技术性归零一旦落到 volume 上，解除静音就是彻底无声。所以直接吸收。
    // 正常调音量不受影响：拖动的中间值都 > 0，会先解除静音、再逐步设值。
    if (wasMuted && v <= kVolumeEpsilon)
    {
        pthread_mutex_unlock(&gLock);
        RecordVolumeWrite(pid, v, false);
        RecordZeroWrite(v, pid, true);
        CountAbsorbedWrite();
        return false;
    }

    const bool changed = (fabsf(v - old) > kVolumeEpsilon);
    if (changed)
    {
        gState.volume = v;
        dirty = true;
    }
    // 调音量即解除静音，与系统行为一致 —— 但只有「值真的变了」才算用户调音量。
    //
    // P1-10 的必然后果：静音时标量读回的是保留音量（不再读 0），HAL Reconcile 会把
    // 这个值原样写回来。若沿用老条件（muted && v > 0 就解静音），HAL 一次回读就能把
    // 静音解开 —— 把「读成 0 被烧音量」换成「读成真值被解静音」，等于换个方式翻车。
    // 收紧后：同值写入一律视为回声（已被幂等吸收、不广播），静音保持。
    if (gState.muted && changed && v > 0.0f)
    {
        gState.muted = false;
        dirty = true;
    }
    pthread_mutex_unlock(&gLock);

    RecordVolumeWrite(pid, v, false);
    RecordZeroWrite(v, pid, wasMuted);   // P1-9：只记「0 值写入」，不改行为
    if (!dirty) CountAbsorbedWrite();
    return dirty;
}

static bool SetMuteIdempotent(UInt32 v, pid_t pid)
{
    bool dirty = false;
    pthread_mutex_lock(&gLock);
    const bool want = (v != 0);
    if (want != gState.muted)
    {
        gState.muted = want;
        dirty = true;
    }
    const Float32 cur = (Float32)gState.volume;
    pthread_mutex_unlock(&gLock);

    RecordVolumeWrite(pid, cur, true);
    if (!dirty) CountAbsorbedWrite();
    return dirty;
}

// 音量/静音写入成功后必须主动广播，否则 HAL 与「控制中心 / 音量键 / 声音设置」
// 的缓存会停在旧值：
//   - 命令行或 App 设了 0.7，控制中心再打开仍显示 1.0（滑块跳到最大）；
//   - 用户拖完滑块，下次打开又跳回原位置。
// 这是 AudioServerPlugIn 的契约：插件改了属性要自己通知宿主，HAL 不会替你做。
// 广播两组地址：设备级的音量三件套（UI 真正监听的就是这些），
// 以及本次被写的控制对象（vlme / mute），让监听控制对象的客户端也能刷新。
// 注意第一个参数是 host 自己的接口指针（AudioServerPlugInHostRef），不是 driver。
// 传错成 inDriver 会直接踩空 vtable —— 曾经写成 inDriver，编译不报错、运行时崩。
//
// ==== 为什么必须「异步 + 合并」，绝不能同步广播 ====
// SetPropertyData 是 HAL 在**持有自己的命令门（HALB_CommandGate）**时调进来的。
// 若在里面同步调用 host->PropertiesChanged()，HAL 会立刻执行
// HALC_ShellSimpleProxyList::Reconcile —— 逐个对象向插件发同步 mach 消息查询属性；
// 而插件这次属性回调还没返回、命令门还没放 —— 两边互等，coreaudiod 整体死锁。
// 症状：装完驱动后 afplay / 设备枚举 / machead-volume 全部永久卡住，已开的 IO 还在跑。
// 2026-12-04 用 `sudo sample coreaudiod` 抓到 566/751 样本停在 Reconcile 的 mach_msg。
//
// 另外，拖音量滑块会连续写几十次属性，逐个广播会引发 Reconcile 风暴，
// 所以合并 40ms 窗口内的多次写入，只广播一次。
static dispatch_queue_t gNotifyQueue = NULL;
static AudioObjectID    gNotifyObj = 0;
static AudioObjectPropertyAddress gNotifyAddr = { 0, 0, 0 };
static bool             gNotifyHasSpecific = false;
static bool             gNotifyScheduled = false;

// 只在 gNotifyQueue 上执行
static void BroadcastVolumeOnQueue(void)
{
    if (gState.host == NULL) return;

    AudioObjectPropertyAddress devAddrs[3] =
    {
        { kAudioDevicePropertyVolumeScalar,   kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain },
        { kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain },
        { kAudioDevicePropertyMute,           kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain }
    };
    gState.host->PropertiesChanged(gState.host, kObjectID_Device, 3, devAddrs);

    if (gNotifyHasSpecific && gNotifyObj != kObjectID_Device && gNotifyAddr.mSelector != 0)
    {
        gState.host->PropertiesChanged(gState.host, gNotifyObj, 1, &gNotifyAddr);
    }

    // 具体对象只随本次变化广播一次
    gNotifyHasSpecific = false;
    gNotifyAddr.mSelector = 0;
    gNotifyObj = 0;
}

static void NotifyVolumeChanged(AudioObjectID inObjectID,
                                const AudioObjectPropertyAddress* inAddress)
{
    if (gState.host == NULL) return;

    static dispatch_once_t once;
    dispatch_once(&once, ^{
        gNotifyQueue = dispatch_queue_create("com.machead.audio.notify", DISPATCH_QUEUE_SERIAL);
    });
    if (gNotifyQueue == NULL) return;

    const AudioObjectID obj = inObjectID;
    const bool hasSpecific = (inAddress != NULL);
    AudioObjectPropertyAddress addr = { 0, 0, 0 };
    if (hasSpecific) addr = *inAddress;

    dispatch_async(gNotifyQueue, ^{
        if (hasSpecific)
        {
            gNotifyObj = obj;
            gNotifyAddr = addr;
            gNotifyHasSpecific = true;
        }
        if (gNotifyScheduled) return;   // 本窗口已有待广播，合并

        gNotifyScheduled = true;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_MSEC), gNotifyQueue, ^{
            gNotifyScheduled = false;
            BroadcastVolumeOnQueue();
        });
    });
}

// 输出辅助：尺寸不足时报错，避免 HAL 读越界
#define RETURN_DATA(dataPtr, dataSize)                          \
    do {                                                        \
        UInt32 _sz = (UInt32)(dataSize);                        \
        if (inDataSize < _sz) return kAudioHardwareBadPropertySizeError; \
        memcpy(outData, (dataPtr), _sz);                        \
        *outDataSize = _sz;                                     \
        return noErr;                                           \
    } while (0)

#define RETURN_SCALAR_U32(val)                                  \
    do {                                                        \
        UInt32 _v = (UInt32)(val);                              \
        RETURN_DATA(&_v, sizeof(_v));                           \
    } while (0)

#define RETURN_SCALAR_F32(val)                                  \
    do {                                                        \
        Float32 _v = (Float32)(val);                            \
        RETURN_DATA(&_v, sizeof(_v));                           \
    } while (0)

#define RETURN_SCALAR_F64(val)                                  \
    do {                                                        \
        Float64 _v = (Float64)(val);                            \
        RETURN_DATA(&_v, sizeof(_v));                           \
    } while (0)

#define RETURN_CFSTRING(ref)                                    \
    do {                                                        \
        CFStringRef _v = (ref);                                 \
        RETURN_DATA(&_v, sizeof(CFStringRef));                  \
    } while (0)

//==================================================================================================
#pragma mark IUnknown
//==================================================================================================

static HRESULT Driver_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface)
{
    if (outInterface == NULL) return E_POINTER;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT result = E_NOINTERFACE;
    if (CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID))
    {
        gState.refCount++;
        // 关键：必须返回「驱动接口表」的地址（即 Create 返回的那个 IUnknown 指针），
        // 绝不能返回状态结构体——否则 host 拿到错误的 vtable，设备无法枚举。
        *outInterface = (inDriver != NULL) ? inDriver : (void*)&gDriverInterface;
        result = S_OK;
    }
    CFRelease(requested);
    return result;
}

static ULONG Driver_AddRef(void* inDriver)
{
    return ++gState.refCount;
}

static ULONG Driver_Release(void* inDriver)
{
    if (gState.refCount > 0) gState.refCount--;
    // 常驻驱动：从不真正释放，避免 coreaudiod 释放后再调用
    return gState.refCount;
}

//==================================================================================================
#pragma mark 生命周期
//==================================================================================================

static OSStatus Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost)
{
    InitTimebase();
    EnsureStrings();
    gState.host = inHost;
    gState.refCount++;

    // P1：把共享内存环建起来。失败不影响设备发布（P0 功能仍然可用），
    // 只是 IO 回调写不出去，日志里会有 SHM open/mmap failed 可查。
    ShmAttach();

    // 环刚建好时 writer 被 memset 过：必须立刻把当前音量镜像过去，
    // 否则诊断读到的 vol 是"上一个会话的遗留值"（实测见过 0.120/-18dB，
    // 与设备属性 1.000 不一致，排查时极易误判成音量被压）。
    ShmPublishVolume();

    // 诊断：独立文件记录 HAL 实际调用的 IO 操作序列（ WriteMix 未调用问题定位）
    IODiagAttach();

    // 可选钩子：MACHEAD_OUTPUT_CHUNK=N 覆盖写环聚合粒度。
    // 生产默认 1（每个 IO 周期立刻写，见 kOutputChunkFrames 说明）。
    {
        const char* chunkEnv = getenv("MACHEAD_OUTPUT_CHUNK");
        if (chunkEnv != NULL)
        {
            int v = atoi(chunkEnv);
            if (v > 0) gOutputChunkFrames = (UInt32)v;
        }
    }

    return noErr;
}

static OSStatus Driver_CreateDevice(AudioServerPlugInDriverRef inDriver,
                                    CFDictionaryRef inDescription,
                                    const AudioServerPlugInClientInfo* inClientInfo,
                                    AudioObjectID* outDeviceObjectID)
{
    if (outDeviceObjectID == NULL) return kAudioHardwareIllegalOperationError;
    *outDeviceObjectID = kObjectID_Device;
    return noErr;
}

static OSStatus Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID)
{
    return inDeviceObjectID == kObjectID_Device ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver,
                                       AudioObjectID inDeviceObjectID,
                                       const AudioServerPlugInClientInfo* inClientInfo)
{
    return inDeviceObjectID == kObjectID_Device ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver,
                                          AudioObjectID inDeviceObjectID,
                                          const AudioServerPlugInClientInfo* inClientInfo)
{
    return inDeviceObjectID == kObjectID_Device ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                        AudioObjectID inDeviceObjectID,
                                                        UInt64 inChangeAction,
                                                        void* inChangeInfo)
{
    return inDeviceObjectID == kObjectID_Device ? noErr : kAudioHardwareBadObjectError;
}

static OSStatus Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                      AudioObjectID inDeviceObjectID,
                                                      UInt64 inChangeAction,
                                                      void* inChangeInfo)
{
    return inDeviceObjectID == kObjectID_Device ? noErr : kAudioHardwareBadObjectError;
}

//==================================================================================================
#pragma mark 属性查询
//==================================================================================================

// kAudioObjectPropertyOwnedObjects 必须按 qualifier 过滤。
// 宿主会传一个「我只想要这几类对象」的数组；不过滤的话，宿主问"有哪些 stream"，
// 我们会把 device ID 当成 stream 回过去，后续全乱。
static UInt32 CollectOwnedObjects(AudioObjectID inObjectID, UInt32 inQualifierDataSize,
                                 const void* inQualifierData, AudioObjectID* outIDs, UInt32 inMaxOut)
{
    // 直接子对象表：插件 → 设备；设备 → 输出流 + 音量控制 + 静音控制
    AudioObjectID ids[3];
    AudioClassID classes[3];
    UInt32 n = 0;

    if (inObjectID == kObjectID_PlugIn)
    {
        ids[0] = kObjectID_Device;           classes[0] = kAudioDeviceClassID;        n = 1;
    }
    else if (inObjectID == kObjectID_Device)
    {
        ids[0] = kObjectID_Stream_Output;    classes[0] = kAudioStreamClassID;
        ids[1] = kObjectID_VolumeControl;    classes[1] = kAudioVolumeControlClassID;
        ids[2] = kObjectID_MuteControl;      classes[2] = kAudioMuteControlClassID;
        n = 3;
    }
    else
    {
        return 0;                            // stream / control 没有子对象
    }

    const AudioClassID* wanted = (const AudioClassID*)inQualifierData;
    UInt32 wantedCount = (inQualifierData != NULL && inQualifierDataSize >= sizeof(AudioClassID))
                       ? inQualifierDataSize / (UInt32)sizeof(AudioClassID) : 0;

    UInt32 outCount = 0;
    for (UInt32 i = 0; i < n; i++)
    {
        Boolean matched = (wantedCount == 0);   // 不限定类 = 要全部直接子对象
        for (UInt32 j = 0; !matched && j < wantedCount; j++)
        {
            if (wanted[j] == classes[i]) matched = true;
            // 宿主也常传 kAudioControlClassID（"我要所有控制对象"）
            else if (wanted[j] == kAudioControlClassID &&
                     (classes[i] == kAudioVolumeControlClassID || classes[i] == kAudioMuteControlClassID)) matched = true;
        }
        if (!matched) continue;
        if (outIDs != NULL && outCount < inMaxOut) outIDs[outCount] = ids[i];
        outCount++;
    }
    return outCount;
}

static UInt32 CountOwnedObjects(AudioObjectID inObjectID, UInt32 inQualifierDataSize,
                                const void* inQualifierData)
{
    return CollectOwnedObjects(inObjectID, inQualifierDataSize, inQualifierData, NULL, 0);
}

static Boolean Device_HasProperty(AudioObjectID inObjectID,
                                  pid_t inClientProcessID,
                                  const AudioObjectPropertyAddress* inAddress)
{
    if (inAddress == NULL) return false;
    switch (inObjectID)
    {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioPlugInPropertyDeviceList:
                case kAudioPlugInPropertyTranslateUIDToDevice:
                    return true;
                default: return false;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                case kAudioDevicePropertyConfigurationApplication:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioObjectPropertyControlList:
                case kAudioDevicePropertyDeviceUID:
                case kAudioDevicePropertyModelUID:
                case kAudioDevicePropertyTransportType:
                // 注意：kAudioDevicePropertyRelatedDevices 故意不实现。
                // 规范禁止设备把自己列为"关联设备"。之前返回 {kObjectID_Device}（自身），
                // 宿主在构建设备关系图/时钟归组时会沿着这个自环无限打转 ——
                // 表现为属性日志突然中断、CPU 打满、设备始终发布不出来。
                case kAudioDevicePropertyClockDomain:
                case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceIsRunningSomewhere:
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertySafetyOffset:
                case kAudioDevicePropertyBufferFrameSize:
                case kAudioDevicePropertyBufferFrameSizeRange:
                case kAudioDevicePropertyStreams:
                case kAudioDevicePropertyNominalSampleRate:
                case kAudioDevicePropertyAvailableNominalSampleRates:
                case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyPreferredChannelsForStereo:
                case kAudioDevicePropertyPreferredChannelLayout:
                case kAudioDevicePropertyZeroTimeStampPeriod:
                case kAudioDevicePropertyVolumeScalar:
                case kAudioDevicePropertyVolumeRangeDecibels:
                case kAudioDevicePropertyVolumeScalarToDecibels:
                case kAudioDevicePropertyVolumeDecibelsToScalar:
                case kAudioDevicePropertyVolumeDecibels:
                case kAudioDevicePropertyMute:
                    return true;
                default: return false;
            }

        case kObjectID_VolumeControl:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioLevelControlPropertyScalarValue:
                case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyDecibelRange:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    return true;
                default: return false;
            }

        case kObjectID_MuteControl:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioBooleanControlPropertyValue:
                    return true;
                default: return false;
            }

        case kObjectID_Stream_Output:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection:
                case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel:
                case kAudioStreamPropertyLatency:
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                    return true;
                default: return false;
            }

        default: return false;
    }
}

static Boolean Driver_HasProperty(AudioServerPlugInDriverRef inDriver,
                                  AudioObjectID inObjectID,
                                  pid_t inClientProcessID,
                                  const AudioObjectPropertyAddress* inAddress)
{
    return Device_HasProperty(inObjectID, inClientProcessID, inAddress);
}

static OSStatus Device_IsPropertySettable(AudioObjectID inObjectID,
                                         pid_t inClientProcessID,
                                         const AudioObjectPropertyAddress* inAddress,
                                         Boolean* outIsSettable)
{
    if (inAddress == NULL || outIsSettable == NULL) return kAudioHardwareIllegalOperationError;
    *outIsSettable = false;

    if (inObjectID == kObjectID_Device)
    {
        switch (inAddress->mSelector)
        {
            case kAudioDevicePropertyVolumeScalar:
            case kAudioDevicePropertyVolumeDecibels:
            case kAudioDevicePropertyMute:
                *outIsSettable = true;
                return noErr;
            default:
                return noErr;
        }
    }

    // 控制对象：只有"值"类属性可写
    if (inObjectID == kObjectID_VolumeControl)
    {
        switch (inAddress->mSelector)
        {
            case kAudioLevelControlPropertyScalarValue:
            case kAudioLevelControlPropertyDecibelValue:
                *outIsSettable = true;
                return noErr;
            default:
                return noErr;
        }
    }
    if (inObjectID == kObjectID_MuteControl)
    {
        if (inAddress->mSelector == kAudioBooleanControlPropertyValue) *outIsSettable = true;
        return noErr;
    }
    return noErr;
}

static OSStatus Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver,
                                          AudioObjectID inObjectID,
                                          pid_t inClientProcessID,
                                          const AudioObjectPropertyAddress* inAddress,
                                          Boolean* outIsSettable)
{
    return Device_IsPropertySettable(inObjectID, inClientProcessID, inAddress, outIsSettable);
}

static OSStatus Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver,
                                           AudioObjectID inObjectID,
                                           pid_t inClientProcessID,
                                           const AudioObjectPropertyAddress* inAddress,
                                           UInt32 inQualifierDataSize,
                                           const void* inQualifierData,
                                           UInt32* outDataSize)
{
    if (inAddress == NULL || outDataSize == NULL) return kAudioHardwareIllegalOperationError;

    switch (inObjectID)
    {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                    *outDataSize = sizeof(AudioClassID);
                    return noErr;
                case kAudioObjectPropertyOwner:
                case kAudioPlugInPropertyDeviceList:
                case kAudioPlugInPropertyTranslateUIDToDevice:
                    *outDataSize = sizeof(AudioObjectID);
                    return noErr;
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    *outDataSize = sizeof(CFStringRef);
                    return noErr;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = CountOwnedObjects(kObjectID_PlugIn, inQualifierDataSize, inQualifierData)
                                 * (UInt32)sizeof(AudioObjectID);
                    return noErr;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                    *outDataSize = sizeof(AudioClassID);
                    return noErr;
                case kAudioObjectPropertyOwner:
                case kAudioDevicePropertyTransportType:
                case kAudioDevicePropertyClockDomain:
                case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceIsRunningSomewhere:
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertySafetyOffset:
                case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyZeroTimeStampPeriod:
                case kAudioDevicePropertyBufferFrameSize:
                case kAudioDevicePropertyMute:
                    *outDataSize = sizeof(UInt32);
                    return noErr;
                case kAudioDevicePropertyBufferFrameSizeRange:
                    *outDataSize = sizeof(AudioValueRange);
                    return noErr;
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                case kAudioDevicePropertyConfigurationApplication:
                case kAudioDevicePropertyDeviceUID:
                case kAudioDevicePropertyModelUID:
                    *outDataSize = sizeof(CFStringRef);
                    return noErr;
                case kAudioDevicePropertyNominalSampleRate:
                    *outDataSize = sizeof(Float64);
                    return noErr;
                // 音量四件套的底层类型是 Float32，不是 Float64。
                // 之前这里声明 8 字节、返回 8 字节，宿主按类型表（Float32/4 字节）打包时
                // 长度对不上，直接把这个属性丢掉 —— 表现为 AudioObjectIsPropertySettable
                // 返回 false、系统音量条推不动（device-probe 里"音量可写 no"就是这个）。
                case kAudioDevicePropertyVolumeScalar:
                case kAudioDevicePropertyVolumeScalarToDecibels:
                case kAudioDevicePropertyVolumeDecibelsToScalar:
                case kAudioDevicePropertyVolumeDecibels:
                    *outDataSize = sizeof(Float32);
                    return noErr;
                case kAudioDevicePropertyAvailableNominalSampleRates:
                case kAudioDevicePropertyVolumeRangeDecibels:
                    *outDataSize = sizeof(AudioValueRange);
                    return noErr;
                case kAudioDevicePropertyStreams:
                    *outDataSize = (inAddress->mScope == kAudioObjectPropertyScopeInput)
                                 ? 0 : (UInt32)sizeof(AudioObjectID);
                    return noErr;
                case kAudioObjectPropertyControlList:
                    // 必须和 GetPropertyData 返回的字节数严格一致。
                    // 之前 size 报 0、data 却回 2 个 AudioObjectID（8 字节），
                    // 宿主按 0 字节分配后拿不到控制对象，控制表与 OwnedObjects 对不上，
                    // 会反复重建设备状态（表现为无限轮询 tran、CPU 打满）。
                    *outDataSize = (inAddress->mScope == kAudioObjectPropertyScopeInput)
                                 ? 0 : (2 * (UInt32)sizeof(AudioObjectID));
                    return noErr;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = CountOwnedObjects(kObjectID_Device, inQualifierDataSize, inQualifierData)
                                 * (UInt32)sizeof(AudioObjectID);
                    return noErr;
                case kAudioDevicePropertyPreferredChannelsForStereo:
                    *outDataSize = 2 * sizeof(UInt32);
                    return noErr;
                case kAudioDevicePropertyPreferredChannelLayout:
                    *outDataSize = (UInt32)kChannelLayoutSize;
                    return noErr;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_VolumeControl:
            switch (inAddress->mSelector)
            {
                case kAudioLevelControlPropertyDecibelRange:
                    *outDataSize = sizeof(AudioValueRange);
                    return noErr;
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    *outDataSize = sizeof(CFStringRef);
                    return noErr;
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioLevelControlPropertyScalarValue:
                case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    *outDataSize = sizeof(Float32);
                    return noErr;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_MuteControl:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    *outDataSize = sizeof(CFStringRef);
                    return noErr;
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioBooleanControlPropertyValue:
                    *outDataSize = sizeof(UInt32);
                    return noErr;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Stream_Output:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                    *outDataSize = sizeof(AudioClassID);
                    return noErr;
                case kAudioObjectPropertyOwner:
                case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection:
                case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel:
                case kAudioStreamPropertyLatency:
                    *outDataSize = sizeof(UInt32);
                    return noErr;
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    *outDataSize = sizeof(CFStringRef);
                    return noErr;
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                    *outDataSize = sizeof(AudioStreamBasicDescription);
                    return noErr;
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                    *outDataSize = sizeof(AudioStreamRangedDescription);
                    return noErr;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        default:
            return kAudioHardwareBadObjectError;
    }
}

static OSStatus Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver,
                                       AudioObjectID inObjectID,
                                       pid_t inClientProcessID,
                                       const AudioObjectPropertyAddress* inAddress,
                                       UInt32 inQualifierDataSize,
                                       const void* inQualifierData,
                                       UInt32 inDataSize,
                                       UInt32* outDataSize,
                                       void* outData)
{
    if (inAddress == NULL || outDataSize == NULL || outData == NULL) return kAudioHardwareIllegalOperationError;

    EnsureStrings();

    // 属性读取轨迹。限流原因：宿主若陷入高频轮询，逐条 os_log 会自己变成热点
    // （每条都要过 logd，几十万条能把 CPU 吃满）。前 40 条足够定位"最后请求的属性"，
    // 之后按 1/256 抽样，既留证据又不烧 CPU。
    if (gGetLogCount < 40 || (gGetLogCount % 256) == 0)
    {
        char sel[5], scp[5];
        FourCCToString(inAddress->mSelector, sel);
        FourCCToString(inAddress->mScope, scp);
        os_log(MHLog(), "GET obj=%{public}u sel=%{public}s scope=%{public}s el=%{public}u size=%{public}u #%{public}llu",
               (unsigned)inObjectID, sel, scp, (unsigned)inAddress->mElement, (unsigned)inDataSize,
               (unsigned long long)gGetLogCount);
    }
    gGetLogCount++;

    switch (inObjectID)
    {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                    { AudioClassID v = kAudioObjectClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyClass:
                    { AudioClassID v = kAudioPlugInClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyOwner:
                    { AudioObjectID v = kAudioObjectUnknown; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyName:
                    RETURN_CFSTRING(gDeviceNameRef);
                case kAudioObjectPropertyManufacturer:
                    RETURN_CFSTRING(gManufacturerRef);
                // 宿主会按 CFString 类型去取元素名；不实现会被它当空串打包，
                // 未初始化的缓冲区一旦被当成 CFStringRef 解引用就是 PAC 崩溃。
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    RETURN_CFSTRING(gEmptyStringRef);
                case kAudioObjectPropertyOwnedObjects:
                {
                    AudioObjectID ids[3];
                    UInt32 n = CollectOwnedObjects(kObjectID_PlugIn, inQualifierDataSize, inQualifierData,
                                                   ids, 3);
                    if (n == 0) { *outDataSize = 0; return noErr; }
                    RETURN_DATA(ids, n * (UInt32)sizeof(AudioObjectID));
                }
                case kAudioPlugInPropertyDeviceList:
                    { AudioObjectID v = kObjectID_Device; RETURN_DATA(&v, sizeof(v)); }
                case kAudioPlugInPropertyTranslateUIDToDevice:
                {
                    AudioObjectID v = kAudioObjectUnknown;
                    if (inQualifierData != NULL && inQualifierDataSize == sizeof(CFStringRef))
                    {
                        CFStringRef uid = *(CFStringRef*)inQualifierData;
                        if (uid != NULL && CFStringCompare(uid, gDeviceUIDRef, 0) == kCFCompareEqualTo)
                        {
                            v = kObjectID_Device;
                        }
                    }
                    RETURN_DATA(&v, sizeof(v));
                }
                // 注意：这里曾经返回 kAudioPlugInPropertyResourceBundle（'rsrc'）。
                // 该属性的类型是 CFBundleRef / CFURLRef，不是 CFString；
                // 之前回了一个 CFString，宿主按 bundle 去解引用，直接 PAC 崩溃
                // （崩溃栈：pack_property_data → CFStringGetLength → __CF_IS_OBJC）。
                // 本驱动没有资源包，直接不声明这个属性即可，宿主不会来问。
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                    { AudioClassID v = kAudioObjectClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyClass:
                    { AudioClassID v = kAudioDeviceClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyOwner:
                    { AudioObjectID v = kObjectID_PlugIn; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyName:
                    RETURN_CFSTRING(gDeviceNameRef);
                case kAudioObjectPropertyManufacturer:
                    RETURN_CFSTRING(gManufacturerRef);
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    RETURN_CFSTRING(gEmptyStringRef);
                // 'capp' 的类型也是 CFString（宿主启动时会问"哪个 App 负责配置该设备"）
                case kAudioDevicePropertyConfigurationApplication:
                    RETURN_CFSTRING(gEmptyStringRef);
                case kAudioObjectPropertyOwnedObjects:
                {
                    AudioObjectID ids[3];
                    UInt32 n = CollectOwnedObjects(kObjectID_Device, inQualifierDataSize, inQualifierData,
                                                   ids, 3);
                    if (n == 0) { *outDataSize = 0; return noErr; }
                    RETURN_DATA(ids, n * (UInt32)sizeof(AudioObjectID));
                }
                case kAudioObjectPropertyControlList:
                {
                    // 必须真的返回控制对象：HAL 不代理设备级 VolumeScalar，
                    // 系统音量条 / AudioObjectIsPropertySettable 只认这里的 vlme / mute。
                    AudioObjectID v[2] = { kObjectID_VolumeControl, kObjectID_MuteControl };
                    RETURN_DATA(v, sizeof(v));
                }
                case kAudioDevicePropertyDeviceUID:
                    RETURN_CFSTRING(gDeviceUIDRef);
                case kAudioDevicePropertyModelUID:
                    RETURN_CFSTRING(gModelUIDRef);
                case kAudioDevicePropertyTransportType:
                    { UInt32 v = kAudioDeviceTransportTypeVirtual; RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyClockDomain:
                    { UInt32 v = 0; RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyDeviceIsAlive:
                    { UInt32 v = 1; RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceIsRunningSomewhere:
                    {
                        // 这里可能在 HAL 命令门内被调用，读原子镜像而不是无锁读 gState
                        UInt32 v = __atomic_load_n(&gIOIsRunning, __ATOMIC_ACQUIRE) ? 1u : 0u;
                        RETURN_DATA(&v, sizeof(v));
                    }
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                    { UInt32 v = 1; RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertySafetyOffset:
                    { UInt32 v = 0; RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyStreams:
                {
                    // 本设备只有输出流，输入方向必须回 0 个，否则宿主会当成有输入
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput)
                    {
                        *outDataSize = 0;
                        return noErr;
                    }
                    AudioObjectID v = kObjectID_Stream_Output;
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioDevicePropertyNominalSampleRate:
                    { Float64 v = kSampleRate; RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyAvailableNominalSampleRates:
                    RETURN_DATA(&kSampleRateRange, sizeof(kSampleRateRange));
                case kAudioDevicePropertyIsHidden:
                    { UInt32 v = 0; RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyPreferredChannelsForStereo:
                    { UInt32 v[2] = { 1, 2 }; RETURN_DATA(v, sizeof(v)); }
                case kAudioDevicePropertyPreferredChannelLayout:
                    RETURN_DATA(&kChannelLayout, kChannelLayoutSize);
                case kAudioDevicePropertyZeroTimeStampPeriod:
                    { UInt32 v = __atomic_load_n(&gZeroPeriod, __ATOMIC_RELAXED); RETURN_DATA(&v, sizeof(v)); }
                case kAudioDevicePropertyBufferFrameSize:
                {
                    // 必须始终返回与 BufferFrameSizeRange 一致的声明值（512）。
                    //
                    // 之前这里返回 observed（HAL 启动时观测到的值），实测形成致命负反馈：
                    //   HAL 首次用 24 → BeginIOOperation 观测到 24 → 我们回答 24
                    //   → HAL 认为设备当前就是 24 → 永久锁死在 24。
                    // 结果 range 声明 512..512 却回报 24，自相矛盾，HAL 行为未定义：
                    //   实测 IO 只跑 1~2 个周期就停（writeFrame 冻结、WriteMix doCalled=2）。
                    // 固定返回 512 与 range 一致后，HAL 会锁定 512，period 也能对齐。
                    UInt32 v = kPreferredBufferFrames;
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioDevicePropertyBufferFrameSizeRange:
                    RETURN_DATA(&kBufferFrameSizeRange, sizeof(kBufferFrameSizeRange));
                case kAudioDevicePropertyVolumeScalar:
                {
                    // P1-10：静音时不再把标量读成 0，只由 Mute 属性表达静音。
                    //
                    // P1-9 的探针把这件事证成了事实：真机上 ControlCenter.app 在静音态
                    // 写下 0（5 次 0 值写入全部落在静音态，最近一次 pid=1299），而
                    // A 段自测里「读到 0 再写回 0」直接把 Decibels 从 -6.02 打到 -96.00
                    // —— 即 gState.volume 真被烧成 0，之后解除静音就是彻底无声。
                    //
                    // 改为返回保留音量后，客户端读到的是 0.5897 而不是 0，
                    // 它做任何「读-改-写」都不会再把音量归零。
                    // 注意：IO 增益仍然按静音归零（见 ShmPublishVolume），
                    // 所以这里改的只是「对外报告的值」，不是「真正有没有声音」。
                    const bool muted = gState.muted;
                    if (muted) RecordMutedScalarRead();
                    Float32 v = (Float32)gState.volume;
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioDevicePropertyVolumeDecibels:
                {
                    Float32 v = ScalarToDecibels((Float32)gState.volume);
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioDevicePropertyVolumeRangeDecibels:
                    RETURN_DATA(&kVolumeDecibelRange, sizeof(kVolumeDecibelRange));
                case kAudioDevicePropertyVolumeScalarToDecibels:
                {
                    Float32 scalar = (Float32)gState.volume;
                    if (inQualifierData != NULL && inQualifierDataSize == sizeof(Float32))
                    {
                        scalar = *(const Float32*)inQualifierData;
                    }
                    Float32 v = ScalarToDecibels(scalar);
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioDevicePropertyVolumeDecibelsToScalar:
                {
                    Float32 decibels = ScalarToDecibels((Float32)gState.volume);
                    if (inQualifierData != NULL && inQualifierDataSize == sizeof(Float32))
                    {
                        decibels = *(const Float32*)inQualifierData;
                    }
                    Float32 v = DecibelsToScalar(decibels);
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioDevicePropertyMute:
                    { UInt32 v = gState.muted ? 1 : 0; RETURN_DATA(&v, sizeof(v)); }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_VolumeControl:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                    { AudioClassID v = kAudioObjectClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyClass:
                    { AudioClassID v = kAudioVolumeControlClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyOwner:
                    { AudioObjectID v = kObjectID_Device; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyName:
                    RETURN_CFSTRING(gVolumeNameRef);
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    RETURN_CFSTRING(gEmptyStringRef);
                case kAudioObjectPropertyOwnedObjects:
                    { *outDataSize = 0; return noErr; }
                case kAudioControlPropertyScope:
                    { AudioObjectPropertyScope v = kAudioObjectPropertyScopeOutput; RETURN_DATA(&v, sizeof(v)); }
                case kAudioControlPropertyElement:
                    { AudioObjectPropertyElement v = kAudioObjectPropertyElementMain; RETURN_DATA(&v, sizeof(v)); }
                case kAudioLevelControlPropertyScalarValue:
                {
                    // P1-10：与设备级一致 —— 静音不体现在标量值上，只体现在 Mute 属性。
                    // 客户端若靠 scalar == 0 判断静音会失准，但这是 CoreAudio 的既有语义
                    // （原生设备静音时音量条保持原位），靠 0 判断本就不是正确做法。
                    const bool muted = gState.muted;
                    if (muted) RecordMutedScalarRead();
                    Float32 v = (Float32)gState.volume;
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioLevelControlPropertyDecibelValue:
                    { Float32 v = ScalarToDecibels((Float32)gState.volume); RETURN_DATA(&v, sizeof(v)); }
                case kAudioLevelControlPropertyDecibelRange:
                    RETURN_DATA(&kVolumeDecibelRange, sizeof(kVolumeDecibelRange));
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                {
                    Float32 scalar = (Float32)gState.volume;
                    if (inQualifierData != NULL && inQualifierDataSize == sizeof(Float32))
                        scalar = *(const Float32*)inQualifierData;
                    Float32 v = ScalarToDecibels(scalar);
                    RETURN_DATA(&v, sizeof(v));
                }
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                {
                    Float32 decibels = ScalarToDecibels((Float32)gState.volume);
                    if (inQualifierData != NULL && inQualifierDataSize == sizeof(Float32))
                        decibels = *(const Float32*)inQualifierData;
                    Float32 v = DecibelsToScalar(decibels);
                    RETURN_DATA(&v, sizeof(v));
                }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_MuteControl:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                    { AudioClassID v = kAudioObjectClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyClass:
                    { AudioClassID v = kAudioMuteControlClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyOwner:
                    { AudioObjectID v = kObjectID_Device; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyName:
                    RETURN_CFSTRING(gMuteNameRef);
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    RETURN_CFSTRING(gEmptyStringRef);
                case kAudioObjectPropertyOwnedObjects:
                    { *outDataSize = 0; return noErr; }
                case kAudioControlPropertyScope:
                    { AudioObjectPropertyScope v = kAudioObjectPropertyScopeOutput; RETURN_DATA(&v, sizeof(v)); }
                case kAudioControlPropertyElement:
                    { AudioObjectPropertyElement v = kAudioObjectPropertyElementMain; RETURN_DATA(&v, sizeof(v)); }
                case kAudioBooleanControlPropertyValue:
                    { UInt32 v = gState.muted ? 1 : 0; RETURN_DATA(&v, sizeof(v)); }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Stream_Output:
            switch (inAddress->mSelector)
            {
                case kAudioObjectPropertyBaseClass:
                    { AudioClassID v = kAudioObjectClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyClass:
                    { AudioClassID v = kAudioStreamClassID; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyOwner:
                    { AudioObjectID v = kObjectID_Device; RETURN_DATA(&v, sizeof(v)); }
                case kAudioObjectPropertyName:
                    RETURN_CFSTRING(gDeviceNameRef);
                case kAudioObjectPropertyElementName:
                case kAudioObjectPropertyElementCategoryName:
                case kAudioObjectPropertyElementNumberName:
                    RETURN_CFSTRING(gEmptyStringRef);
                case kAudioStreamPropertyIsActive:
                    { UInt32 v = 1; RETURN_DATA(&v, sizeof(v)); }
                case kAudioStreamPropertyDirection:
                    { UInt32 v = 0; RETURN_DATA(&v, sizeof(v)); } // 输出
                case kAudioStreamPropertyTerminalType:
                    { UInt32 v = kAudioStreamTerminalTypeSpeaker; RETURN_DATA(&v, sizeof(v)); }
                case kAudioStreamPropertyStartingChannel:
                    { UInt32 v = 1; RETURN_DATA(&v, sizeof(v)); }
                case kAudioStreamPropertyLatency:
                    { UInt32 v = 0; RETURN_DATA(&v, sizeof(v)); }
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                    RETURN_DATA(&kStreamFormat, sizeof(kStreamFormat));
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                {
                    AudioStreamRangedDescription d;
                    memset(&d, 0, sizeof(d));
                    d.mFormat = kStreamFormat;
                    d.mSampleRateRange.mMinimum = kSampleRate;
                    d.mSampleRateRange.mMaximum = kSampleRate;
                    RETURN_DATA(&d, sizeof(d));
                }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        default:
            return kAudioHardwareBadObjectError;
    }
}

static OSStatus Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver,
                                       AudioObjectID inObjectID,
                                       pid_t inClientProcessID,
                                       const AudioObjectPropertyAddress* inAddress,
                                       UInt32 inQualifierDataSize,
                                       const void* inQualifierData,
                                       UInt32 inDataSize,
                                       const void* inData)
{
    if (inAddress == NULL || inData == NULL) return kAudioHardwareIllegalOperationError;

    if (inObjectID != kObjectID_Device &&
        inObjectID != kObjectID_VolumeControl &&
        inObjectID != kObjectID_MuteControl) return kAudioHardwareBadObjectError;

    if (gSetLogCount < 20)
    {
        char sel[5];
        FourCCToString(inAddress->mSelector, sel);
        os_log(MHLog(), "SET obj=%{public}u sel=%{public}s size=%{public}u pid=%{public}d",
               (unsigned)inObjectID, sel, (unsigned)inDataSize, (int)inClientProcessID);
        gSetLogCount++;
    }

    // 控制对象写入：系统音量条、静音开关走的就是这条路
    if (inObjectID == kObjectID_VolumeControl)
    {
        if (inAddress->mSelector == kAudioLevelControlPropertyScalarValue)
        {
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            const Float32 v = *(const Float32*)inData;
            if (SetVolumeScalarIdempotent(v, inClientProcessID))
            {
                ShmPublishVolume();
                NotifyVolumeChanged(inObjectID, inAddress);
            }
            return noErr;
        }
        if (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)
        {
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            const Float32 db = *(const Float32*)inData;
            if (SetVolumeScalarIdempotent(DecibelsToScalar(db), inClientProcessID))
            {
                ShmPublishVolume();
                NotifyVolumeChanged(inObjectID, inAddress);
            }
            return noErr;
        }
        return kAudioHardwareUnknownPropertyError;
    }
    if (inObjectID == kObjectID_MuteControl)
    {
        if (inAddress->mSelector != kAudioBooleanControlPropertyValue) return kAudioHardwareUnknownPropertyError;
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        const UInt32 v = *(const UInt32*)inData;
        if (SetMuteIdempotent(v, inClientProcessID))
        {
            ShmPublishVolume();
            NotifyVolumeChanged(inObjectID, inAddress);
        }
        return noErr;
    }

    switch (inAddress->mSelector)
    {
        case kAudioDevicePropertyVolumeScalar:
        {
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            const Float32 v = *(const Float32*)inData;
            if (SetVolumeScalarIdempotent(v, inClientProcessID))
            {
                ShmPublishVolume();
                NotifyVolumeChanged(inObjectID, inAddress);
            }
            return noErr;
        }
        case kAudioDevicePropertyVolumeDecibels:
        {
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            const Float32 db = *(const Float32*)inData;
            if (SetVolumeScalarIdempotent(DecibelsToScalar(db), inClientProcessID))
            {
                ShmPublishVolume();
                NotifyVolumeChanged(inObjectID, inAddress);
            }
            return noErr;
        }
        case kAudioDevicePropertyMute:
        {
            if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            const UInt32 v = *(const UInt32*)inData;
            if (SetMuteIdempotent(v, inClientProcessID))
            {
                ShmPublishVolume();
                NotifyVolumeChanged(inObjectID, inAddress);
            }
            return noErr;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

//==================================================================================================
#pragma mark IO
//==================================================================================================

static OSStatus Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    InitTimebase();

    // period 恒为合规的 48000（≥ SDK 下限 10923），与缓冲帧数无关。
    // 不再按缓冲动态缩小：那会把 period 压到远低于下限，HAL 据此调度会把
    // IO 周期从 2000/s 拖到几秒一次（见 gZeroPeriod 注释）。
    const uint32_t initPeriod = 48000;

    pthread_mutex_lock(&gLock);
    gState.anchorHostTime = mach_absolute_time();
    gState.ioRunning = true;
    gState.ioCycleCount = 0;
    gState.lastZeroSampleTime = 0.0;
    gState.seed++;

    // 同步镜像到实时路径用的原子量（顺序：先数据后 running，用 release 收尾）
    __atomic_store_n(&gZeroPeriod, initPeriod, __ATOMIC_RELAXED);
    __atomic_store_n(&gIOAnchorHostTime, gState.anchorHostTime, __ATOMIC_RELAXED);
    __atomic_store_n(&gIOSeed, gState.seed, __ATOMIC_RELAXED);
    __atomic_store_n(&gIOCycleCount, (uint64_t)0, __ATOMIC_RELAXED);
    __atomic_store_n(&gIOIsRunning, (uint32_t)1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&gLock);

    // 每次 StartIO 都从干净状态开始。
    //
    // 方案 A（2026-12-05）：生产配置 chunk=1 时这里原本做的全是空转 ——
    //   · gMixFrames 每周期在 MixFlushLocked 末尾就归零，临界区外恒为 0；
    //   · gOutBuf 只在聚合模式（chunk>1）下被写过，chunk=1 时从未填过，
    //     对应的 memset 每次 StartIO 白清 64KB。
    // 原来这里也持 gMixLock，使"非实时线程"参与争用；而 WriteMix 用 trylock，
    // 一旦撞上就丢掉整个 IO 周期（= 一个无淡入的硬缺口，听感即"咔"）。
    // 既然无事可做，就不该持锁：争用窗口从"概率极低"变成"结构上不存在"。
    // 仅在聚合模式下清理上一会话的残留尾巴。
    if (gOutputChunkFrames > 1)
    {
        pthread_mutex_lock(&gMixLock);
        gMixFrames = 0;
        gOutFrames = 0;
        memset(gMixBuf, 0, sizeof(gMixBuf));
        memset(gOutBuf, 0, sizeof(gOutBuf));
        pthread_mutex_unlock(&gMixLock);
    }

    if (gShm != NULL)
    {
        gShm->writer.ioRunning = 1;
        gShm->writer.startIOCount++;
        gShm->writer.zeroPeriod = initPeriod;   // 诊断字段：暴露当前合规周期
        ShmPublishVolume();
    }
    // 不在这里 os_log：StartIO 可能由 HAL 在持有命令门时调用，
    // 命令门内做任何可能阻塞的事都会拖死所有 CoreAudio 客户端（见 NotifyVolumeChanged 的说明）。
    return noErr;
}

static OSStatus Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    // 停止前把最后一个周期残留的数据写出去，否则每段播放的尾巴会丢。
    //
    // 方案 A（2026-12-05）：chunk=1 时 gOutFrames 每周期写完环就归零，
    // 所以 FlushOutputLocked() 的 `if (gOutFrames == 0) return;` 必然命中，
    // MixFlushLocked() 的 `if (gMixFrames == 0) return;` 同理 —— 这里原本是
    // 纯空转，却持着 gMixLock。StopIO 是"IO 是否真的已停"的关键节点：
    // 若它与实时线程相撞，trylock 就会失败、整周期被丢（爆音源）。
    // 所以生产路径不持锁；改为记录 overlap 供长期观测（v3 tripwire）。
    if (__atomic_load_n(&gRTInCycle, __ATOMIC_RELAXED) != 0 && gIODiag != NULL)
        __atomic_add_fetch(&gIODiag->overlapEvents, 1, __ATOMIC_RELAXED);

    // 聚合模式仍有残留尾巴，保留加锁 flush（实验路径，非默认）
    if (gOutputChunkFrames > 1)
    {
        pthread_mutex_lock(&gMixLock);
        MixFlushLocked();
        FlushOutputLocked();       // 不足一块的数据也要推出去
        gMixFrames = 0;
        pthread_mutex_unlock(&gMixLock);
    }

    pthread_mutex_lock(&gLock);
    gState.ioRunning = false;
    pthread_mutex_unlock(&gLock);
    __atomic_store_n(&gIOIsRunning, (uint32_t)0, __ATOMIC_RELEASE);

    if (gShm != NULL)
    {
        gShm->writer.ioRunning = 0;
        gShm->writer.stopIOCount++;
    }
    // 同上：命令门内不写日志
    return noErr;
}

static OSStatus Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver,
                                        AudioObjectID inDeviceObjectID,
                                        UInt32 inClientID,
                                        Float64* outSampleTime,
                                        UInt64* outHostTime,
                                        UInt64* outSeed)
{
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (outSampleTime == NULL || outHostTime == NULL || outSeed == NULL) return kAudioHardwareIllegalOperationError;

    InitTimebase();

    // 实时路径：全部用原子读，绝不加锁、不写日志
    if (__atomic_load_n(&gIOIsRunning, __ATOMIC_ACQUIRE) == 0)
    {
        return kAudioHardwareNotRunningError;
    }

    // 权威算法（tympan-aspl DeviceClock::zero_timestamp，有单元测试背书）：
    // 返回「最近一个已过去的零时间戳边界」，纯墙钟计算，不用自转周期号。
    //   periods    = floor((now - anchor) / hostTicksPerPeriod)
    //   sampleTime = periods * period
    //   hostTime   = anchor + periods * hostTicksPerPeriod
    //   seed       = StartIO 时锚定，运行期间恒定
    //
    // 关键：hostTime 落在 <= now 的边界（过去/现在），绝不是未来。
    // HAL 用这个三元组推算每个 IO 周期的 sample time；若给它未来时刻，
    // HAL 会 sleep 到那个未来点，IO 周期被拖成几秒一次（实测 doCalled 只有个位数）。
    // 之前「n 每次 +1 + hostTime 强制在未来」的实现正是这个 bug。
    const UInt64 seed   = __atomic_load_n(&gIOSeed, __ATOMIC_RELAXED);
    const uint32_t period = __atomic_load_n(&gZeroPeriod, __ATOMIC_RELAXED);
    const UInt64 anchor = __atomic_load_n(&gIOAnchorHostTime, __ATOMIC_RELAXED);
    const UInt64 now = mach_absolute_time();

    const Float64 periodSeconds = (Float64)period / kSampleRate;
    const UInt64 hostTicksPerPeriod = SecondsToHostTime(periodSeconds);

    // now 早于 anchor（时钟回退或与 start 竞态）时钳到 anchor，即 period 0。
    UInt64 elapsedTicks = (now > anchor) ? (now - anchor) : 0;
    Float64 periodsF = (hostTicksPerPeriod > 0)
                     ? ((Float64)elapsedTicks / (Float64)hostTicksPerPeriod)
                     : 0.0;
    UInt64 periods = (UInt64)periodsF;   // floor

    *outSampleTime = (Float64)periods * (Float64)period;
    *outHostTime = anchor + periods * hostTicksPerPeriod;
    *outSeed = seed;

    // 诊断：展示当前周期号，供实时观测 HAL 是否在推进
    __atomic_store_n(&gIOCycleCount, periods, __ATOMIC_RELAXED);
    return noErr;
}

static OSStatus Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver,
                                         AudioObjectID inDeviceObjectID,
                                         UInt32 inClientID,
                                         UInt32 inOperationID,
                                         Boolean* outWillDo,
                                         Boolean* outWillDoInPlace)
{
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (outWillDo == NULL || outWillDoInPlace == NULL) return kAudioHardwareIllegalOperationError;

    const uint32_t di = MacHeadIODiagIndex(inOperationID);
    if (di < kIODiag_Count) IODiagCount(&gIODiag->willAsked[di]);

    switch (inOperationID)
    {
        case kAudioServerPlugInIOOperationWriteMix:
            // 只在 WriteMix 抓输出：每 IO 周期调用恰好一次，ioMainBuffer 已是
            // HAL 混好的完整混音。这是虚拟输出设备抓完整混音的唯一正确位置。
            // ProcessOutput 是 per-client 的，在那里抓会随客户端数翻倍写入。
            *outWillDo = true;
            *outWillDoInPlace = true;   // 只读 ioMainBuffer，就地即可，不需 secondary buffer
            if (di < kIODiag_Count) IODiagCount(&gIODiag->willTrue[di]);
            return noErr;
        default:
            // 明确不处理其它操作（尤其 ProcessOutput）。
            // 不声明 ProcessOutput 后，HAL 会走标准输出链：各 client → 内部混音 → WriteMix。
            *outWillDo = false;
            *outWillDoInPlace = false;
            return noErr;
    }
}

static OSStatus Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver,
                                        AudioObjectID inDeviceObjectID,
                                        UInt32 inClientID,
                                        UInt32 inOperationID,
                                        UInt32 inIOBufferFrameSize,
                                        const AudioServerPlugInIOCycleInfo* inIOCycleInfo)
{
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    {
        const uint32_t di = MacHeadIODiagIndex(inOperationID);
        if (di < kIODiag_Count) IODiagCount(&gIODiag->beginCalled[di]);
    }

    // 只记录 HAL 报上来的真实缓冲大小供诊断。
    // 绝不再根据缓冲改 gZeroPeriod 或 ResetTimebase：
    // 零时间戳周期与 IO 缓冲无关（SDK 只要求 ≥10923 帧），
    // 每次缓冲变化就重置时间轴会让 HAL 不停重同步、IO 停摆。
    if (inIOBufferFrameSize > 0 &&
        inIOBufferFrameSize != __atomic_load_n(&gLastIOBufferFrames, __ATOMIC_RELAXED))
    {
        __atomic_store_n(&gLastIOBufferFrames, inIOBufferFrameSize, __ATOMIC_RELAXED);
        if (gShm != NULL) gShm->writer.lastIOBufferFrames = inIOBufferFrameSize;
    }
    return noErr;
}

static OSStatus Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver,
                                     AudioObjectID inDeviceObjectID,
                                     AudioObjectID inStreamObjectID,
                                     UInt32 inClientID,
                                     UInt32 inOperationID,
                                     UInt32 inIOBufferFrameSize,
                                     const AudioServerPlugInIOCycleInfo* inIOCycleInfo,
                                     void* ioMainBuffer,
                                     void* ioSecondaryBuffer)
{
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    {
        const uint32_t di = MacHeadIODiagIndex(inOperationID);
        if (di < kIODiag_Count) IODiagCount(&gIODiag->doCalled[di]);
    }

    if (inOperationID == kAudioServerPlugInIOOperationWriteMix)
    {
        // ioMainBuffer 是 HAL 已经混好的完整混音（所有 client 相加后的结果），
        // 每 IO 周期调用恰好一次。我们只需：乘音量 → 限幅 → 写环。
        // 绝不能在这里再按 clientID 去重/累加（那是 ProcessOutput 层才需要的事）。
        //
        // 注意：写进环里的是**已经乘过 volume 增益**的样本。
        // 转发引擎必须原样输出，绝不能再乘一次 volume，否则会双重衰减。
        Float32* samples = (Float32*)ioMainBuffer;
        if (samples == NULL)
        {
            if (gShm != NULL) gShm->writer.emptyCallbacks++;
            return noErr;
        }

        UInt32 frames = inIOBufferFrameSize;
        if (frames == 0) return noErr;
        if (frames > kMaxIOMixFrames)
        {
            // 格式协商异常（HAL 给的缓冲比我们声明的 8192 上限还大）：截断处理。
            // 这不属于"争用"，不再计入 contendedCycles（v3 起该计数只表示争锁失败，
            // 是判断 HAL 是否并发调 IO 的 tripwire，不能被别的事污染）。
            // 真出现时 shm 的 maxIOBufferFrames 会暴露实际值。
            frames = kMaxIOMixFrames;
        }
        if (gShm != NULL && frames > gShm->writer.maxIOBufferFrames)
            gShm->writer.maxIOBufferFrames = frames;

        const Float32 gain = LoadIOGain();

        // 本周期已进入临界区：供 StartIO/StopIO 判断"是否真的撞上实时线程"。
        __atomic_store_n(&gRTInCycle, 1u, __ATOMIC_RELAXED);

        // 实时线程只允许 trylock：拿不到就丢掉这一周期（计数），绝不等待。
        // v3 方案 A 之后，锁已没有任何非实时持有者（StartIO/StopIO 都改成
        // 只读一个原子标志），因此这条分支理论上不可达 —— 保留它是为了让
        // contendedCycles 继续当"HAL 是否并发调 IO"的探针：一旦非 0，
        // 说明单 IO 线程的前提不成立，必须回退到双缓冲发布方案。
        if (pthread_mutex_trylock(&gMixLock) != 0)
        {
            __atomic_store_n(&gRTInCycle, 0u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&gMixContended, 1, __ATOMIC_RELAXED);
            if (gIODiag != NULL) __atomic_add_fetch(&gIODiag->contendedCycles, 1, __ATOMIC_RELAXED);
            return noErr;
        }

        const uint64_t holdT0 = mach_absolute_time();

        // 把 HAL 混好的样本乘增益后写入 gMixBuf，然后立即 flush。
        // 每周期一次调用 = 每周期一次写环，写入量严格 = 采样率，与客户端数无关。
        gMixFrames = frames;
        const UInt32 total = frames * kNumChannels;
        for (UInt32 i = 0; i < total; i++)
        {
            gMixBuf[i] = samples[i] * gain;
        }
        MixFlushLocked();   // 限幅 + 写环 + 清缓冲

        // 临界区耗时上界：正常情况下是"几百个 float 的乘 + 一次 memcpy 到环"，
        // 应稳定在个位数微秒。若它涨到接近一个缓冲周期（256 帧=5.3ms），
        // 说明临界区里混进了慢操作（日志、系统调用、页错误），必须先修它，
        // 否则任何并发保护都只是掩盖问题。
        if (gIODiag != NULL)
        {
            const uint64_t holdTicks = mach_absolute_time() - holdT0;
            if (holdTicks > __atomic_load_n(&gIODiag->maxHoldTicks, __ATOMIC_RELAXED))
                __atomic_store_n(&gIODiag->maxHoldTicks, holdTicks, __ATOMIC_RELAXED);
        }

        pthread_mutex_unlock(&gMixLock);
        __atomic_store_n(&gRTInCycle, 0u, __ATOMIC_RELAXED);
        return noErr;
    }

    // 其它操作（含 ProcessOutput）一律不处理：我们没向 HAL 声明它们。
    return noErr;
}

static OSStatus Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver,
                                      AudioObjectID inDeviceObjectID,
                                      UInt32 inClientID,
                                      UInt32 inOperationID,
                                      UInt32 inIOBufferFrameSize,
                                      const AudioServerPlugInIOCycleInfo* inIOCycleInfo)
{
    return noErr;
}

//==================================================================================================
#pragma mark 驱动接口表
//==================================================================================================

static AudioServerPlugInDriverInterface gDriverInterface =
{
    NULL,                                       // _reserved
    Driver_QueryInterface,
    Driver_AddRef,
    Driver_Release,
    Driver_Initialize,
    Driver_CreateDevice,
    Driver_DestroyDevice,
    Driver_AddDeviceClient,
    Driver_RemoveDeviceClient,
    Driver_PerformDeviceConfigurationChange,
    Driver_AbortDeviceConfigurationChange,
    Driver_HasProperty,
    Driver_IsPropertySettable,
    Driver_GetPropertyDataSize,
    Driver_GetPropertyData,
    Driver_SetPropertyData,
    Driver_StartIO,
    Driver_StopIO,
    Driver_GetZeroTimeStamp,
    Driver_WillDoIOOperation,
    Driver_BeginIOOperation,
    Driver_DoIOOperation,
    Driver_EndIOOperation
};

//==================================================================================================
#pragma mark CFPlugIn 工厂
//==================================================================================================

__attribute__((visibility("default")))
void* Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID)
{
    if (inRequestedTypeUUID == NULL) return NULL;
    if (!CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) return NULL;

    InitTimebase();
    EnsureStrings();

    // 关键：工厂返回值的两种约定都要满足。
    //   CFPlugIn 是 COM 风格：宿主通常按 IUnknownVTbl** 使用工厂返回值，
    //   即「解一次引用」拿到 vtable；但 Apple 的老样例直接返回 vtable 本身。
    //   把 _reserved（vtable 的第 0 项，宿主从不读取其语义）指向自身，
    //   于是：
    //     · 宿主按指针的指针用：(*ret) = _reserved = &gDriverInterface  → 命中 QueryInterface
    //     · 宿主按 vtable 用  ：ret->QueryInterface                    → 命中 QueryInterface
    //   两种读法都落到同一张表上。
    //   参照物：系统上能正常工作的 eqMac.driver，其 Create 返回值第一次解引用
    //   才拿到真正的 vtable（即指针的指针约定）；我们原来返回 vtable 本身，
    //   若宿主按 COM 约定解引用就会读到 _reserved 的旧值 NULL，静默跳过整个驱动。
    gDriverInterface._reserved = (void*)&gDriverInterface;

    return &gDriverInterface;
}
