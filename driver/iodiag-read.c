/*
 * iodiag-read —— 一条命令看全"HAL 是否在真跑 + 是否在失真"
 *
 * 为什么要这个工具：修完 HAL 时间戳问题后，剩下的破音只可能来自三处，
 * 而这三处以前都只有"写进变量没人看"的计数：
 *   clipSamples      被 ±1.0 硬限幅削平的样本数 —— 混音超过 0 dBFS 的谐波失真
 *   contendedCycles  WriteMix 抢不到混音锁、整周期被丢掉的次数 —— 一段突发静音
 *   ringOverrun      环满丢弃的帧数 —— 写端跑在读端前面
 * 三者任一非 0 就是可以直接定位的失真源，不必靠耳朵反复试。
 *
 * 用法：build/iodiag-read
 *      build/iodiag-read --json    （给脚本抓字段用）
 *
 * 只读打开两个文件映射，不需要 sudo（驱动建的文件都是 0666）。
 */
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "MacHeadIODiag.h"
#include "MacHeadSharedMemory.h"

static const char* kOpNames[] = {
    "Thread", "Cycle", "ReadInput", "ConvertInput", "ProcessInput",
    "ProcessOutput", "MixOutput", "ProcessMix", "ConvertMix", "WriteMix"
};

int main(int argc, char** argv)
{
    const int json = (argc > 1 && strcmp(argv[1], "--json") == 0);

    // ---- 1. IO 操作计数 ----
    int fd = open(kMacHeadIODiagPath, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "❌ 打不开 %s（驱动未装载？）\n", kMacHeadIODiagPath); return 1; }

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(MacHeadIODiag))
    {
        fprintf(stderr, "❌ %s 尺寸过小（%lld < %zu）—— 驱动未完成初始化\n",
                kMacHeadIODiagPath, (long long)st.st_size, sizeof(MacHeadIODiag));
        close(fd);
        return 1;
    }

    MacHeadIODiag* d = (MacHeadIODiag*)mmap(NULL, sizeof(MacHeadIODiag), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (d == MAP_FAILED) { perror("mmap(diag)"); return 1; }
    if (d->magic != kMacHeadIODiagMagic)
    {
        fprintf(stderr, "❌ magic 不匹配（0x%x，期望 0x%x）—— 不是 MacHead 的诊断文件\n",
                d->magic, kMacHeadIODiagMagic);
        munmap(d, sizeof(MacHeadIODiag));
        return 1;
    }

    // ---- 2. 环状态（可选：驱动没写出环时也能看 IO 计数）----
    uint64_t wf = 0, rf = 0, under = 0, overrun = 0, cb = 0;
    uint32_t running = 0, buf = 0, period = 0, startIO = 0, stopIO = 0, emptyCb = 0;
    float vol = 0.0f;
    uint32_t muted = 0;
    int haveRing = 0;

    int rfd = open(kMacHeadShmPath, O_RDONLY);
    if (rfd >= 0)
    {
        struct stat rs;
        if (fstat(rfd, &rs) == 0 && (size_t)rs.st_size >= kMacHeadShmPayloadSize)
        {
            MacHeadSharedMemory* m = (MacHeadSharedMemory*)mmap(
                NULL, kMacHeadShmPayloadSize, PROT_READ, MAP_SHARED, rfd, 0);
            if (m != MAP_FAILED &&
                m->header.magic == kMacHeadShmMagic && m->header.version == kMacHeadShmVersion)
            {
                wf      = m->writer.writeFrame;
                cb      = m->writer.ioCallbackCount;
                running = m->writer.ioRunning;
                buf     = m->writer.lastIOBufferFrames;
                period  = m->writer.zeroPeriod;
                startIO = m->writer.startIOCount;
                stopIO  = m->writer.stopIOCount;
                emptyCb = m->writer.emptyCallbacks;
                overrun = m->writer.overrunFrames;
                muted   = m->writer.muted;
                memcpy(&vol, (const void*)&m->writer.volumeBits, sizeof(float));
                rf      = m->reader.readFrame;
                under   = m->reader.underrunFrames;
                haveRing = 1;
            }
            if (m != MAP_FAILED) munmap(m, kMacHeadShmPayloadSize);
        }
        close(rfd);
    }

    const uint64_t lag   = (wf >= rf) ? (wf - rf) : 0;
    const uint64_t rate  = 48000;   // 环 header 里也有，但格式固定 48k/2ch
    const double   lagMs = (double)lag * 1000.0 / (double)rate;

    if (json)
    {
        printf("{\"version\":%u,\"writeMix\":{\"willAsked\":%llu,\"willTrue\":%llu,"
               "\"begin\":%llu,\"do\":%llu},\"clipSamples\":%llu,\"contendedCycles\":%llu,"
               "\"ringOverrun\":%llu,\"lagFrames\":%llu,\"underrun\":%llu,"
               "\"ioRunning\":%u,\"buffer\":%u,\"period\":%u,\"volume\":%.3f}\n",
               d->version,
               (unsigned long long)d->willAsked[kIODiag_WriteMix],
               (unsigned long long)d->willTrue[kIODiag_WriteMix],
               (unsigned long long)d->beginCalled[kIODiag_WriteMix],
               (unsigned long long)d->doCalled[kIODiag_WriteMix],
               (unsigned long long)d->clipSamples,
               (unsigned long long)d->contendedCycles,
               (unsigned long long)d->ringOverrun,
               (unsigned long long)lag, (unsigned long long)under,
               running, buf, period, (double)vol);
        munmap(d, sizeof(MacHeadIODiag));
        return 0;
    }

    printf("=== MacHead IO 诊断 (v%u) ===\n", d->version);
    printf("%-14s %10s %10s %12s %10s\n", "operation", "willAsked", "willTrue", "beginCalled", "doCalled");
    for (uint32_t i = 0; i < kIODiag_Count; i++)
    {
        printf("%-14s %10llu %10llu %12llu %10llu\n", kOpNames[i],
               (unsigned long long)d->willAsked[i],
               (unsigned long long)d->willTrue[i],
               (unsigned long long)d->beginCalled[i],
               (unsigned long long)d->doCalled[i]);
    }

    if (d->version < 2)
    {
        printf("\n⚠️ 这是 v1 诊断文件（旧驱动）：不含 clip / contend / overrun 计数\n");
        printf("   → 需要重装驱动后才能量化失真（sudo bash driver/build-driver.sh 之后装）\n");
    }
    else
    {
        printf("\n[失真计数] clipSamples=%llu  contendedCycles=%llu  ringOverrun=%llu\n",
               (unsigned long long)d->clipSamples,
               (unsigned long long)d->contendedCycles,
               (unsigned long long)d->ringOverrun);
        if (d->clipSamples == 0 && d->contendedCycles == 0 && d->ringOverrun == 0)
            printf("           → 全 0：当前混音没超 0 dBFS、没丢周期、没溢出\n");
        else
            printf("           → 非 0：对应失真源已出现，见下方判读\n");
    }

    if (!haveRing)
    {
        printf("\n（环 %s 不可读或版本不匹配，跳过环状态）\n", kMacHeadShmPath);
        munmap(d, sizeof(MacHeadIODiag));
        return 0;
    }

    printf("\n[环状态]   lag=%llu 帧(%.0f ms)  underrun=%llu  ioRunning=%u  buf=%u  period=%u\n",
           (unsigned long long)lag, lagMs,
           (unsigned long long)under, running, buf, period);
    printf("[io 统计]  startIO=%u  stopIO=%u  emptyCb=%u  cb=%llu  overrun(环)=%llu  vol=%.3f  muted=%u\n",
           startIO, stopIO, emptyCb, (unsigned long long)cb,
           (unsigned long long)overrun, (double)vol, muted);

    // ---- 3. 判读：把结论直接写出来，省掉每次人工对照 ----
    int bad = 0;
    printf("\n[判读]\n");
    if (running == 0) { printf("  ❌ ioRunning=0：HAL 没在跑 IO（WriteMix 应持续增长）\n"); bad = 1; }
    else              printf("  ✅ ioRunning=1\n");
    if (period < 10923) { printf("  ❌ period=%u < 10923：违反 SDK 约束，HAL 会撤 IO\n", period); bad = 1; }
    else                printf("  ✅ period=%u\n", period);
    if (under != 0)     { printf("  ⚠️ underrun=%llu：读端缺货补过静音（会有咔哒）\n", (unsigned long long)under); bad = 1; }
    else                printf("  ✅ underrun=0\n");
    if (lag > 8192)     { printf("  ⚠️ lag=%.0f ms：延迟偏高（>170ms 会影响唇音同步，检查启动收敛是否生效）\n", lagMs); }
    else                printf("  ✅ lag=%.0f ms（目标 ~85 ms）\n", lagMs);

    munmap(d, sizeof(MacHeadIODiag));
    return bad ? 2 : 0;
}
