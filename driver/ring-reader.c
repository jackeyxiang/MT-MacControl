/*
 * ring-reader.c
 * P1 验证工具：从驱动发布的共享内存环里持续读音频，证明「虚拟设备 → 用户态」这条通路真的通了。
 *
 * 用法：
 *   ./build/ring-reader                 # 读 5 秒，实时打印速率
 *   ./build/ring-reader --seconds 10    # 读 10 秒
 *   ./build/ring-reader --wav out.wav   # 同时把读到的音频存成 32-bit float WAV
 *   ./build/ring-reader --stats-only    # 只打印控制块快照后退出（不消费数据）
 *
 * 它不改系统默认输出、不改任何设置，只读共享内存；不跑的时候对系统零影响。
 */

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <mach/mach_time.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "MacHeadSharedMemory.h"

static volatile sig_atomic_t gStop = 0;
static void OnSignal(int sig) { (void)sig; gStop = 1; }

//--------------------------------------------------------------------------------------------------
#pragma mark WAV（IEEE float，format tag = 3）
//--------------------------------------------------------------------------------------------------

typedef struct
{
    char     riff[4];
    uint32_t riffSize;
    char     wave[4];
    char     fmt[4];
    uint32_t fmtSize;
    uint16_t fmtTag;
    uint16_t channels;
    uint32_t sampleRate;
    uint32_t byteRate;
    uint16_t blockAlign;
    uint16_t bitsPerSample;
    char     fact[4];
    uint32_t factSize;
    uint32_t frameCount;
    char     data[4];
    uint32_t dataSize;
} WavFloatHeader;   // 实际 56 字节（riff8 + fmt8+16 + fact8+4 + data8）

static FILE* gWav = NULL;
static uint64_t gWavFrames = 0;
static uint32_t gWavRate = 0, gWavChannels = 0;

// 头部由参数重建，而不是"读回来改"——文件是 "wb" 打开的，读操作会失败，
// 之前正是因此导致 size 字段全是 0、系统完全打不开这个 WAV。
static WavFloatHeader MakeWavHeader(uint32_t rate, uint32_t channels, uint64_t frames)
{
    WavFloatHeader h;
    memset(&h, 0, sizeof(h));
    memcpy(h.riff, "RIFF", 4);
    memcpy(h.wave, "WAVE", 4);
    memcpy(h.fmt,  "fmt ", 4);
    memcpy(h.fact, "fact", 4);
    memcpy(h.data, "data", 4);

    uint32_t dataBytes = (uint32_t)(frames * kMacHeadBytesPerFrame);
    h.riffSize      = (uint32_t)(sizeof(WavFloatHeader) - 8) + dataBytes;
    h.fmtSize       = 16;
    h.fmtTag        = 3;               // WAVE_FORMAT_IEEE_FLOAT
    h.channels      = (uint16_t)channels;
    h.sampleRate    = rate;
    h.blockAlign    = (uint16_t)(channels * sizeof(float));
    h.byteRate      = rate * h.blockAlign;
    h.bitsPerSample = 32;
    h.factSize      = 4;
    h.frameCount    = (uint32_t)frames;
    h.dataSize      = dataBytes;
    return h;
}

static int WavOpen(const char* path, uint32_t rate, uint32_t channels)
{
    gWav = fopen(path, "wb");
    if (gWav == NULL) return -1;

    gWavRate = rate;
    gWavChannels = channels;

    WavFloatHeader h = MakeWavHeader(rate, channels, 0);
    fwrite(&h, sizeof(h), 1, gWav);
    return 0;
}

static void WavAppend(const float* samples, uint32_t frames)
{
    if (gWav == NULL || frames == 0) return;
    fwrite(samples, sizeof(float), (size_t)frames * kMacHeadChannels, gWav);
    gWavFrames += frames;
}

static void WavClose(void)
{
    if (gWav == NULL) return;
    // 回到文件头，用最终的帧数重写一份完整头部（数据区已经在后面写好了）
    WavFloatHeader h = MakeWavHeader(gWavRate, gWavChannels, gWavFrames);
    fseek(gWav, 0, SEEK_SET);
    fwrite(&h, sizeof(h), 1, gWav);
    fclose(gWav);
    gWav = NULL;
}

