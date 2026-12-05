/*
 * MacHeadSharedMemory.h
 * 驱动 ↔ 用户态 共享内存契约（P1）
 *
 * 布局：
 *   [Header 64B][Writer 64B][Reader 64B][data: capacityFrames × 2 × Float32]
 *
 * 三个区各自 64 字节对齐，避免读写指针落在同一条 cache line 上互相踩。
 * 驱动只写 Writer 区 + data，用户态只写 Reader 区，读写指针各自独占 →
 * 标准单生产者/单消费者（SPSC）无锁环，不需要任何互斥量。
 *
 * 注意：本文件必须同时被 HAL 驱动（跑在 root 的音频宿主进程里）
 * 和普通用户态工具 include，因此只能依赖 stdint.h，不能引入 CoreAudio。
 */

#ifndef MACHEAD_SHARED_MEMORY_H
#define MACHEAD_SHARED_MEMORY_H

#include <stdint.h>
#include <stddef.h>

// 共享内存载体：**文件映射**，不是 POSIX shm_open。
//
// 实测（macOS 15 / arm64）：shm_open 建出来的对象调用 ftruncate 一律返回 EINVAL，
// 于是对象永远是 0 字节，mmap 也跟着 EINVAL —— macOS 的 POSIX 共享内存不支持定长。
// 改用普通文件 + ftruncate + MAP_SHARED：跨进程共享行为一致，页缓存命中后不落盘，
// 256KB 的环对磁盘零压力。驱动以 root 创建并 fchmod 0666，用户态才能读写。
//
// 安全提示：/tmp 下 0666 的文件本机其他用户也能写（可注入假音频）。
// 单人 Mac 可接受；P5 做安装器时改为 /Library/Application Support/MacHead/ 下的 0700 目录。
#define kMacHeadShmPath     "/tmp/com.machead.audio.ring"
#define kMacHeadShmMagic    0x4D48524Du   // 'MHRM'
#define kMacHeadShmVersion  1u

// 环容量必须是 2 的幂：用位与取模，避免整数除法。
// 32768 帧 @48kHz ≈ 0.68 秒，足够吸收调度抖动；P3 做时钟补偿时再看是否需要放大。
#define kMacHeadRingFrames  32768u
#define kMacHeadChannels    2u

// 单个样本 Float32；一帧 = 左右声道
#define kMacHeadBytesPerFrame (kMacHeadChannels * sizeof(float))

#pragma mark 头部（创建时写一次，之后只读）

typedef struct
{
    uint32_t magic;             // kMacHeadShmMagic
    uint32_t version;           // kMacHeadShmVersion
    uint32_t sampleRate;        // 48000
    uint32_t channels;          // 2
    uint32_t bytesPerFrame;     // 8
    uint32_t capacityFrames;    // kMacHeadRingFrames
    uint64_t sessionId;         // 驱动每次初始化变化；reader 发现变化即重建本地状态
    uint64_t createHostTime;    // mach_absolute_time()，仅供诊断
    uint64_t driverPid;         // 宿主进程 pid：确认写端真的换了进程时用得上
    uint8_t  _reserved[16];
} MacHeadShmHeader;             // 64 字节

#pragma mark 写侧（驱动独占写）

typedef struct
{
    volatile uint64_t writeFrame;        // 累计已写入帧数（单调递增，永不回绕到 0）
    volatile uint64_t overrunFrames;     // 因环满被跳过的帧数
    volatile uint64_t lastWriteHostTime; // 最后一次写入的 host time
    volatile uint32_t ioCallbackCount;   // ProcessOutput 被调用次数（核心证据）
    volatile uint32_t ioRunning;         // StartIO 之后为 1
    volatile uint32_t maxIOBufferFrames; // 观察到最大的 IO 缓冲帧数
    volatile uint32_t startIOCount;
    volatile uint32_t stopIOCount;
    volatile uint32_t volumeBits;        // 当前音量的 Float32 位模式
    volatile uint32_t muted;             // 0/1
    volatile uint32_t emptyCallbacks;    // 回调了但 buffer 为 NULL 的次数（诊断）
    volatile uint32_t zeroPeriod;        // 零时间戳周期（帧）：恒 48000，与 IO 缓冲解耦（SDK 只要求 ≥ 10923）
    volatile uint32_t lastIOBufferFrames;// 最近一次 HAL 报上来的 IO 缓冲帧数（诊断）
} MacHeadShmWriter;             // 64 字节

