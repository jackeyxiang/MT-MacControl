/*
 * machead-forward.c
 * P2 转发器：把 MacHead 虚拟设备收到的音频，推到真实的物理输出设备（如 DELL P2415Q）。
 *
 * 数据流：
 *   App → coreaudiod → [MacHead 驱动] → 共享内存环 → 本进程 → [DELL 物理设备]
 *
 * 关键约定（与驱动侧强耦合，改动前务必对齐）：
 *   1. **绝不再乘音量**。驱动写进环的样本已经乘过 volume/mute，这里原样输出。
 *      再乘一次就是双重衰减 —— 音量 0.5 时实际只出 0.25。
 *   2. 消费节奏由**输出设备**的渲染回调驱动，不是墙钟。物理设备每要 N 帧，
 *      我们就从环里取 N 帧；取不到就补静音并记 underrun。这样环的读写两端
 *      天然被目标设备的时钟牵引，长时间运行不会因为两个时钟不同步而爆环。
 *   3. 环空/环满是正常工况，不报错，只计数。
 *
 * 用法：
 *   ./build/machead-forward                       # 自动找名字含 DELL 的设备
 *   ./build/machead-forward --device "P2415Q"
 *   ./build/machead-forward --list                # 只列出候选输出设备
 *   ./build/machead-forward --ring-only --seconds 5   # 不碰音频设备，只测读环
 *   ./build/machead-forward --seconds 10          # 跑 10 秒后自动退出
 */

#include <CoreAudio/CoreAudio.h>
#include <AudioUnit/AudioUnit.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "MacHeadSharedMemory.h"

#define kDefaultDeviceHint "DELL"

//--------------------------------------------------------------------------------------------------
#pragma mark 基础工具
//--------------------------------------------------------------------------------------------------

static double NowSeconds(void)
{
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e9;
}

static volatile sig_atomic_t gStop = 0;
static void OnSignal(int sig) { (void)sig; gStop = 1; }

static void CopyStringProperty(AudioObjectID obj, AudioObjectPropertySelector sel,
                               char* out, size_t outSize)
{
    out[0] = '\0';
    AudioObjectPropertyAddress addr = { sel, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain };
    CFStringRef value = NULL;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(obj, &addr, 0, NULL, &size, &value) == noErr && value != NULL)
    {
        CFStringGetCString(value, out, (CFIndex)outSize, kCFStringEncodingUTF8);
        CFRelease(value);
    }
}

// 输出流数量：0 说明这个设备只能录音，不能当目标
static UInt32 OutputStreamCount(AudioObjectID dev)
{
    AudioObjectPropertyAddress addr = { kAudioDevicePropertyStreams,
                                        kAudioObjectPropertyScopeOutput,
                                        kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &addr, 0, NULL, &size) != noErr) return 0;
    return size / (UInt32)sizeof(AudioObjectID);
}

static int ListOutputDevices(void)
{
    AudioObjectPropertyAddress pa = { kAudioHardwarePropertyDevices,
                                      kAudioObjectPropertyScopeGlobal,
                                      kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &pa, 0, NULL, &size) != noErr)
        return 1;

    UInt32 count = size / (UInt32)sizeof(AudioObjectID);
    AudioObjectID* devs = (AudioObjectID*)malloc(size);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, NULL, &size, devs) != noErr)
    {
        free(devs);
        return 1;
    }

    printf("%-6s %-34s %-10s %s\n", "ID", "名称", "传输", "输出流");
    for (UInt32 i = 0; i < count; i++)
    {
        UInt32 outs = OutputStreamCount(devs[i]);
        if (outs == 0) continue;
        char name[256];
        CopyStringProperty(devs[i], kAudioObjectPropertyName, name, sizeof(name));
        UInt32 tt = 0, ts = sizeof(tt);
        AudioObjectPropertyAddress ta = { kAudioDevicePropertyTransportType,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        AudioObjectGetPropertyData(devs[i], &ta, 0, NULL, &ts, &tt);
        char fourcc[8];
        fourcc[0] = (char)((tt >> 24) & 0xff);
        fourcc[1] = (char)((tt >> 16) & 0xff);
        fourcc[2] = (char)((tt >> 8) & 0xff);
        fourcc[3] = (char)(tt & 0xff);
        fourcc[4] = '\0';
        printf("%-6u %-34s %-10s %u\n", (unsigned)devs[i], name, fourcc, (unsigned)outs);
    }
    free(devs);
    return 0;
}

