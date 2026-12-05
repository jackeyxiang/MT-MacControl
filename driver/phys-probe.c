/*
 * phys-probe.c —— 物理层面验证「显示器那边到底有没有出声」
 *
 * 为什么需要它：
 *   CoreAudio 只能证明「帧被设备的 IO 线程取走了」，不能证明「空气里有声」。
 *   中间还隔着 DP 音频解码、显示器 line-out、外接音箱电源与音量旋钮。
 *   唯一能跨过这段的客观手段：本机麦克风回录 + 频率分析。
 *
 * 用法：
 *   ./phys-probe --mic 3                       # 只测麦克风是否可用（RMS 应 > 0）
 *   ./phys-probe --tone --device P2415Q --freq 440 --seconds 6
 *   ./phys-probe --both --device P2415Q --seconds 6   # 先录后播再分析（推荐）
 */

#include <CoreAudio/CoreAudio.h>
#include <AudioUnit/AudioUnit.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <pthread.h>

#define RATE       48000.0
#define MAX_SEC    30
#define MAX_FRAMES ((long)(RATE * MAX_SEC))

static AudioUnit gInUnit = NULL;
static float*    gRec = NULL;
static volatile long gRecFrames = 0;
static volatile int  gRecOn = 0;
static float     gTmp[8192];

static int u32(AudioObjectID o, AudioObjectPropertySelector sel,
               AudioObjectPropertyScope sc, UInt32 elem, UInt32* v)
{
    AudioObjectPropertyAddress a = { sel, sc, elem };
    UInt32 sz = sizeof(*v);
    return AudioObjectGetPropertyData(o, &a, 0, NULL, &sz, v) == noErr;
}

/* ---------------- 录音 ---------------- */

static OSStatus InputProc(void* ref, AudioUnitRenderActionFlags* flags,
                          const AudioTimeStamp* ts, UInt32 bus,
                          UInt32 nFrames, AudioBufferList* io)
{
    (void)ref; (void)io;
    if (nFrames > 8192) nFrames = 8192;

    AudioBufferList buf;
    buf.mNumberBuffers = 1;
    buf.mBuffers[0].mNumberChannels = 1;
    buf.mBuffers[0].mDataByteSize = nFrames * sizeof(float);
    buf.mBuffers[0].mData = gTmp;

    OSStatus st = AudioUnitRender(gInUnit, flags, ts, bus, nFrames, &buf);
    if (st != noErr) return st;

    if (gRecOn && gRecFrames + (long)nFrames < MAX_FRAMES)
    {
        memcpy(gRec + gRecFrames, gTmp, nFrames * sizeof(float));
        gRecFrames += nFrames;
    }
    return noErr;
}

static int MicOpen(void)
{
    AudioComponentDescription desc = {
        kAudioUnitType_Output, kAudioUnitSubType_HALOutput,
        kAudioUnitManufacturer_Apple, 0, 0
    };
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (comp == NULL) { printf("找不到 HAL 单元\n"); return 0; }

    OSStatus st = AudioComponentInstanceNew(comp, &gInUnit);
    if (st != noErr) { printf("创建单元失败 %d\n", (int)st); return 0; }

    UInt32 one = 1, zero = 0;
    st = AudioUnitSetProperty(gInUnit, kAudioOutputUnitProperty_EnableIO,
                              kAudioUnitScope_Input, 1, &one, sizeof(one));
    if (st != noErr) { printf("启用输入失败 %d\n", (int)st); AudioComponentInstanceDispose(gInUnit); return 0; }
    AudioUnitSetProperty(gInUnit, kAudioOutputUnitProperty_EnableIO,
                         kAudioUnitScope_Output, 0, &zero, sizeof(zero));

    AudioDeviceID dev = 0;
    UInt32 sz = sizeof(dev);
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyDefaultInputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain };
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, &dev) != noErr)
    { printf("取默认输入设备失败\n"); return 0; }
    AudioUnitSetProperty(gInUnit, kAudioOutputUnitProperty_CurrentDevice,
                         kAudioUnitScope_Global, 0, &dev, sizeof(dev));

    AudioStreamBasicDescription fmt;
    sz = sizeof(fmt);
    AudioUnitGetProperty(gInUnit, kAudioUnitProperty_StreamFormat,
                         kAudioUnitScope_Input, 1, &fmt, &sz);
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved;
    fmt.mBitsPerChannel = 32;
    fmt.mBytesPerFrame = 4;
    fmt.mBytesPerPacket = 4;
    fmt.mFramesPerPacket = 1;
    fmt.mChannelsPerFrame = 1;
    fmt.mSampleRate = RATE;
    st = AudioUnitSetProperty(gInUnit, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Output, 1, &fmt, sizeof(fmt));
    if (st != noErr) { printf("设置录音格式失败 %d\n", (int)st); return 0; }

    AURenderCallbackStruct cb = { InputProc, NULL };
    st = AudioUnitSetProperty(gInUnit, kAudioOutputUnitProperty_SetInputCallback,
                              kAudioUnitScope_Global, 0, &cb, sizeof(cb));
    if (st != noErr) { printf("设置回调失败 %d\n", (int)st); return 0; }

    st = AudioUnitInitialize(gInUnit);
    if (st != noErr) { printf("初始化失败 %d\n", (int)st); return 0; }
    st = AudioOutputUnitStart(gInUnit);
    if (st != noErr) { printf("启动录音失败 %d\n", (int)st); return 0; }
    return 1;
}

