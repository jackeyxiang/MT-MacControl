/*
 * iodiag-read —— 一条命令看全"HAL 是否在真跑 + 是否在失真"
 *
 * 为什么要这个工具：修完 HAL 时间戳问题后，剩下的破音只可能来自三处，
 * 而这三处以前都只有"写进变量没人读"的计数：
 *   clipSamples      被 ±1.0 硬限幅削平的样本数 —— 混音超过 0 dBFS 的谐波失真
 *   contendedCycles  WriteMix 抢不到混音锁、整周期被丢掉的次数 —— 一段突发静音
 *   ringOverrun      环满丢弃的帧数 —— 写端跑在读端前面
 * clipSamples / contendedCycles 非 0 才是热路径的失真源，必须查；
 * ringOverrun 是累计量，通常为启动瞬态或读端离场残留，要看它是否还在增长。
 *
 * v3 追加（方案 A）：把「争用到底有没有发生过」也变成可度量的事实。
 *   overlapEvents  StartIO/StopIO 撞见实时线程正在跑周期的次数（应为 0）
 *   maxHoldTicks   WriteMix 持锁的最长耗时（换算成微秒显示）
 *
 * 布局兼容：诊断文件是"按结构体大小 ftruncate 出来的裸内存"，各版本长度不同
 * （v1=328 / v2=352 / v3=368 字节），magic/version 各自在末尾。这里**按文件大小
 * 推断布局、按偏移量读取**，所以新旧驱动都能读——旧版字段显示为 n/a，不会因为
 * "尺寸过小"就整个罢工（那种行为会让人误以为驱动没装好）。
 *
 * 用法：build/iodiag-read
 *      build/iodiag-read --json    （给脚本抓字段用）
 *
 * 只读打开两个文件映射，不需要 sudo（驱动建的文件都是 0666）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <mach/mach_time.h>
#include "MacHeadIODiag.h"
#include "MacHeadSharedMemory.h"

static const char* kOpNames[] = {
    "Thread", "Cycle", "ReadInput", "ConvertInput", "ProcessInput",
    "ProcessOutput", "MixOutput", "ProcessMix", "ConvertMix", "WriteMix"
};

// 各版本布局：字段偏移与总长度（顺序：base 数组 → v2 三计数 → v3 两计数 → magic/version）
enum { kBaseEnd = 320, kV2End = 352, kV3End = 368, kV4End = 864, kV5End = 920 };

// v5 静音读值探针：紧接 volWriters 之后（864 起），全部 8 字节字段
enum {
    kMuteReadsOff      = 864,   // mutedScalarReads
    kZeroWritesOff     = 872,   // zeroWrites
    kZeroMutedOff      = 880,   // zeroWritesWhileMuted
    kZeroAfterReadOff  = 888,   // zeroWritesAfterMutedRead
    kLastMutedReadOff  = 896,   // lastMutedReadHostTime（纳秒）
    kLastZeroWriteOff  = 904,   // lastZeroWriteHostTime（纳秒）
    kLastZeroPidOff    = 912,   // lastZeroWritePid
    kLastZeroMutedOff  = 916    // lastZeroWriteWasMuted
};

// v4 音量写入者表：紧接 magic/version 之后（368 起），槽位 80 字节
enum {
    kVolTotalOff  = 368,
    kVolUsedOff   = 376,
    kVolAbsorbedOff = 380,   // P1-8：值未变化、被幂等吸收的回声写入数（原 _reserved）
    kVolSlotsOff  = 384,
    kVolSlotSize  = 80,
    kVolSlotPath  = 32,     // 槽内：count(8) lastHostTime(8) pid(4) hash(4) value(4) mute(4) path(48)
};

static uint64_t Rd64(const void* p, size_t off)
{
    uint64_t v = 0;
    memcpy(&v, (const char*)p + off, sizeof(v));
    return v;
}
static uint32_t Rd32(const void* p, size_t off)
{
    uint32_t v = 0;
    memcpy(&v, (const char*)p + off, sizeof(v));
    return v;
}

int main(int argc, char** argv)
{
    const int json = (argc > 1 && strcmp(argv[1], "--json") == 0);

    // 路径规则与驱动保持一致（驱动见 IODiagPath()）：设了 MACHEAD_SHM_PATH 时
    // 派生 <path>.iodiag。这样冒烟/离线校验能读自己的隔离文件，不碰生产数据。
    static char diagPath[512];
    {
        const char* env = getenv("MACHEAD_SHM_PATH");
        if (env != NULL && env[0] != '\0')
            snprintf(diagPath, sizeof(diagPath), "%s.iodiag", env);
        else
            snprintf(diagPath, sizeof(diagPath), "%s", kMacHeadIODiagPath);
    }

    // ---- 1. 打开并推断布局 ----
    int fd = open(diagPath, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "❌ 打不开 %s（驱动未装载？）\n", diagPath); return 1; }

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < kBaseEnd + 8)
    {
        fprintf(stderr, "❌ %s 尺寸过小（%lld 字节）—— 驱动未完成初始化\n",
                diagPath, (long long)st.st_size);
        close(fd);
        return 1;
    }

    const size_t mapSize = (size_t)st.st_size;
    size_t magicOff;
    unsigned layoutVer;
    if (mapSize >= kV5End)      { layoutVer = 5; magicOff = 360; }
    else if (mapSize >= kV4End) { layoutVer = 4; magicOff = 360; }
    else if (mapSize >= kV3End) { layoutVer = 3; magicOff = 360; }
    else if (mapSize >= kV2End) { layoutVer = 2; magicOff = 344; }
    else                        { layoutVer = 1; magicOff = 320; }

    void* d = mmap(NULL, mapSize, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (d == MAP_FAILED) { perror("mmap(diag)"); return 1; }
    if (Rd32(d, magicOff) != kMacHeadIODiagMagic)
    {
        fprintf(stderr, "❌ magic 不匹配（0x%x @%zu，期望 0x%x）—— 不是 MacHead 的诊断文件\n",
                Rd32(d, magicOff), magicOff, kMacHeadIODiagMagic);
        munmap(d, mapSize);
        return 1;
    }
    const unsigned ver = Rd32(d, magicOff + 4);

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

    // 按偏移取字段：v2 起才有三计数，v3 起才有争用探针
    const int hasV2 = (layoutVer >= 2);
    const int hasV3 = (layoutVer >= 3);
    const uint64_t clip  = hasV2 ? Rd64(d, 320) : 0;
    const uint64_t cont  = hasV2 ? Rd64(d, 328) : 0;
    const uint64_t ovr   = hasV2 ? Rd64(d, 336) : 0;
    uint64_t overlap = 0, holdNs = 0;
    if (hasV3)
    {
        overlap = Rd64(d, 344);
        static mach_timebase_info_data_t tb;
        if (tb.denom == 0) mach_timebase_info(&tb);
        holdNs = Rd64(d, 352) / (tb.denom ? tb.denom : 1) * tb.numer;
    }

    // v4：音量写入者表。JSON 报「最近一次是谁写的」——排查「刚才是谁把音量改了」
    // 时，最近一次比写次总数有用得多（宿主 coreaudiod 自身的代写次数通常最多）。
    const int hasV4 = (layoutVer >= 4);
    uint64_t volTotal = 0, volAbsorbed = 0;
    uint32_t volUsed = 0, volTopPid = 0, volTopMute = 0;
    float    volTopValue = 0.0f;
    char     volTopName[kVolPathLen + 1];
    memset(volTopName, 0, sizeof(volTopName));
    if (hasV4)
    {
        volTotal = Rd64(d, kVolTotalOff);
        volUsed  = Rd32(d, kVolUsedOff);
        volAbsorbed = Rd32(d, kVolAbsorbedOff);
        uint64_t newest = 0;
        for (uint32_t i = 0; i < volUsed && i < (uint32_t)kVolWriterSlots; i++)
        {
            const size_t base = (size_t)kVolSlotsOff + (size_t)i * kVolSlotSize;
            const uint64_t last = Rd64(d, base + 8);
            if (last == 0 || last < newest) continue;
            newest = last;
            volTopPid = Rd32(d, base + 16);
            const uint32_t vb = Rd32(d, base + 24);
            memcpy(&volTopValue, &vb, sizeof(volTopValue));
            volTopMute = Rd32(d, base + 28);
            memcpy(volTopName, (const char*)d + base + kVolSlotPath, kVolPathLen);
            volTopName[kVolPathLen] = '\0';
        }
        // JSON 里要转义：文件名理论上不含引号/反斜杠，但不值得赌
        for (char* c = volTopName; *c != '\0'; c++)
            if (*c == '"' || *c == '\\') *c = '_';
    }

    // v5：静音读值探针（P1-9）。判据是「静音下写 0」与「发出 0 后 1 秒内写 0」，
    // 而不是「写 0 的总数」——用户自己把滑块拖到底也会写 0，那是正常操作。
    const int hasV5 = (layoutVer >= 5);
    uint64_t muteReads = 0, zeroWrites = 0, zeroMuted = 0, zeroAfterRead = 0;
    uint64_t lastMutedReadNs = 0, lastZeroWriteNs = 0;
    uint32_t lastZeroPid = 0, lastZeroWasMuted = 0;
    if (hasV5)
    {
        muteReads     = Rd64(d, kMuteReadsOff);
        zeroWrites    = Rd64(d, kZeroWritesOff);
        zeroMuted     = Rd64(d, kZeroMutedOff);
        zeroAfterRead = Rd64(d, kZeroAfterReadOff);
        lastMutedReadNs = Rd64(d, kLastMutedReadOff);
        lastZeroWriteNs = Rd64(d, kLastZeroWriteOff);
        lastZeroPid     = Rd32(d, kLastZeroPidOff);
        lastZeroWasMuted = Rd32(d, kLastZeroMutedOff);
        (void)lastZeroWasMuted;   // 字段保留给脚本消费；此处聚合展示用不到
    }

    const uint64_t willAsked = Rd64(d, (size_t)kIODiag_WriteMix * 8);    const uint64_t willTrue  = Rd64(d, 80 + (size_t)kIODiag_WriteMix * 8);
    const uint64_t doCalled  = Rd64(d, 160 + (size_t)kIODiag_WriteMix * 8);
    const uint64_t beginCal  = Rd64(d, 240 + (size_t)kIODiag_WriteMix * 8);

    if (json)
    {
        printf("{\"version\":%u,\"layout\":%u,\"writeMix\":{\"willAsked\":%llu,\"willTrue\":%llu,"
               "\"begin\":%llu,\"do\":%llu},\"clipSamples\":%llu,\"contendedCycles\":%llu,"
               "\"ringOverrun\":%llu,\"overlapEvents\":%llu,\"maxHoldNs\":%llu,"
               "\"writeFrame\":%llu,\"readFrame\":%llu,\"lagFrames\":%llu,\"underrun\":%llu,"
               "\"ioRunning\":%u,\"buffer\":%u,\"period\":%u,\"volume\":%.3f,"
               "\"startIO\":%u,\"stopIO\":%u,\"cb\":%llu,"
               "\"volWrites\":%llu,\"volAbsorbed\":%llu,\"volApplied\":%llu,"
               "\"volWriterPid\":%u,\"volWriterName\":\"%s\","
               "\"volWriterValue\":%.4f,\"volWriterMute\":%u,"
               "\"mutedReads\":%llu,\"zeroWrites\":%llu,\"zeroWritesWhileMuted\":%llu,"
               "\"zeroWritesAfterMutedRead\":%llu,\"lastZeroWritePid\":%u}\n",
               ver, layoutVer,
               (unsigned long long)willAsked, (unsigned long long)willTrue,
               (unsigned long long)beginCal, (unsigned long long)doCalled,
               (unsigned long long)clip, (unsigned long long)cont,
               (unsigned long long)ovr,
               (unsigned long long)overlap, (unsigned long long)holdNs,
               (unsigned long long)wf, (unsigned long long)rf,
               (unsigned long long)lag, (unsigned long long)under,
               running, buf, period, (double)vol,
               startIO, stopIO, (unsigned long long)cb,
               (unsigned long long)volTotal, (unsigned long long)volAbsorbed,
               (unsigned long long)(volTotal > volAbsorbed ? volTotal - volAbsorbed : 0),
               volTopPid, volTopName,
               (double)volTopValue, volTopMute,
               (unsigned long long)muteReads, (unsigned long long)zeroWrites,
               (unsigned long long)zeroMuted, (unsigned long long)zeroAfterRead,
               lastZeroPid);
        munmap(d, mapSize);
        return 0;
    }

    printf("=== MacHead IO 诊断 (v%u，布局 v%u) ===\n", ver, layoutVer);
    printf("%-14s %10s %10s %12s %10s\n", "operation", "willAsked", "willTrue", "beginCalled", "doCalled");
    for (uint32_t i = 0; i < kIODiag_Count; i++)
    {
        printf("%-14s %10llu %10llu %12llu %10llu\n", kOpNames[i],
               (unsigned long long)Rd64(d, (size_t)i * 8),
               (unsigned long long)Rd64(d, 80 + (size_t)i * 8),
               (unsigned long long)Rd64(d, 240 + (size_t)i * 8),
               (unsigned long long)Rd64(d, 160 + (size_t)i * 8));
    }

    if (!hasV2)
    {
        printf("\n⚠️ 这是 v1 诊断文件（旧驱动）：不含 clip / contend / overrun 计数\n");
        printf("   → 需要装 v2+ 驱动才能量化失真\n");
    }
    else
    {
        printf("\n[失真计数] clipSamples=%llu  contendedCycles=%llu  ringOverrun=%llu\n",
               (unsigned long long)clip, (unsigned long long)cont, (unsigned long long)ovr);
        if (clip == 0 && cont == 0 && ovr == 0)
        {
            printf("           → 全 0：没削波、没丢周期、没溢出\n");
        }
        else
        {
            // 三个计数语义完全不同，混在一句话里会误导：ringOverrun 通常是历史残留，
            // 而 clip / contend 非 0 才真的意味着热路径出了问题。
            if (clip != 0)
                printf("           → clipSamples 非 0：混音超过 0 dBFS 被硬限幅削平\n"
                       "             （正常播放应为 0；做过强制削波测试则会留下痕迹）\n");
            if (cont != 0)
                printf("           → contendedCycles 非 0：WriteMix 抢不到锁、丢了整个 IO 周期\n"
                       "             （应恒 0；非 0 说明有非实时线程在争锁）\n");
            if (ovr != 0)
                printf("           → ringOverrun 非 0：累计 %llu 帧，**绝大多数是历史残留**\n"
                       "             （驱动 StartIO 后、转发器 attach 前写满环；或转发器重启时\n"
                       "             「读端离场」被写满）。判断法：隔 5 秒再读一次，数值不动\n"
                       "             = 启动瞬态、无需处理；持续增长才是运行期溢出。\n",
                       (unsigned long long)ovr);
        }
    }

    if (hasV3)
    {
        printf("[争用探针] overlapEvents=%llu  maxHold=%.1f us\n",
               (unsigned long long)overlap, (double)holdNs / 1000.0);
        if (overlap != 0)
            printf("           → 非 0：HAL 确实在 IO 未停时调了 StopIO/StartIO，"
                   "需回退到双缓冲发布\n");
        else
            printf("           → 0：争用窗口从未出现，生产路径的单写者假设成立\n");
    }
    else
    {
        printf("\n⚠️ 诊断文件是布局 v%u（旧驱动）：没有 overlap / maxHold 探针\n", layoutVer);
    }

    if (layoutVer >= 4)
    {
        printf("\n[音量写入者] 累计 %llu 次（按进程聚合，最多 %d 个）\n",
               (unsigned long long)volTotal, kVolWriterSlots);
        printf("             其中 %llu 次是回声（值没变、被幂等吸收，未广播）；真正生效 %llu 次\n",
               (unsigned long long)volAbsorbed,
               (unsigned long long)(volTotal > volAbsorbed ? volTotal - volAbsorbed : 0));
        if (volTotal == 0)
        {
            printf("            → 还没人写过音量/静音属性\n");
        }
        else
        {
            static mach_timebase_info_data_t tb2;
            if (tb2.denom == 0) mach_timebase_info(&tb2);
            const uint64_t nowT = mach_absolute_time();
            for (uint32_t i = 0; i < volUsed && i < (uint32_t)kVolWriterSlots; i++)
            {
                const size_t base = (size_t)kVolSlotsOff + (size_t)i * kVolSlotSize;
                const uint64_t cnt = Rd64(d, base);
                if (cnt == 0) continue;
                const uint64_t last = Rd64(d, base + 8);
                const uint32_t pid = Rd32(d, base + 16);
                const uint32_t vb = Rd32(d, base + 24);
                const uint32_t isMute = Rd32(d, base + 28);
                float val = 0.0f;
                memcpy(&val, &vb, sizeof(val));
                char name[kVolPathLen + 1];
                memcpy(name, (const char*)d + base + kVolSlotPath, kVolPathLen);
                name[kVolPathLen] = '\0';
                double ago = 0.0;
                if (last != 0 && nowT >= last)
                    ago = (double)(nowT - last) * (double)tb2.numer
                          / (double)(tb2.denom ? tb2.denom : 1) / 1e9;
                // 注意口径：静音分支记的是「写静音那一刻的音量快照」，不是 mute 值本身
                if (isMute)
                    printf("   %-24s pid=%-6u 次数=%-5llu 最近=%8.1fs 前  静音开关(当时音量=%.4f)\n",
                           name, pid, (unsigned long long)cnt, ago, (double)val);
                else
                    printf("   %-24s pid=%-6u 次数=%-5llu 最近=%8.1fs 前  音量=%.4f\n",
                           name, pid, (unsigned long long)cnt, ago, (double)val);
            }
            if (volTopPid == 0)
                printf("            → 最近一次来自 host（pid=0）：HAL 在代客户端转发，"
                       "没透传 pid；此时只能知道是 coreaudiod 代写\n");
        }
    }

    if (hasV5)
    {
        printf("\n[静音读值探针] 静音态读标量 %llu 次；0 值写入 %llu 次"
               "（其中静音态 %llu 次、读标量后 1 秒内 %llu 次）\n",
               (unsigned long long)muteReads, (unsigned long long)zeroWrites,
               (unsigned long long)zeroMuted, (unsigned long long)zeroAfterRead);
        // v5 驱动已改语义（P1-10 静音不读 0、P1-11 静音态写 0 被吸收），所以这两个计数
        // 现在是**回归监控**而不是故障指示灯：
        //   zeroAfterRead 仍非 0 → 真有客户端在「读后写 0」，是硬故障
        //   zeroMuted 非 0 但 zeroAfterRead 为 0 → 技术性归零（ControlCenter 拖滑块路过 0），
        //                                          已被吸收，音量未受影响
        if (zeroAfterRead != 0)
        {
            printf("           ⚠️ 仍有「读标量后 1 秒内写 0」（%llu 次，最近 pid=%u）：\n"
                   "              这是真的读-改-写回环，不该再出现，请按 pid 追该客户端。\n",
                   (unsigned long long)zeroAfterRead, lastZeroPid);
        }
        else if (zeroMuted != 0)
        {
            printf("           ℹ️ 静音态 0 值写入 %llu 次（最近 pid=%u），全部被吸收、音量未受影响。\n"
                   "              典型来源：ControlCenter 拖滑块时先写 0 再写目标值（防爆音）。\n",
                   (unsigned long long)zeroMuted, lastZeroPid);
        }
        else if (muteReads == 0)
        {
            printf("           → 还没有客户端在静音时读标量：样本不足，"
                   "验证时请先静音再放音乐、拖滑块\n");
        }
        else
        {
            printf("           ✅ 健康：静音下被读 %llu 次，没有一次引发 0 值写入。\n"
                   "              静音语义已对齐原生设备（读回保留音量，只有 Mute 表达静音）。\n",
                   (unsigned long long)muteReads);
            if (lastMutedReadNs != 0)
            {
                static mach_timebase_info_data_t tb4;
                if (tb4.denom == 0) mach_timebase_info(&tb4);
                const uint64_t nowNs = mach_absolute_time() / (tb4.denom ? tb4.denom : 1) * tb4.numer;
                if (nowNs >= lastMutedReadNs)
                    printf("              最近一次静音态读标量：%.1f 秒前\n",
                           (double)(nowNs - lastMutedReadNs) / 1e9);
            }
        }
        if (lastZeroWriteNs != 0)
        {
            static mach_timebase_info_data_t tb3;
            if (tb3.denom == 0) mach_timebase_info(&tb3);
            const uint64_t nowNs = mach_absolute_time() / (tb3.denom ? tb3.denom : 1) * tb3.numer;
            const double ago = (nowNs >= lastZeroWriteNs)
                             ? (double)(nowNs - lastZeroWriteNs) / 1e9 : 0.0;
            printf("              最近一次 0 值写入：pid=%u  距今 %.1f 秒\n",
                   lastZeroPid, ago);
        }
    }
    else
    {
        printf("\n⚠️ 诊断文件是布局 v%u：没有静音读值探针（需 v5 驱动）\n", layoutVer);
    }

    if (layoutVer < 4)
        printf("\n[音量写入者] 当前布局 v%u 不含该表（旧驱动）—— 装 v4 驱动后才能看谁在写音量\n",
               layoutVer);

    if (!haveRing)
    {
        printf("\n（环 %s 不可读或版本不匹配，跳过环状态）\n", kMacHeadShmPath);
        munmap(d, mapSize);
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

    munmap(d, mapSize);
    return bad ? 2 : 0;
}