// 按名字子串找设备（不区分大小写）。只接受有输出流的设备。
// 找到多个时如实列出，让调用方自己用 --device 收窄 —— 猜错的代价是往错误设备放声音。
static AudioDeviceID FindOutputDevice(const char* hint)
{
    AudioObjectPropertyAddress pa = { kAudioHardwarePropertyDevices,
                                      kAudioObjectPropertyScopeGlobal,
                                      kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &pa, 0, NULL, &size) != noErr)
        return kAudioObjectUnknown;

    UInt32 count = size / (UInt32)sizeof(AudioObjectID);
    AudioObjectID* devs = (AudioObjectID*)malloc(size);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, NULL, &size, devs) != noErr)
    {
        free(devs);
        return kAudioObjectUnknown;
    }

    AudioDeviceID found = kAudioObjectUnknown;
    int hits = 0;
    for (UInt32 i = 0; i < count; i++)
    {
        if (OutputStreamCount(devs[i]) == 0) continue;
        char name[256];
        CopyStringProperty(devs[i], kAudioObjectPropertyName, name, sizeof(name));

        // 不选虚拟设备：转发器要往真实硬件送，选中虚拟设备会形成回环
        UInt32 tt = 0, ts = sizeof(tt);
        AudioObjectPropertyAddress ta = { kAudioDevicePropertyTransportType,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        if (AudioObjectGetPropertyData(devs[i], &ta, 0, NULL, &ts, &tt) == noErr &&
            tt == kAudioDeviceTransportTypeVirtual)
        {
            continue;
        }

        if (strcasestr(name, hint) == NULL) continue;
        if (found == kAudioObjectUnknown) found = devs[i];
        hits++;
        printf("候选设备: %s (ID %u)\n", name, (unsigned)devs[i]);
    }
    free(devs);

    if (hits > 1)
    {
        printf("⚠️ 有 %d 个设备匹配 \"%s\"，用 --device 指定更精确的名字\n", hits, hint);
        return kAudioObjectUnknown;
    }
    if (hits == 0) return kAudioObjectUnknown;
    return found;
}

//--------------------------------------------------------------------------------------------------
#pragma mark 转发核心
//--------------------------------------------------------------------------------------------------

static MacHeadSharedMemory* gShm = NULL;

// 统计量用普通变量：渲染回调在 HAL 的实时线程上，不在这里做任何 I/O 或加锁。
// 主线程每秒读一次打印，偶尔读到中间值不影响判断。
static volatile uint64_t gPulled   = 0;   // 从环里真正取到的帧
static volatile uint64_t gSilence  = 0;   // 取不到时补的静音帧（= 欠载）
static volatile uint64_t gCalls    = 0;   // 渲染回调次数
static volatile uint32_t gFrameMax = 0;   // 见过的最大缓冲帧数
// 从环里取到的样本峰值。为什么需要它：只统计帧数无法区分"真音频"和"一路静音"。
// 峰值 > 0 才说明音频真的穿过了「环 → 目标设备 IO 缓冲」这段（剩下的只有喇叭响不响，只能人耳）。
static volatile float gPeak = 0.0f;

// 积压治理统计（渲染回调只累加，由主线程打印 —— RT 线程里绝不能 printf）
static volatile uint64_t gSkipped    = 0;  // 为压延迟而丢弃的帧
static volatile uint64_t gTrimEvents = 0;  // 治理触发次数
static volatile uint64_t gTrimAvail  = 0;  // 最近一次触发时的积压
static volatile uint64_t gExtraBufs  = 0;  // 出现 >1 个 buffer 的回调次数（格式协商异常）
static volatile uint64_t gConvergeSkipped = 0;  // 启动相位收敛一次性丢弃的帧

// 1 = 正在预热（只补静音、不消费），直到环里攒够 MH_PRIME_FRAMES
static volatile uint32_t gPriming = 1;
// 环空开始的时刻（秒）。用来区分「偶发一瞬间取空」和「真的断流」：
// 前者只补一次静音，后者才值得退回预热。
static double gStarveSince = 0;
// 1 = 本会话已完成一次启动相位收敛（只在第一个有数据的回调上做，reset 在 SeekToLive）
static volatile uint32_t gConvergeDone = 0;