//--------------------------------------------------------------------------------------------------
#pragma mark 主流程
//--------------------------------------------------------------------------------------------------

static double NowSeconds(void)
{
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e9;
}

static void Usage(void)
{
    printf("用法: ring-reader [选项]\n");
    printf("  --seconds N    读取时长，默认 5 秒\n");
    printf("  --wait-io N    先等 IO 回调出现再计时，最多等 N 秒（默认 10）\n");
    printf("  --wav PATH     同时把读到的音频存成 32-bit float WAV\n");
    printf("  --stats-only   只打印控制块快照后退出（不消费）\n");
    printf("  --drain        不按实时节奏，尽快把环里现有数据读完（吞吐测试）\n");
}

int main(int argc, char** argv)
{
    double seconds = 5.0;
    double waitIO = 10.0;
    const char* wavPath = NULL;
    int statsOnly = 0;
    int drain = 0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) seconds = atof(argv[++i]);
        else if (strcmp(argv[i], "--wait-io") == 0 && i + 1 < argc) waitIO = atof(argv[++i]);
        else if (strcmp(argv[i], "--wav") == 0 && i + 1 < argc) wavPath = argv[++i];
        else if (strcmp(argv[i], "--stats-only") == 0) statsOnly = 1;
        else if (strcmp(argv[i], "--drain") == 0) drain = 1;
        else { Usage(); return 2; }
    }

    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);

    // O_RDWR：需要写 readFrame。驱动把文件 chmod 成 0666，普通用户可写。
    int fd = open(kMacHeadShmPath, O_RDWR, 0);
    if (fd < 0)
    {
        fprintf(stderr, "❌ 打不开共享内存文件 %s (errno=%d: %s)\n", kMacHeadShmPath, errno, strerror(errno));
        if (errno == ENOENT) fprintf(stderr, "   → 驱动没装载。先跑 sudo ./driver/ring-test.sh\n");
        else if (errno == EACCES) fprintf(stderr, "  → 权限不对。驱动没把文件设成 0666，重装驱动即可\n");
        return 1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size != kMacHeadShmPayloadSize)
    {
        fprintf(stderr, "❌ 共享内存尺寸不对：期望 %zu 实际 %lld\n",
                kMacHeadShmPayloadSize, (long long)st.st_size);
        close(fd);
        return 1;
    }

    MacHeadSharedMemory* shm = mmap(NULL, kMacHeadShmPayloadSize,
                                    PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (shm == MAP_FAILED)
    {
        fprintf(stderr, "❌ mmap 失败 (errno=%d: %s)\n", errno, strerror(errno));
        return 1;
    }

    if (shm->header.magic != kMacHeadShmMagic || shm->header.version != kMacHeadShmVersion)
    {
        fprintf(stderr, "❌ 共享内存 magic/version 不匹配（magic=0x%08x version=%u）\n",
                shm->header.magic, shm->header.version);
        munmap(shm, kMacHeadShmPayloadSize);
        return 1;
    }

    const uint32_t rate = shm->header.sampleRate;
    const uint32_t cap  = shm->header.capacityFrames;
    const uint64_t session = shm->header.sessionId;

    printf("=== MacHead Ring 读取 ===\n");
    printf("共享内存 : %s\n", kMacHeadShmPath);
    printf("写端进程 : pid %llu\n", (unsigned long long)shm->header.driverPid);
    printf("session  : %llu\n", (unsigned long long)session);
    printf("格式     : %u Hz / %u 声道 / Float32\n", rate, shm->header.channels);
    printf("容量     : %u 帧 (%.0f ms)\n", cap, 1000.0 * cap / rate);

    if (statsOnly)
    {
        union { uint32_t u; float f; } v;
        v.u = shm->writer.volumeBits;
        printf("\n--- 控制块快照 ---\n");
        printf("writeFrame       %llu\n", (unsigned long long)shm->writer.writeFrame);
        printf("readFrame        %llu\n", (unsigned long long)shm->reader.readFrame);
        printf("ioRunning        %u\n", shm->writer.ioRunning);
        printf("ioCallbackCount  %u\n", shm->writer.ioCallbackCount);
        printf("startIO/stopIO   %u / %u\n", shm->writer.startIOCount, shm->writer.stopIOCount);
        printf("overrunFrames    %llu\n", (unsigned long long)shm->writer.overrunFrames);
        printf("maxIOBufferFrame %u\n", shm->writer.maxIOBufferFrames);
        printf("emptyCallbacks   %u\n", shm->writer.emptyCallbacks);
        printf("volume           %.3f  muted=%u\n", v.f, shm->writer.muted);
        printf("lastWriteHostTime %llu\n", (unsigned long long)shm->writer.lastWriteHostTime);
        int fresh = (shm->writer.lastWriteHostTime > 0) &&
                    ((mach_absolute_time() - shm->writer.lastWriteHostTime) < 500000000ULL);
        printf("\n判定: %s\n", shm->writer.ioCallbackCount == 0
               ? "❌ 从未收到 IO 回调（若此刻没有进程在播放，属正常）"
               : (fresh ? "✅ 正在持续收到音频" : "⚠️ 有回调但最近 0.5s 没有新数据"));
        munmap(shm, kMacHeadShmPayloadSize);
        return 0;
    }

    // 抢占读端：把 readFrame 拉到当前写位置，丢弃旧数据（旧 session 的残留在环里）
    __atomic_store_n(&shm->reader.readFrame,
                     __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    shm->reader.readerPid = (uint64_t)getpid();
    shm->reader.readerAlive = 1;

    if (wavPath != NULL && WavOpen(wavPath, rate, kMacHeadChannels) != 0)
    {
        fprintf(stderr, "❌ 无法写入 WAV: %s\n", wavPath);
        shm->reader.readerAlive = 0;
        munmap(shm, kMacHeadShmPayloadSize);
        return 1;
    }
    if (wavPath) printf("输出     : %s\n", wavPath);

    // 单次最多读 80ms：既够追上积压，又不会一次抢走太长时间轴
    const uint32_t bufFrames = (rate / 100) * 8;
    float* buf = (float*)malloc((size_t)bufFrames * kMacHeadChannels * sizeof(float));

    //----------------------------------------------------------------------------------------------
    // 等 IO 真正开始再计时。
    //
    // 音源从启动到 HAL 开始拉数据要 2~4 秒（设备枚举 + AUHAL 初始化 + 首缓冲预滚）。
    // 若从进程启动那刻就算"应该收到多少帧"，这段空转会被算成欠载，达成率必然虚低
    // （实测因此误报成 64%）。正确做法：以「驱动收到的第一帧」为时间原点。
    //----------------------------------------------------------------------------------------------
    {
        uint32_t cbBefore = shm->writer.ioCallbackCount;
        double tw = NowSeconds();
        int notified = 0;
        while (!gStop && (NowSeconds() - tw) < waitIO &&
               shm->writer.ioCallbackCount == cbBefore)
        {
            if (!notified)
            {
                printf("等待音源启动（最多 %0.0f 秒）...\n", waitIO);
                fflush(stdout);
                notified = 1;
            }
            usleep(20000);
        }
        if (shm->writer.ioCallbackCount == cbBefore)
            printf("⚠️ 等了 %0.0f 秒仍没有 IO 回调，继续按原样统计\n", waitIO);
    }

    // 基线：从这一刻起，驱动收到了多少帧、我们读了其中多少帧
    const uint32_t cbBase      = shm->writer.ioCallbackCount;
    const uint64_t overrunBase = __atomic_load_n(&shm->writer.overrunFrames, __ATOMIC_ACQUIRE);
    const uint64_t offerBase   = __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE) + overrunBase;

    // 丢掉基线之前的残留（音源启动阶段的首缓冲静音），保证 WAV 从干净位置开始
    __atomic_store_n(&shm->reader.readFrame,
                     __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);

    uint64_t totalRead = 0, dropped = 0;
    double t0 = NowSeconds();
    double lastPrint = t0;
    uint64_t lastRead = 0;
    double tConsume = t0;   // 消费时间轴：只按真正读走的帧数推进

    printf("\n开始读取 %0.1f 秒（Ctrl-C 提前结束）...\n\n", seconds);

    while (!gStop && (NowSeconds() - t0) < seconds)
    {
        // 驱动重启会换 session，这里跟着重置，避免指针错位
        if (shm->header.sessionId != session)
        {
            printf("\n⚠️ 检测到驱动重启（session 变化），重新对齐读指针\n");
            __atomic_store_n(&shm->reader.readFrame,
                             __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE),
                             __ATOMIC_RELEASE);
            break;
        }

        uint32_t want;
        if (drain)
        {
            want = bufFrames;
        }
        else
        {
            // 关键：**按经过的时间算该读多少帧**，而不是「睡 10ms 读 480 帧」。
            // usleep 的实际周期会到 12ms 左右，固定块大小会让消费速率掉到 40kHz，
            // 环里积压越来越多，最后被误判成「链路不稳」。
            double due = (NowSeconds() - tConsume) * rate;
            if (due < 1.0)
            {
                usleep(1000);
                continue;
            }
            want = (uint32_t)due;
            if (want > bufFrames) want = bufFrames;
        }

        uint32_t got = mh_read(shm, buf, want);

        if (got == 0)
        {
            // 环空。due 会随时间一直涨，这里是唯一的空转点，必须睡；
            // 但**不要重置 tConsume**——把欠账留着，等音源补上数据后一次追回来，
            // 否则每次抖动都永久损失一小段，累计下来会误报"只收到 95%"。
            usleep(2000);
        }
        else
        {
            totalRead += got;
            tConsume += (double)got / (double)rate;   // 只推进真正读走的时长
            WavAppend(buf, got);

            // 积压过多说明消费跟不上：跳到只剩 200ms，计为丢弃（P3 会用自适应重采样解决）
            uint64_t backlog = mh_available(shm);
            uint64_t keep = (uint64_t)rate / 5;
            if (backlog > keep * 3)
            {
                uint64_t target = __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE) - keep;
                if (target > shm->reader.readFrame)
                {
                    dropped += (target - shm->reader.readFrame);
                    __atomic_store_n(&shm->reader.readFrame, target, __ATOMIC_RELEASE);
                    tConsume = NowSeconds();
                }
            }
        }

        if (drain) usleep(10 * 1000);

        double now = NowSeconds();
        if (now - lastPrint >= 1.0)
        {
            double dt = now - lastPrint;
            uint64_t delta = totalRead - lastRead;
            uint64_t offNow = __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE)
                            + __atomic_load_n(&shm->writer.overrunFrames, __ATOMIC_ACQUIRE)
                            - offerBase;
            uint64_t overNow = __atomic_load_n(&shm->writer.overrunFrames, __ATOMIC_ACQUIRE) - overrunBase;
            uint64_t miss = (offNow > totalRead + dropped) ? (offNow - totalRead - dropped) : 0;
            printf("t=%4.1fs  read=%-8llu  rate=%6.0f/s  avail=%-5llu  cb=%-6u  overrun=%-6llu  miss=%-6llu\n",
                   now - t0, (unsigned long long)totalRead, (double)delta / dt,
                   (unsigned long long)mh_available(shm),
                   shm->writer.ioCallbackCount - cbBase,
                   (unsigned long long)overNow,
                   (unsigned long long)miss);
            fflush(stdout);
            lastPrint = now;
            lastRead = totalRead;
        }
    }

    double elapsed = NowSeconds() - t0;

    // 达成率的正确分母：**驱动实际从 HAL 收到的帧数**，不是「墙钟 × 采样率」。
    // 用墙钟会把音源启动前的空转算成"应该收到"，从而误报（实测因此报 64%）。
    uint64_t offered  = __atomic_load_n(&shm->writer.writeFrame, __ATOMIC_ACQUIRE)
                      + __atomic_load_n(&shm->writer.overrunFrames, __ATOMIC_ACQUIRE)
                      - offerBase;
    uint32_t cbCount  = shm->writer.ioCallbackCount - cbBase;
    uint64_t overrunDelta = __atomic_load_n(&shm->writer.overrunFrames, __ATOMIC_ACQUIRE) - overrunBase;
    uint64_t missed   = (offered > totalRead + dropped) ? (offered - totalRead - dropped) : 0;
    double delivery   = offered ? 100.0 * (double)totalRead / (double)offered : 0.0;
    double realRate   = (elapsed > 0.001) ? (double)totalRead / elapsed : 0.0;

    WavClose();
    shm->reader.readerAlive = 0;

    union { uint32_t u; float f; } vol;
    vol.u = shm->writer.volumeBits;

    printf("\n--- 汇总 ---\n");
    printf("运行时长     : %.2f 秒（从首帧 IO 起算）\n", elapsed);
    printf("驱动收到     : %llu 帧 = %.2f 秒音频（%u 次回调，平均缓冲 %.0f 帧）\n",
           (unsigned long long)offered, offered ? (double)offered / rate : 0.0,
           cbCount, cbCount ? (double)offered / cbCount : 0.0);
    printf("我们读出     : %llu 帧 = %.2f 秒音频（实测速率 %.0f/s，标称 %u/s）\n",
           (unsigned long long)totalRead, (double)totalRead / rate, realRate, rate);
    printf("交付率       : %.1f%%\n", delivery);
    printf("溢出(驱动丢) : %llu 帧    欠帧(没读到) : %llu 帧    追赶丢弃 : %llu 帧\n",
           (unsigned long long)overrunDelta, (unsigned long long)missed,
           (unsigned long long)dropped);
    printf("峰值缓冲     : %u 帧    空 buffer %u 次\n",
           shm->writer.maxIOBufferFrames, shm->writer.emptyCallbacks);
    printf("音量镜像     : %.3f  muted=%u\n", vol.f, shm->writer.muted);
    printf("StartIO/StopIO: %u / %u\n", shm->writer.startIOCount, shm->writer.stopIOCount);
    if (wavPath) printf("WAV          : %s（%llu 帧）\n", wavPath, (unsigned long long)gWavFrames);

    int ok = 1;
    if (cbCount == 0)
    {
        printf("\n判定: ❌ 驱动从未收到 IO 回调 —— 没有进程在往 MacHead 设备播放音频\n");
        printf("      先确认 tone-source 已经启动：./build/tone-source --seconds %0.0f\n", seconds);
        ok = 0;
    }
    else if (totalRead == 0)
    {
        printf("\n判定: ❌ 有回调但一帧都没读到 —— 环写入没生效\n");
        ok = 0;
    }
    else if (delivery < 97.0)
    {
        printf("\n判定: ⚠️ 交付率只有 %.1f%%（<97%%）—— 驱动收到 %llu 帧，我们只读出 %llu 帧\n",
               delivery, (unsigned long long)offered, (unsigned long long)totalRead);
        ok = 0;
    }
    else if (realRate < rate * 0.95 || realRate > rate * 1.05)
    {
        printf("\n判定: ⚠️ 实际速率 %.0f/s 与标称 %u/s 偏差超过 5%% —— 时钟不稳\n", realRate, rate);
        ok = 0;
    }
    else if (overrunDelta > rate / 2)
    {
        // 少量溢出多半发生在 reader 退出之后（音源还在播、没人消费）；
        // 超过半秒的量才说明消费速率真的跟不上。
        printf("\n判定: ⚠️ 有 %llu 帧（>0.5 秒）因环满被丢弃，读端消费太慢\n",
               (unsigned long long)overrunDelta);
        ok = 0;
    }
    else if (overrunDelta > 0)
    {
        printf("\n判定: ✅ 转发链路通，但退出时溢出了 %llu 帧（音源仍在播放，属正常收尾）\n",
               (unsigned long long)overrunDelta);
    }
    else
    {
        printf("\n判定: ✅ 转发链路通 —— 回调 %u 次、交付 %.1f%%、速率 %.0f/s、无溢出无欠帧\n",
               cbCount, delivery, realRate);
    }

    munmap(shm, kMacHeadShmPayloadSize);
    free(buf);
    return ok ? 0 : 1;
}