#pragma mark 读侧（用户态独占写）

typedef struct
{
    volatile uint64_t readFrame;      // 累计已消费帧数
    volatile uint64_t underrunFrames; // 读的时候没数据可读的帧数
    volatile uint64_t readerPid;      // 谁在读（诊断：多个 reader 抢读会互相打架）
    volatile uint32_t readerAlive;    // 1 = 正在读
    volatile uint32_t _pad1;
    uint8_t  _cachePad[32];
} MacHeadShmReader;             // 64 字节

#pragma mark 整体

typedef struct
{
    MacHeadShmHeader header;
    MacHeadShmWriter writer;
    MacHeadShmReader reader;
    // data[i * channels + ch]：第 i 帧（按 capacityFrames 取模）的第 ch 声道
    float    data[];
} MacHeadSharedMemory;

#define kMacHeadShmPayloadSize \
    (sizeof(MacHeadSharedMemory) + (size_t)kMacHeadRingFrames * kMacHeadBytesPerFrame)

//==================================================================================================
#pragma mark 编译期约束
//==================================================================================================

// 用「数组长度为 1」的技巧做静态断言，C99 可用（驱动按 C 编译，不用 _Static_assert 更保险）
#define MH_STATIC_ASSERT(cond, msg) typedef char mh_static_assert_##msg[(cond) ? 1 : -1]

MH_STATIC_ASSERT(sizeof(MacHeadShmHeader) == 64, header_must_be_64);
MH_STATIC_ASSERT(sizeof(MacHeadShmWriter) == 64, writer_must_be_64);
MH_STATIC_ASSERT(sizeof(MacHeadShmReader) == 64, reader_must_be_64);
MH_STATIC_ASSERT((kMacHeadRingFrames & (kMacHeadRingFrames - 1)) == 0, ring_frames_power_of_two);

//==================================================================================================
#pragma mark 读写辅助
//==================================================================================================

// 以下为 static inline，驱动与工具都能用；不需要额外 .c

// 环内可用（未被消费）的帧数
static inline uint64_t mh_available(const MacHeadSharedMemory* shm)
{
    uint64_t w = __atomic_load_n(&((MacHeadSharedMemory*)shm)->writer.writeFrame, __ATOMIC_ACQUIRE);
    uint64_t r = __atomic_load_n(&((MacHeadSharedMemory*)shm)->reader.readFrame, __ATOMIC_ACQUIRE);
    if (w < r) return 0;      // 读指针跑到写指针前面 = 会话重置的瞬间，按空处理
    return w - r;
}

static inline uint64_t mh_free(const MacHeadSharedMemory* shm)
{
    uint64_t used = mh_available(shm);
    return used >= kMacHeadRingFrames ? 0 : (kMacHeadRingFrames - used);
}