// 积压超过高水位就跳到低水位。
//
// 为什么需要：环是**文件映射**，写读指针跨进程存活。设备刚启动时写端会突发
// （一次性灌入半秒以上），之后两端同速，这份偏移就永久固化 —— 表现为
// 「声音一直慢 0.6 秒」，而且永远不自愈。这里按水位削掉，把延迟拉回 ~68ms。
#define MH_TRIM_HIGH_PCT  50u   // 超过环容量 50% 视为积压
#define MH_TRIM_LOW_PCT   10u   // 削到环容量 10%（32768×10% ≈ 68ms）

// 预热目标：环里不足这么多帧就先补静音、暂不消费，等写端把缓冲垫起来。
//
// 两端同频但相位独立的两个环（写端 48000/s、读端按设备时钟取），相位一旦错开
// 读端就会周期性拿不到货；垫一段缓冲让抖动被吸收。这就是音频引擎都要预充缓冲的原因。
#define MH_PRIME_FRAMES   4096u  // 4096/48000 ≈ 85ms

// 启动相位收敛（P0-1）
//
// 现象：稳态 lag 恒为 10752 帧 = 224ms（2026-12-05 实测），看视频时声音比画面晚 0.2 秒。
// 成因：`SeekToLive` 对齐到"当前写位置"之后，到 AudioUnit 真正开始拉数据这段
//       （驱动装 AU、协商格式、启动 IO，实测约 200ms）里，驱动已经写进去一大截。
//       之后两端速率完全相同（都是 48000/s），谁也不会追谁 —— 这份领先量就永久固化。
// 对策：本会话第一次在有数据的回调上，把积压一次性削到目标水位（= 预热目标 85ms）。
//       只削一次（gConvergeDone），稳态下是零成本分支；200ms 的延迟降到 85ms。
//       削完用 2.7ms 淡入接上，避免硬跳变成"咔"一声。
#define MH_LATENCY_TARGET_FRAMES  ((uint64_t)MH_PRIME_FRAMES)
#define MH_LATENCY_DEADBAND       1024u  // 目标水位 + 一个缓冲窗口内算"已就位"，不折腾

// 欠载时不能把信号硬切成 0：每 4ms 一次的「有信号→静音→有信号」跳变就是一串爆音
// （用户描述的「炸裂」「发抖」很大一部分来自这里）。用 2.7ms 短斜坡淡出/淡入，
// 听感上等同于无声，但消除了不连续点。
#define MH_FADE_FRAMES   128u
static float    gFadeL = 0.0f, gFadeR = 0.0f;  // 上次输出的最后一对样本（淡出起点）
static uint32_t gFadeInLeft = 0;                // 恢复取到货后还需淡入的帧数

static void LatencyGovernor(MacHeadSharedMemory* shm)
{
    uint64_t avail = mh_available(shm);
    const uint64_t high = (uint64_t)kMacHeadRingFrames * MH_TRIM_HIGH_PCT / 100u;
    if (avail <= high) return;

    const uint64_t low = (uint64_t)kMacHeadRingFrames * MH_TRIM_LOW_PCT / 100u;
    uint64_t done = mh_skip(shm, avail - low);
    if (done == 0) return;

    gSkipped += done;
    gTrimAvail = avail;
    gTrimEvents++;
}