/* ---------------- 频谱 ---------------- */

static double Goertzel(const float* x, long n, double freq)
{
    double w = 2.0 * M_PI * freq / RATE;
    double c = 2.0 * cos(w), s1 = 0, s2 = 0, s0 = 0;
    for (long i = 0; i < n; i++) { s0 = x[i] + c * s1 - s2; s2 = s1; s1 = s0; }
    double p = s1 * s1 + s2 * s2 - c * s1 * s2;
    return p > 0 ? sqrt(p) / n : 0;
}

static double Rms(const float* x, long n)
{
    double s = 0;
    for (long i = 0; i < n; i++) s += (double)x[i] * x[i];
    return n > 0 ? sqrt(s / n) : 0;
}

/* 加汉宁窗的 Goertzel，用于定位能量到底落在哪个频点 */
static double GoertzelWin(const float* x, long n, double freq)
{
    double w = 2.0 * M_PI * freq / RATE;
    double c = 2.0 * cos(w), s1 = 0, s2 = 0, s0 = 0, wsum = 0;
    for (long i = 0; i < n; i++)
    {
        double win = 0.5 - 0.5 * cos(2.0 * M_PI * i / (n - 1));
        s0 = x[i] * win + c * s1 - s2; s2 = s1; s1 = s0;
        wsum += win;
    }
    double p = s1 * s1 + s2 * s2 - c * s1 * s2;
    return (p > 0 && wsum > 0) ? sqrt(p) * 2.0 / wsum : 0;
}

/* 全频带找主峰：先 20Hz 粗扫，再在命中点 ±20Hz 做 1Hz 精扫。
   用来回答「偏的是生成端还是采集端」——只靠 --both 无法区分。 */
static double DominantFreq(const float* x, long n, double lo, double hi, double* pf)
{
    double best = 0, bf = lo;
    for (double f = lo; f <= hi; f += 20.0)
    {
        double m = GoertzelWin(x, n, f);
        if (m > best) { best = m; bf = f; }
    }
    double from = bf - 20.0 < lo ? lo : bf - 20.0;
    double to   = bf + 20.0 > hi ? hi : bf + 20.0;
    for (double f = from; f <= to; f += 1.0)
    {
        double m = GoertzelWin(x, n, f);
        if (m > best) { best = m; bf = f; }
    }
    if (pf) *pf = bf;
    return best;
}

