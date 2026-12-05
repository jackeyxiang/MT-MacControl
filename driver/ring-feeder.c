/*
 * ring-feeder.c
 * 调试/自测工具：不装驱动也能模拟「写端」，往共享内存环里按实时节奏灌正弦波。
 *
 * 用途：
 *   1. 验证 ring-reader 的消费节奏、WAV 输出、统计判定是否正确（不耗真机时间）
 *   2. P2 调转发引擎时，作为可控音源，避免每次都依赖系统播放器
 *
 * 注意：它会覆盖共享内存里的头部/指针。**只在驱动没装、或明确知道自己在干什么时用**。
 * 用法：./build/ring-feeder --seconds 5 [--level 0.2]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <math.h>
#include <mach/mach_time.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "MacHeadSharedMemory.h"

static volatile sig_atomic_t gStop = 0;
static void OnSignal(int sig) { (void)sig; gStop = 1; }

static uint64_t NowNs(void)
{
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

int main(int argc, char** argv)
{
    double seconds = 5.0;
    float level = 0.2f;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) seconds = atof(argv[++i]);
        else if (strcmp(argv[i], "--level") == 0 && i + 1 < argc) level = (float)atof(argv[++i]);
        else { printf("用法: ring-feeder [--seconds N] [--level F]\n"); return 2; }
    }

    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);

    int fd = open(kMacHeadShmPath, O_CREAT | O_RDWR, 0666);
    if (fd < 0) { fprintf(stderr, "open 失败: %s\n", strerror(errno)); return 1; }
    fchmod(fd, 0666);
    if (ftruncate(fd, (off_t)kMacHeadShmPayloadSize) != 0)
    {
        fprintf(stderr, "ftruncate 失败: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    MacHeadSharedMemory* shm = mmap(NULL, kMacHeadShmPayloadSize,
                                    PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (shm == MAP_FAILED) { fprintf(stderr, "mmap 失败\n"); return 1; }

    // 把自己伪装成「驱动刚初始化」的样子
    memset((void*)&shm->header, 0, sizeof(shm->header));
    memset((void*)&shm->writer, 0, sizeof(shm->writer));
    memset((void*)&shm->reader, 0, sizeof(shm->reader));
    shm->header.magic = kMacHeadShmMagic;
    shm->header.version = kMacHeadShmVersion;
    shm->header.sampleRate = 48000;
    shm->header.channels = kMacHeadChannels;
    shm->header.bytesPerFrame = kMacHeadBytesPerFrame;
    shm->header.capacityFrames = kMacHeadRingFrames;
    shm->header.sessionId = NowNs();
    shm->header.driverPid = (uint64_t)getpid();
    shm->writer.ioRunning = 1;
    shm->writer.volumeBits = 0x3F800000;   // 1.0f

    const uint32_t rate = 48000;
    const uint32_t chunk = 480;            // 10ms
    float buf[480 * 2];
    double phase = 0.0;
    uint64_t startNs = NowNs();
    uint64_t nextNs = startNs;
    uint64_t written = 0;

    printf("模拟写端启动：48000Hz / 2ch / %.1f 秒，文件 %s\n", seconds, kMacHeadShmPath);

    while (!gStop)
    {
        uint64_t now = NowNs();
        if ((double)(now - startNs) / 1e9 >= seconds) break;
        if (now < nextNs) { usleep(1000); continue; }
        nextNs += 10ULL * 1000 * 1000;   // 每 10ms 一块

        for (uint32_t i = 0; i < chunk; i++)
        {
            float v = level * (float)sin(phase * 2.0 * M_PI);
            buf[i * 2 + 0] = v;
            buf[i * 2 + 1] = v;
            phase += 440.0 / rate;
            if (phase >= 1.0) phase -= 1.0;
        }
        shm->writer.ioCallbackCount++;
        shm->writer.maxIOBufferFrames = chunk;
        written += mh_write(shm, buf, chunk);
        shm->writer.lastWriteHostTime = mach_absolute_time();
    }

    shm->writer.ioRunning = 0;
    printf("写入结束：%llu 帧（%.2f 秒），溢出 %llu 帧\n",
           (unsigned long long)written, (double)written / rate,
           (unsigned long long)shm->writer.overrunFrames);
    return 0;
}