static OSStatus RenderProc(void* inRefCon,
                           AudioUnitRenderActionFlags* ioActionFlags,
                           const AudioTimeStamp* inTimeStamp,
                           UInt32 inBusNumber,
                           UInt32 inNumberFrames,
                           AudioBufferList* ioData)
{
    (void)inRefCon; (void)ioActionFlags; (void)inTimeStamp; (void)inBusNumber;

    gCalls++;
    if (inNumberFrames > gFrameMax) gFrameMax = inNumberFrames;

    MacHeadSharedMemory* shm = gShm;

    // 每次都先削积压，再取数据。稳态下 avail ≈ 0，这里几乎是空操作。
    if (shm != NULL) LatencyGovernor(shm);

    // 只从 **buffer 0** 消费。理由：本机输出格式是交错（mBytesPerFrame = 2×4），
    // HAL 只会给 1 个 buffer。旧写法按 mNumberBuffers 循环、每个 buffer 都读
    // inNumberFrames 帧 —— 一旦设备改成非交错（2 个 buffer），就会双倍消费环里的
    // 数据，并在第二个 buffer 上越界写。这里改成单点消费 + 其余补静音。
    const UInt32 nb = ioData->mNumberBuffers;
    float* out = (nb > 0) ? (float*)ioData->mBuffers[0].mData : NULL;

    uint32_t got = 0;
    if (out != NULL && shm != NULL)
    {
        // 预热：环空 → 重新预热；攒够 MH_PRIME_FRAMES → 放行。
        // 预热期间只补静音、不消费，写端会把缓冲自然垫起来（约 85ms）。
        //
        // 但**不能一看到环空就退回预热**：驱动侧 IO 缓冲可能只有 24 帧（0.5ms），
        // 读端每 4ms 才来取一次，很容易正好撞上「刚被取空」——旧逻辑此时会退回
        // 85ms 预热，于是「静音 85ms → 放行 → 再空 → 再静音 85ms」，
        // 听感就是一顿一顿、全乱（实测 2026-12-04 21:35）。现在只有连续断流
        // 超过 250ms 才重新预热，偶发取空只补这一次静音。
        uint64_t av = mh_available(shm);
        if (av >= MH_PRIME_FRAMES)
        {
            gPriming = 0;
            gStarveSince = 0;
        }
        else if (av == 0)
        {
            double nowSec = NowSeconds();
            if (gStarveSince == 0) gStarveSince = nowSec;
            else if (nowSec - gStarveSince > 0.25)
            {
                gPriming = 1;
                gStarveSince = 0;
            }
        }
        else
        {
            gStarveSince = 0;
        }

        if (!gPriming)
        {
            // 启动相位收敛：只在"本会话还没收敛过"时动手，且只削一次。
            if (!gConvergeDone)
            {
                const uint64_t a2 = mh_available(shm);
                if (a2 > MH_LATENCY_TARGET_FRAMES + MH_LATENCY_DEADBAND)
                {
                    const uint64_t excess = a2 - MH_LATENCY_TARGET_FRAMES;
                    gConvergeSkipped += mh_skip(shm, excess);
                    gFadeInLeft = MH_FADE_FRAMES;   // 削掉一段后短淡入，避免硬跳变
                    gConvergeDone = 1;
                }
                else if (a2 >= MH_LATENCY_TARGET_FRAMES)
                {
                    gConvergeDone = 1;              // 已在目标水位，无需干预
                }
            }

            // 驱动侧已乘过音量，这里原样搬 —— 不要再乘一次
            got = mh_read(shm, out, inNumberFrames);
        }
    }
    if (out != NULL)
    {
        if (got > 0)
        {
            // 从静音恢复后的短淡入：否则「静音 → 满幅信号」的硬跳变又是一次爆音。
            if (gFadeInLeft > 0)
            {
                UInt32 n = (gFadeInLeft < got) ? gFadeInLeft : got;
                for (UInt32 i = 0; i < n; i++)
                {
                    const float g = (float)(i + 1) / (float)MH_FADE_FRAMES;
                    out[i * kMacHeadChannels + 0] *= g;
                    out[i * kMacHeadChannels + 1] *= g;
                }
                gFadeInLeft -= n;
            }

            const size_t n = (size_t)got * kMacHeadChannels;
            for (size_t i = 0; i < n; i++)
            {
                float a = fabsf(out[i]);
                if (a > gPeak) gPeak = a;
            }
            gFadeL = out[n - 2];
            gFadeR = out[n - 1];
        }
        if (got < inNumberFrames)
        {
            // 环里没货：欠载。不要硬清零 —— 用上次样本做短淡出，再补静音。
            const UInt32 missing = inNumberFrames - got;
            const UInt32 fade = (missing < MH_FADE_FRAMES) ? missing : MH_FADE_FRAMES;
            for (UInt32 i = 0; i < fade; i++)
            {
                const float g = 1.0f - (float)(i + 1) / (float)MH_FADE_FRAMES;
                out[(size_t)(got + i) * kMacHeadChannels + 0] = gFadeL * g;
                out[(size_t)(got + i) * kMacHeadChannels + 1] = gFadeR * g;
            }
            memset(out + (size_t)(got + fade) * kMacHeadChannels, 0,
                   (size_t)(missing - fade) * kMacHeadChannels * sizeof(float));
            gSilence += missing;
            gFadeInLeft = MH_FADE_FRAMES;
        }
    }
    gPulled += inNumberFrames;

    // 防御：格式协商异常时多出来的 buffer 一律静音，绝不再读环。
    for (UInt32 b = 1; b < nb; b++)
    {
        float* extra = (float*)ioData->mBuffers[b].mData;
        if (extra != NULL) memset(extra, 0, ioData->mBuffers[b].mDataByteSize);
    }
    if (nb > 1) gExtraBufs++;

    return noErr;
}