// 写：把 interleaved Float32 样本塞进环。返回实际写入帧数。
//
// 满了就**整批丢弃新数据**（drop-new），绝不推进 writeFrame：
//   推进 writeFrame 会让 (writeFrame - readFrame) 永久大于容量，
//   于是之后每次判断都是"满"，环再也写不进去 —— 这是个死锁式的错误。
// 丢新数据的后果是"写端比读端快"，由 overrunFrames 暴露出来，
// 读端（转发引擎）看到积压过大会自己追到最新位置，这是 audio 场景的常规做法。
static inline uint32_t mh_write(MacHeadSharedMemory* shm, const float* src, uint32_t frames)
{
    if (shm == NULL || src == NULL || frames == 0) return 0;
    if (frames > kMacHeadRingFrames) return 0;   // 单次回调不可能，防御性返回

    uint64_t w = shm->writer.writeFrame;
    uint64_t r = __atomic_load_n(&shm->reader.readFrame, __ATOMIC_ACQUIRE);
    uint64_t used = (w >= r) ? (w - r) : 0;

    if (used + frames > kMacHeadRingFrames)
    {
        __atomic_add_fetch(&shm->writer.overrunFrames, frames, __ATOMIC_RELAXED);
        return 0;
    }

    const uint32_t ch = kMacHeadChannels;
    uint64_t base = w & (kMacHeadRingFrames - 1);
    uint32_t first = frames;
    if (base + frames > kMacHeadRingFrames) first = (uint32_t)(kMacHeadRingFrames - base);

    for (uint32_t i = 0; i < first; i++)
    {
        shm->data[(base + i) * ch + 0] = src[i * ch + 0];
        shm->data[(base + i) * ch + 1] = src[i * ch + 1];
    }
    for (uint32_t i = first; i < frames; i++)
    {
        shm->data[(base + i - kMacHeadRingFrames) * ch + 0] = src[i * ch + 0];
        shm->data[(base + i - kMacHeadRingFrames) * ch + 1] = src[i * ch + 1];
    }

    __atomic_store_n(&shm->writer.writeFrame, w + frames, __ATOMIC_RELEASE);
    return frames;
}

// 读：从环里取最多 frames 帧。返回实际读到的帧数（不足即欠载）。
static inline uint32_t mh_read(MacHeadSharedMemory* shm, float* dst, uint32_t frames)
{
    if (shm == NULL || dst == NULL || frames == 0) return 0;

    uint64_t r = shm->reader.readFrame;
    uint64_t w = __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE);
    uint64_t avail = w - r;
    if (avail == 0) return 0;
    if (avail < frames) frames = (uint32_t)avail;

    const uint32_t ch = kMacHeadChannels;
    uint64_t base = r & (kMacHeadRingFrames - 1);
    uint32_t first = frames;
    if (base + frames > kMacHeadRingFrames) first = (uint32_t)(kMacHeadRingFrames - base);

    for (uint32_t i = 0; i < first; i++)
    {
        dst[i * ch + 0] = shm->data[(base + i) * ch + 0];
        dst[i * ch + 1] = shm->data[(base + i) * ch + 1];
    }
    for (uint32_t i = first; i < frames; i++)
    {
        dst[i * ch + 0] = shm->data[(base + i - kMacHeadRingFrames) * ch + 0];
        dst[i * ch + 1] = shm->data[(base + i - kMacHeadRingFrames) * ch + 1];
    }

    __atomic_store_n(&shm->reader.readFrame, r + frames, __ATOMIC_RELEASE);
    return frames;
}

// 跳过：只推进读指针、不拷样本。用于丢弃积压，把播放延迟压回目标值。
//
// 为什么必须有它：环是**文件映射**，writeFrame / readFrame 跨进程存活。
// 上一次会话若留下积压（比如转发器在满环状态下被杀），下次启动会直接
// 继承这份积压，延迟永久变成 (积压 ÷ 采样率) 秒 —— 表现为「声音一直慢半拍」。
// 只动 reader 指针是安全的：mh_write 只会因此看到更多空闲空间，不会死锁。
static inline uint64_t mh_skip(MacHeadSharedMemory* shm, uint64_t frames)
{
    if (shm == NULL || frames == 0) return 0;

    uint64_t r = shm->reader.readFrame;
    uint64_t w = __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE);
    uint64_t avail = (w >= r) ? (w - r) : 0;
    if (frames > avail) frames = avail;

    __atomic_store_n(&shm->reader.readFrame, r + frames, __ATOMIC_RELEASE);
    return frames;
}

// 把读指针直接对齐到写指针（丢弃全部积压）。启动时调用：之前的音频已经过期。
static inline uint64_t mh_resync(MacHeadSharedMemory* shm)
{
    if (shm == NULL) return 0;
    uint64_t r = shm->reader.readFrame;
    uint64_t w = __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE);
    if (w <= r) return 0;
    __atomic_store_n(&shm->reader.readFrame, w, __ATOMIC_RELEASE);
    return w - r;
}

#endif /* MACHEAD_SHARED_MEMORY_H */