/* 在 [lo,hi] 内找最大峰，返回频率与幅度 */static double BandPeak(const float* x, long n, double lo, double hi, double* pf)
{
    double best = 0, bf = lo;
    for (double f = lo; f <= hi; f += 2.0)
    {
        double m = GoertzelWin(x, n, f);
        if (m > best) { best = m; bf = f; }
    }
    if (pf) *pf = bf;
    return best;
}
static void SpectrumTop(const float* x, long n, double lo, double hi,
                        double step, int topN, const char* label, double ref)
{
    enum { MAXP = 800 };
    static double fr[MAXP], am[MAXP];
    int cnt = 0;
    for (double f = lo; f <= hi && cnt < MAXP; f += step)
    {
        fr[cnt] = f;
        am[cnt] = GoertzelWin(x, n, f);
        cnt++;
    }
    printf("\n  %s 主峰（%ld 帧 / %.2fs 窗口）:\n", label, n, (double)n / RATE);
    for (int k = 0; k < topN; k++)
    {
        int best = -1; double bv = -1;
        for (int i = 0; i < cnt; i++) if (am[i] > bv) { bv = am[i]; best = i; }
        if (best < 0 || bv <= 0) break;
        double db = bv > 1e-12 ? 20.0 * log10(bv) : -999;
        double rel = ref > 1e-12 ? 20.0 * log10(bv / ref) : 0;
        printf("    %7.0f Hz  幅度 %.7f (%6.1f dBFS, 相对底噪 %+.1f dB)\n", fr[best], bv, db, rel);
        /* 抑制邻域，避免同一个峰重复出现 */
        for (int i = 0; i < cnt; i++)
            if (fabs(fr[i] - fr[best]) < step * 3) am[i] = 0;
    }
}

/* ---------------- 播音 ---------------- */

static AudioUnit gOutUnit = NULL;
static double gPhase = 0, gFreq = 440;
static float  gLevel = 0.5f;
static volatile int gPlayOn = 0;
static volatile uint64_t gOutFrames = 0;
static volatile int gDiagDone = 0;

static OSStatus OutProc(void* ref, AudioUnitRenderActionFlags* flags,
                        const AudioTimeStamp* ts, UInt32 bus,
                        UInt32 nFrames, AudioBufferList* io)
{
    (void)ref; (void)flags; (void)ts; (void)bus;
    gOutFrames += nFrames;

    if (!gDiagDone)
    {
        gDiagDone = 1;
        printf("  [diag] buffers=%u inFrames=%u\n", io->mNumberBuffers, nFrames);
        for (UInt32 b = 0; b < io->mNumberBuffers; b++)
            printf("  [diag]   buf%u: ch=%u bytes=%u\n", b,
                   io->mBuffers[b].mNumberChannels, io->mBuffers[b].mDataByteSize);
    }

    for (UInt32 b = 0; b < io->mNumberBuffers; b++)
    {
        float* out = (float*)io->mBuffers[b].mData;
        if (out == NULL) continue;
        UInt32 ch = io->mBuffers[b].mNumberChannels;
        if (ch == 0) ch = 1;
        for (UInt32 f = 0; f < nFrames; f++)
        {
            float v = gPlayOn ? (float)(sin(gPhase) * gLevel) : 0.0f;
            gPhase += 2.0 * M_PI * gFreq / RATE;
            if (gPhase > 2.0 * M_PI) gPhase -= 2.0 * M_PI;
            for (UInt32 c = 0; c < ch; c++) out[(size_t)f * ch + c] = v;
        }
    }
    return noErr;
}

static int FindDevice(const char* hint, AudioDeviceID* out)
{
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyDevices,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain };
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &sz) != noErr) return 0;
    AudioDeviceID* devs = malloc(sz);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, devs);
    UInt32 n = sz / sizeof(AudioDeviceID);
    int hits = 0;
    for (UInt32 i = 0; i < n; i++)
    {
        AudioObjectPropertyAddress sa = { kAudioDevicePropertyStreams,
                                          kAudioObjectPropertyScopeOutput,
                                          kAudioObjectPropertyElementMain };
        UInt32 ss = 0;
        AudioObjectGetPropertyDataSize(devs[i], &sa, 0, NULL, &ss);
        if (ss == 0) continue;

        AudioObjectPropertyAddress na = { kAudioObjectPropertyName,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        CFStringRef name = NULL; UInt32 ns = sizeof(name);
        if (AudioObjectGetPropertyData(devs[i], &na, 0, NULL, &ns, &name) != noErr) continue;
        char cname[256] = {0};
        CFStringGetCString(name, cname, sizeof(cname), kCFStringEncodingUTF8);
        CFRelease(name);

        if (strstr(cname, hint) != NULL) { *out = devs[i]; hits++; }
        else if (hits == 0) { /* 继续找 */ }
    }
    free(devs);
    return hits;
}