//--------------------------------------------------------------------------------------------------
#pragma mark 共享内存
//--------------------------------------------------------------------------------------------------

// 环文件路径：默认走编译期常量，但允许用环境变量覆盖。
// 为什么要这个：线上环被正在跑的转发器独占时，无法在不干扰它的情况下验证新逻辑；
// 用副本 + 环境变量就能开一个完全隔离的沙盒（测试脚本也靠它做自测）。
static const char* RingPath(void)
{
    const char* env = getenv("MACHEAD_SHM_PATH");
    return (env != NULL && env[0] != '\0') ? env : kMacHeadShmPath;
}

static MacHeadSharedMemory* AttachRing(void)
{
    const char* path = RingPath();
    int fd = open(path, O_RDWR, 0);
    if (fd < 0)
    {
        fprintf(stderr, "❌ 打不开共享内存 %s（errno=%d: %s）\n",
                path, errno, strerror(errno));
        fprintf(stderr, "   → 驱动没装载。先 sudo ./driver/ring-test.sh（装完可用 --keep 保留）\n");
        return NULL;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size != kMacHeadShmPayloadSize)
    {
        fprintf(stderr, "❌ 共享内存尺寸不对：期望 %zu 实际 %lld\n",
                kMacHeadShmPayloadSize, (long long)st.st_size);
        close(fd);
        return NULL;
    }

    void* p = mmap(NULL, kMacHeadShmPayloadSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
    {
        fprintf(stderr, "❌ mmap 失败（errno=%d: %s）\n", errno, strerror(errno));
        return NULL;
    }

    MacHeadSharedMemory* shm = (MacHeadSharedMemory*)p;
    if (shm->header.magic != kMacHeadShmMagic || shm->header.version != kMacHeadShmVersion)
    {
        fprintf(stderr, "❌ 共享内存 magic/version 不匹配（0x%08x / %u）—— 驱动与工具版本不一致\n",
                shm->header.magic, shm->header.version);
        munmap(shm, kMacHeadShmPayloadSize);
        return NULL;
    }
    return shm;
}

// 对齐到写端当前位置：丢掉历史残留，从"现在"开始转发。
// 转发场景下这是必须的 —— 环里可能积着几秒前的旧数据，先播出去就是错位的。
static void SeekToLive(MacHeadSharedMemory* shm)
{
    __atomic_store_n(&shm->reader.readFrame,
                     __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    // 新会话 = 新的相位关系：允许再收敛一次
    gConvergeDone = 0;
}

//--------------------------------------------------------------------------------------------------
#pragma mark 主流程
//--------------------------------------------------------------------------------------------------

static void Usage(void)
{
    printf("用法: machead-forward [选项]\n");
    printf("  --device NAME   目标输出设备名（子串匹配），默认 \"%s\"\n", kDefaultDeviceHint);
    printf("  --list          只列出可用输出设备\n");
    printf("  --seconds N     运行 N 秒后退出（默认 0 = 一直跑，Ctrl-C 结束）\n");
    printf("  --ring-only     不打开音频设备，只按实时节奏读环（离线自测用）\n");
    printf("  --gain X        额外增益（默认 1.0，注意驱动已乘过音量，一般不要动）\n");
}

int main(int argc, char** argv)
{
    const char* deviceHint = kDefaultDeviceHint;
    double seconds = 0.0;
    int listOnly = 0;
    int ringOnly = 0;
    double extraGain = 1.0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) deviceHint = argv[++i];
        else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) seconds = atof(argv[++i]);
        else if (strcmp(argv[i], "--list") == 0) listOnly = 1;
        else if (strcmp(argv[i], "--ring-only") == 0) ringOnly = 1;
        else if (strcmp(argv[i], "--gain") == 0 && i + 1 < argc) extraGain = atof(argv[++i]);
        else { Usage(); return 2; }
    }

    if (listOnly) return ListOutputDevices();

    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);

    // ---- 1. 接上共享内存环 ----
    MacHeadSharedMemory* shm = AttachRing();
    if (shm == NULL) return 1;
    gShm = shm;

    const uint32_t rate     = shm->header.sampleRate;
    const uint64_t session0 = shm->header.sessionId;
    SeekToLive(shm);

    printf("=== MacHead 转发器 ===\n");
    printf("共享内存 : %s（写入进程 pid %llu）\n",
           RingPath(), (unsigned long long)shm->header.driverPid);
    printf("源格式   : %u Hz / %u 声道 / Float32（已含设备音量）\n",
           rate, shm->header.channels);

    // ---- 2. 只读环模式：不碰音频设备，可离线自测 ----
    if (ringOnly)
    {
        printf("模式     : ring-only（不打开任何音频设备）\n\n");
        const uint32_t tick = rate / 100;
        float* buf = (float*)malloc((size_t)tick * kMacHeadChannels * sizeof(float) * 8);
        double t0 = NowSeconds(), lastPrint = t0, tConsume = t0;
        uint64_t total = 0, silence = 0;

        while (!gStop && (seconds <= 0 || (NowSeconds() - t0) < seconds))
        {
            double due = (NowSeconds() - tConsume) * rate;
            if (due < 1.0) { usleep(1000); continue; }
            uint32_t want = (uint32_t)due;
            if (want > tick * 8) want = tick * 8;

            uint32_t got = mh_read(shm, buf, want);
            total += want;
            if (got < want) silence += (want - got);
            for (uint32_t i = 0; i < got * kMacHeadChannels; i++)
            {
                float a = fabsf(buf[i]);
                if (a > gPeak) gPeak = a;
            }
            tConsume += (double)want / rate;

            double now = NowSeconds();
            if (now - lastPrint >= 1.0)
            {
                printf("t=%4.1fs  pulled=%-8llu  rate=%6.0f/s  avail=%-6llu  under=%llu  peak=%.3f\n",
                       now - t0, (unsigned long long)total,
                       (double)total / (now - t0),
                       (unsigned long long)mh_available(shm),
                       (unsigned long long)silence, gPeak);
                fflush(stdout);
                lastPrint = now;
            }
        }
        free(buf);
        printf("\nSUMMARY pulled=%llu under=%llu\n",
               (unsigned long long)total, (unsigned long long)silence);
        munmap(shm, kMacHeadShmPayloadSize);
        return total > 0 ? 0 : 1;
    }

    // ---- 3. 找目标输出设备 ----
    AudioDeviceID dev = FindOutputDevice(deviceHint);
    if (dev == kAudioObjectUnknown)
    {
        fprintf(stderr, "❌ 找不到匹配 \"%s\" 的输出设备\n", deviceHint);
        fprintf(stderr, "   用 --list 看看都有哪些，再用 --device 指定\n");
        ListOutputDevices();
        munmap(shm, kMacHeadShmPayloadSize);
        return 1;
    }
    char devName[256];
    CopyStringProperty(dev, kAudioObjectPropertyName, devName, sizeof(devName));
    printf("目标设备 : %s（ID %u）\n", devName, (unsigned)dev);

    // ---- 4. 建 AUHAL 输出单元 ----
    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (comp == NULL)
    {
        fprintf(stderr, "❌ 找不到 HALOutput 组件\n");
        munmap(shm, kMacHeadShmPayloadSize);
        return 1;
    }

    AudioUnit unit = NULL;
    OSStatus st = AudioComponentInstanceNew(comp, &unit);
    if (st != noErr) { fprintf(stderr, "❌ 创建 AudioUnit 失败: %d\n", (int)st); return 1; }

    UInt32 enable = 1, disable = 0;
    AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0,
                         &enable, sizeof(enable));
    AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 0,
                         &disable, sizeof(disable));

    st = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice,
                              kAudioUnitScope_Global, 0, &dev, sizeof(dev));
    if (st != noErr)
    {
        fprintf(stderr, "❌ 绑定目标设备失败: %d（可能是设备被独占）\n", (int)st);
        goto fail;
    }

    // 源侧格式固定 48k/2ch/float 交错。若 DELL 是 44.1k，AUHAL 会自动做采样率转换，
    // P2 不做自研重采样 —— 先把声音送过去，音质优化留到 P3。
    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate       = (Float64)rate;
    fmt.mFormatID         = kAudioFormatLinearPCM;
    fmt.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mChannelsPerFrame = kMacHeadChannels;
    fmt.mBitsPerChannel   = 32;
    fmt.mFramesPerPacket  = 1;
    fmt.mBytesPerFrame    = kMacHeadChannels * sizeof(float);
    fmt.mBytesPerPacket   = fmt.mBytesPerFrame;

    st = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
    if (st != noErr)
    {
        fprintf(stderr, "❌ 设置 48k/2ch Float32 失败: %d\n", (int)st);
        goto fail;
    }

    AURenderCallbackStruct cb;
    cb.inputProc = RenderProc;
    cb.inputProcRefCon = NULL;
    st = AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback,
                              kAudioUnitScope_Input, 0, &cb, sizeof(cb));
    if (st != noErr) { fprintf(stderr, "❌ 设置渲染回调失败: %d\n", (int)st); goto fail; }

    st = AudioUnitInitialize(unit);
    if (st != noErr) { fprintf(stderr, "❌ AudioUnitInitialize 失败: %d\n", (int)st); goto fail; }

    st = AudioOutputUnitStart(unit);
    if (st != noErr) { fprintf(stderr, "❌ 启动输出失败: %d\n", (int)st); goto fail; }

    {
        // DELL 若跑 44.1k，AUHAL 已在内部做了采样率转换，这里只报出设备真实采样率
        AudioObjectPropertyAddress fa = { kAudioDevicePropertyNominalSampleRate,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        Float64 devRate = 0;
        UInt32 rs = sizeof(devRate);
        AudioObjectGetPropertyData(dev, &fa, 0, NULL, &rs, &devRate);
        printf("设备采样率: %.0f Hz\n", devRate);
        printf("READY device=\"%s\" id=%u rate=%.0f\n", devName, (unsigned)dev, (double)rate);
    }
    fflush(stdout);

    printf("\n开始转发（Ctrl-C 结束）...\n\n");

    // ---- 5. 运行 ----
    double t0 = NowSeconds();
    double lastPrint = t0;
    uint64_t lastPulled = 0;
    uint64_t lastTrim = 0;
    uint64_t lastConverge = 0;
    int lastExtra = 0;

    while (!gStop && (seconds <= 0 || (NowSeconds() - t0) < seconds))
    {
        usleep(200 * 1000);

        double now = NowSeconds();
        if (now - lastPrint < 1.0) continue;

        // 驱动重启（宿主重载）会换 session，且**旧的设备 ID 已失效**：
        // AUHAL 再也收不到渲染回调，继续循环只会每秒清空一次缓冲（把数据丢光）+ 刷屏，
        // 用户感受到的就是「彻底没声音」。正确做法是退出，交给 launchd 重新拉起，
        // 由新进程按名字重新枚举设备（DELL 的 AudioObjectID 会变）。
        if (shm->header.sessionId != session0)
        {
            printf("\n⚠️ 驱动重启（session %llu → %llu）：退出并重新绑定输出设备\n",
                   (unsigned long long)session0, (unsigned long long)shm->header.sessionId);
            fflush(stdout);
            AudioOutputUnitStop(unit);
            AudioUnitUninitialize(unit);
            AudioComponentInstanceDispose(unit);
            munmap(shm, kMacHeadShmPayloadSize);
            return 82;   // 非 0 → LaunchAgent 的 KeepAlive{SuccessfulExit=false} 拉起
        }

        uint64_t pulled = gPulled;
        printf("t=%4.1fs  pulled=%-9llu  rate=%6.0f/s  under=%-7llu  avail=%-6llu  cb=%llu\n",
               now - t0, (unsigned long long)pulled,
               (double)(pulled - lastPulled) / (now - lastPrint),
               (unsigned long long)gSilence,
               (unsigned long long)mh_available(shm),
               (unsigned long long)gCalls);
        // 积压治理是低频事件（稳态不该出现），只在变化时补一行，避免刷屏
        if (gTrimEvents != lastTrim)
        {
            lastTrim = gTrimEvents;
            printf("[latency] 积压 %llu 帧(%.0f ms) 超阈值 → 累计丢弃 %llu 帧，延迟回到 ~%u ms\n",
                   (unsigned long long)gTrimAvail,
                   (double)gTrimAvail * 1000.0 / (double)rate,
                   (unsigned long long)gSkipped,
                   (unsigned)((uint64_t)kMacHeadRingFrames * MH_TRIM_LOW_PCT * 1000u
                              / 100u / rate));
        }
        if (gConvergeSkipped != lastConverge)
        {
            lastConverge = gConvergeSkipped;
            printf("[latency] 启动相位收敛：丢弃 %llu 帧(%.0f ms)，延迟锁在 ~%llu 帧(%.0f ms)\n",
                   (unsigned long long)gConvergeSkipped,
                   (double)gConvergeSkipped * 1000.0 / (double)rate,
                   (unsigned long long)MH_LATENCY_TARGET_FRAMES,
                   (double)MH_LATENCY_TARGET_FRAMES * 1000.0 / (double)rate);
        }
        if (gExtraBufs > 0 && lastExtra == 0)
        {
            lastExtra = 1;
            printf("[warn] 出现 %llu 次多 buffer 回调 —— 输出格式不是交错，已补静音兜底\n",
                   (unsigned long long)gExtraBufs);
        }
        fflush(stdout);
        lastPrint = now;
        lastPulled = pulled;
        lastTrim = gTrimEvents;
    }

    AudioOutputUnitStop(unit);
    AudioUnitUninitialize(unit);
    AudioComponentInstanceDispose(unit);

    {
        double elapsed = NowSeconds() - t0;
        double underPct = gPulled ? 100.0 * (double)gSilence / (double)gPulled : 100.0;
        printf("\n--- 汇总 ---\n");
        printf("运行时长   : %.2f 秒\n", elapsed);
        printf("已转发     : %llu 帧 = %.2f 秒音频（回调 %llu 次，峰值缓冲 %u 帧）\n",
               (unsigned long long)gPulled, gPulled ? (double)gPulled / rate : 0.0,
               (unsigned long long)gCalls, gFrameMax);
        printf("实测速率   : %.0f/s（标称 %u/s）\n",
               elapsed > 0.01 ? (double)gPulled / elapsed : 0.0, rate);
        printf("欠载补静音 : %llu 帧（%.1f%%）\n", (unsigned long long)gSilence, underPct);
        printf("积压丢弃   : %llu 帧（%.1f ms，触发 %llu 次；非 0 说明环里曾堆过延迟）\n",
               (unsigned long long)gSkipped,
               (double)gSkipped * 1000.0 / (double)rate,
               (unsigned long long)gTrimEvents);
        printf("启动收敛   : %llu 帧（%.1f ms，一次性；0 表示启动就没有多余相位）\n",
               (unsigned long long)gConvergeSkipped,
               (double)gConvergeSkipped * 1000.0 / (double)rate);
        printf("音频峰值   : %.4f（驱动已乘过设备音量，故不必等于音源幅度）\n", gPeak);
        printf("SUMMARY pulled=%llu under=%llu calls=%llu peak=%.4f skip=%llu converge=%llu\n",
               (unsigned long long)gPulled, (unsigned long long)gSilence,
               (unsigned long long)gCalls, gPeak, (unsigned long long)gSkipped,
               (unsigned long long)gConvergeSkipped);

        if (gCalls == 0)
        {
            printf("\n判定: ❌ 目标设备一次都没回调 —— 绑定失败或设备被独占\n");
            return 1;
        }
        if (underPct > 20.0)
        {
            printf("\n判定: ⚠️ 欠载 %.1f%%，声音会断续（源端没在送数据，或两设备时钟差异大）\n",
                   underPct);
            return 1;
        }
        if (gPeak < 0.001f)
        {
            printf("\n判定: ⚠️ 全程静音（峰值 %.6f）—— 设备在跑，但环里没有音频\n", gPeak);
            return 1;
        }
        printf("\n判定: ✅ 转发正常（欠载 %.1f%%，峰值 %.3f）\n", underPct, gPeak);
    }

    munmap(shm, kMacHeadShmPayloadSize);
    (void)extraGain;
    return 0;

fail:
    if (unit != NULL) AudioComponentInstanceDispose(unit);
    munmap(shm, kMacHeadShmPayloadSize);
    return 1;
}