static int ToneOpen(const char* hint)
{
    AudioDeviceID dev = 0;
    int hits = FindDevice(hint, &dev);
    if (hits == 0) { printf("找不到输出设备 \"%s\"\n", hint); return 0; }
    printf("目标设备: %s (id=%u)\n", hint, dev);

    AudioComponentDescription desc = {
        kAudioUnitType_Output, kAudioUnitSubType_HALOutput,
        kAudioUnitManufacturer_Apple, 0, 0
    };
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (comp == NULL) return 0;
    if (AudioComponentInstanceNew(comp, &gOutUnit) != noErr) return 0;

    UInt32 one = 1, zero = 0;
    AudioUnitSetProperty(gOutUnit, kAudioOutputUnitProperty_EnableIO,
                         kAudioUnitScope_Output, 0, &one, sizeof(one));
    AudioUnitSetProperty(gOutUnit, kAudioOutputUnitProperty_EnableIO,
                         kAudioUnitScope_Input, 1, &zero, sizeof(zero));
    AudioUnitSetProperty(gOutUnit, kAudioOutputUnitProperty_CurrentDevice,
                         kAudioUnitScope_Global, 0, &dev, sizeof(dev));

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = RATE;
    fmt.mFormatID = kAudioFormatLinearPCM;
    /* 与 machead-forward 保持一致：交错。非交错会让 HAL 给出多个 buffer，
       而渲染回调里每个 buffer 都推进相位，等于把时间轴掰断。 */
    fmt.mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsPacked;
    fmt.mFramesPerPacket = 1;
    fmt.mChannelsPerFrame = 2;
    fmt.mBitsPerChannel = 32;
    fmt.mBytesPerFrame = 8;
    fmt.mBytesPerPacket = 8;
    OSStatus st = AudioUnitSetProperty(gOutUnit, kAudioUnitProperty_StreamFormat,
                                       kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
    if (st != noErr) { printf("设置播放格式失败 %d\n", (int)st); return 0; }

    AURenderCallbackStruct cb = { OutProc, NULL };
    AudioUnitSetProperty(gOutUnit, kAudioUnitProperty_SetRenderCallback,
                         kAudioUnitScope_Input, 0, &cb, sizeof(cb));

    if (AudioUnitInitialize(gOutUnit) != noErr) { printf("播放单元初始化失败\n"); return 0; }
    return 1;
}

int main(int argc, char** argv)
{
    const char* mode = "--mic";
    const char* devHint = "P2415Q";
    double secs = 3, freq = 440;

    for (int i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "--mic")) mode = "--mic";
        else if (!strcmp(argv[i], "--tone")) mode = "--tone";
        else if (!strcmp(argv[i], "--both")) mode = "--both";
        else if (!strcmp(argv[i], "--device") && i + 1 < argc) devHint = argv[++i];
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) secs = atof(argv[++i]);
        else if (!strcmp(argv[i], "--freq") && i + 1 < argc) freq = atof(argv[++i]);
    }
    if (secs > MAX_SEC) secs = MAX_SEC;

    gRec = calloc((size_t)MAX_FRAMES, sizeof(float));
    if (!gRec) return 2;

    if (!MicOpen()) { printf("❌ 麦克风打开失败\n"); return 2; }
    printf("🎤 麦克风已启动（默认输入设备）\n");

    if (!strcmp(mode, "--mic"))
    {
        gRecFrames = 0; gRecOn = 1;
        usleep((useconds_t)(secs * 1e6));
        gRecOn = 0;

        fprintf(stderr, "\r%*s\r", 40, "");
        if (gRecFrames < (long)(secs * RATE * 0.5))
        {
            printf("⚠️ 只收到 %ld 帧（期望 %ld）——可能被 TCC 拦或设备没跑\n",
                   gRecFrames, (long)(secs * RATE));
        }
        long n = gRecFrames;
        double rms = Rms(gRec, n);
        printf("\n录音 %ld 帧 (%.1f s)\n", n, n / RATE);
        printf("  整体 RMS = %.8f  (%.1f dBFS)\n", rms, rms > 0 ? 20 * log10(rms) : -999.0);

        int silent = 1;
        for (long i = 0; i < n; i++) if (fabsf(gRec[i]) > 1e-7f) { silent = 0; break; }
        printf("  样本是否全为 0: %s\n", silent ? "是 ❗️(多半是麦克风权限未授予)" : "否 ✅");

        double g440 = Goertzel(gRec, n, 440), g660 = Goertzel(gRec, n, 660);
        printf("  440Hz=%.6f  660Hz=%.6f\n", g440, g660);

        /* 找主峰：用来判定「偏的是生成端还是采集端」 */
        {
            double pf = 0;
            double pk = DominantFreq(gRec, n > 32768 ? 32768 : n, 100, 4000, &pf);
            printf("  主峰 %.1f Hz (幅度 %.6f)\n", pf, pk);
        }

        AudioOutputUnitStop(gInUnit);
        AudioComponentInstanceDispose(gInUnit);
        free(gRec);
        return silent ? 3 : 0;
    }

    /* --both / --tone */
    if (!ToneOpen(devHint))
    {
        AudioOutputUnitStop(gInUnit);
        AudioComponentInstanceDispose(gInUnit);
        free(gRec);
        return 2;
    }

    gFreq = freq;
    gRecFrames = 0;

    /* 先录 0.6 秒底噪，再播音 */
    gRecOn = 1;
    usleep(600000);
    long baseline = gRecFrames;

    gPlayOn = 1;
    AudioOutputUnitStart(gOutUnit);

    /* 播放中途采样一次设备运行状态，确认流真的落在目标设备上 */
    usleep(1000000);
    printf("\n--- 播放中（约 1 秒）各输出设备运行状态 ---\n");
    {
        AudioObjectPropertyAddress da = { kAudioHardwarePropertyDevices,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        UInt32 dsz = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &da, 0, NULL, &dsz) == noErr)
        {
            AudioDeviceID* dv = malloc(dsz);
            AudioObjectGetPropertyData(kAudioObjectSystemObject, &da, 0, NULL, &dsz, dv);
            UInt32 dn = dsz / sizeof(AudioDeviceID);
            for (UInt32 i = 0; i < dn; i++)
            {
                AudioObjectPropertyAddress sa = { kAudioDevicePropertyStreams,
                                                  kAudioObjectPropertyScopeOutput,
                                                  kAudioObjectPropertyElementMain };
                UInt32 ss = 0;
                AudioObjectGetPropertyDataSize(dv[i], &sa, 0, NULL, &ss);
                if (ss == 0) continue;

                AudioObjectPropertyAddress na = { kAudioObjectPropertyName,
                                                  kAudioObjectPropertyScopeGlobal,
                                                  kAudioObjectPropertyElementMain };
                CFStringRef nm = NULL; UInt32 ns = sizeof(nm);
                char cname[256] = "?";
                if (AudioObjectGetPropertyData(dv[i], &na, 0, NULL, &ns, &nm) == noErr)
                {
                    CFStringGetCString(nm, cname, sizeof(cname), kCFStringEncodingUTF8);
                    CFRelease(nm);
                }
                UInt32 running = 0;
                u32(dv[i], kAudioDevicePropertyDeviceIsRunningSomewhere,
                    kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain, &running);
                printf("  %-28s id=%-4u running=%s\n", cname, dv[i], running ? "YES ◀ 在出声" : "no");
            }
            free(dv);
        }
    }

    if (secs > 1.0) usleep((useconds_t)((secs - 1.0) * 1e6));
    gPlayOn = 0;
    gRecOn = 0;
    AudioOutputUnitStop(gOutUnit);

    long n = gRecFrames;
    long playFrom = baseline > 0 ? baseline : 0;
    long playN = n - playFrom;
    if (playN < RATE * 0.3) { printf("⚠️ 播放段录音过短 (%ld 帧)\n", playN); }

    double rmsBase = Rms(gRec, baseline);
    double rmsPlay = Rms(gRec + playFrom, playN);
    double gBase = Goertzel(gRec, baseline > 0 ? baseline : 1, freq);
    double gPlay = Goertzel(gRec + playFrom, playN > 0 ? playN : 1, freq);

    printf("\n--- 物理回录结果 ---\n");
    /* 实际渲染帧率：若设备没按 48000 消费，音高就会整体偏移 */
    if (secs > 0.5)
        printf("实测帧率    : %llu 帧 / %.1f s = %.0f 帧/s（期望 48000）\n",
               (unsigned long long)gOutFrames, secs, (double)gOutFrames / secs);
    printf("设备        : %s\n", devHint);
    printf("测试频率    : %.0f Hz\n", freq);
    printf("录音总帧    : %ld (%.1f s)\n", n, n / RATE);
    printf("底噪 RMS    : %.8f (%.1f dBFS)\n", rmsBase, rmsBase > 0 ? 20 * log10(rmsBase) : -999.0);
    printf("播放段 RMS  : %.8f (%.1f dBFS)\n", rmsPlay, rmsPlay > 0 ? 20 * log10(rmsPlay) : -999.0);
    printf("%.0fHz 能量  : 底噪 %.8f → 播放中 %.8f  (%.1f 倍)\n",
           freq, gBase, gPlay, gBase > 1e-9 ? gPlay / gBase : 0.0);

    /* 判定以「目标频带内的峰值相对底噪的增益」为准。
       不能只比单一频点：本机录音链存在约 6% 的系统性频率偏移
       （对照实验：同一 440Hz 送 MacBook 扬声器也录成 412Hz），
       死盯 440 精确值会把真实出声误判成没声。 */
    long win = 32768;
    if (win > playN) win = playN;
    long mid = playFrom + playN / 2 - win / 2;
    if (mid < 0) mid = playFrom;
    if (mid + win > n) mid = n - win;

    double pfPlay = 0, pfBase = 0;
    double playPeak = (win > 1024 && mid >= 0)
                    ? BandPeak(gRec + mid, win, freq * 0.88, freq * 1.08, &pfPlay) : 0;
    double basePeak = baseline > 8192
                    ? BandPeak(gRec, (baseline > 32768 ? 32768 : baseline), freq * 0.88, freq * 1.08, &pfBase)
                    : 1e-9;
    if (basePeak < 1e-9) basePeak = 1e-9;
    double gainDb = playPeak > 0 ? 20.0 * log10(playPeak / basePeak) : -999.0;

    printf("\n频带峰     : 底噪 %.7f @%.0fHz → 播放中 %.7f @%.0fHz  (增益 %+.1f dB)\n",
           basePeak, pfBase, playPeak, pfPlay, gainDb);

    printf("\n判定: ");
    if (rmsPlay < 1e-7) printf("❌ 播放段几乎无声——物理链路没通（音箱/线缆/OSD 音量）\n");
    else if (gainDb >= 20.0) printf("✅ 目标频带增益 %+.1f dB —— 声音真的出来了\n", gainDb);
    else if (gainDb >= 10.0) printf("⚠️ 目标频带只涨 %+.1f dB —— 有声音但很轻，建议调高音箱音量\n", gainDb);
    else printf("❌ 目标频带无抬升（%+.1f dB）—— 帧送到了但空气里没声\n", gainDb);

    /* 主峰定位：确认空气里的能量究竟在哪个频率 */
    {
        if (win > 1024 && mid >= 0)
        {
            /* 先精扫目标频率 ±120Hz，步长 2Hz —— 用来识别采样率错配造成的整体缩放 */
            double lo = freq - 120, hi = freq + 120;
            if (lo < 40) lo = 40;
            SpectrumTop(gRec + mid, win, lo, hi, 2, 4, "播放段精扫", gBase);
            SpectrumTop(gRec + mid, win, 60, 4000, 10, 5, "播放段全扫", gBase);
        }
        if (baseline > 32768)
            SpectrumTop(gRec, 32768, 60, 4000, 10, 3, "底噪段", gBase);
    }

    AudioOutputUnitStop(gInUnit);
    AudioComponentInstanceDispose(gInUnit);
    free(gRec);
    return (gainDb >= 20.0) ? 0 : 1;
}
