/*
 * tone-source.c
 * P1 验证工具：把一段测试音**定向**送到 MacHead 虚拟设备，制造 IO 流量。
 *
 * 为什么不用「把虚拟设备设为默认输出」：
 *   设默认输出会影响全系统（P1 还没做转发，一切声音都会消失），风险高且难以恢复。
 *   这里用 AUHAL 显式绑定目标设备 ID，只让本进程的测试音流向虚拟设备，
 *   系统默认输出完全不动 —— 测完 Ctrl-C 即可，零残留。
 *
 * 用法：
 *   ./build/tone-source                 # 左 440Hz / 右 660Hz，5 秒
 *   ./build/tone-source --seconds 10
 *   ./build/tone-source --level 0.3     # 幅度 0.3（默认 0.25，避免太刺耳）
 *   ./build/tone-source --silent        # 输出全 0（测链路是否通，但不出声）
 */

#include <CoreAudio/CoreAudio.h>
#include <AudioUnit/AudioUnit.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>

#define kTargetUID "MacHeadVirtualAudioDevice_UID"
#define kRate      48000.0
#define kChannels  2

static volatile sig_atomic_t gStop = 0;
static void OnSignal(int sig) { (void)sig; gStop = 1; }

static double gPhase[2] = { 0.0, 0.0 };
static double gFreq[2]  = { 440.0, 660.0 };
static float  gLevel    = 0.25f;
static int    gSilent   = 0;
static uint64_t gRendered = 0;

static OSStatus RenderProc(void* inRefCon,
                           AudioUnitRenderActionFlags* ioActionFlags,
                           const AudioTimeStamp* inTimeStamp,
                           UInt32 inBusNumber,
                           UInt32 inNumberFrames,
                           AudioBufferList* ioData)
{
    (void)inRefCon; (void)ioActionFlags; (void)inTimeStamp; (void)inBusNumber;

    for (UInt32 b = 0; b < ioData->mNumberBuffers; b++)
    {
        float* out = (float*)ioData->mBuffers[b].mData;
        if (out == NULL) continue;
        for (UInt32 i = 0; i < inNumberFrames; i++)
        {
            for (UInt32 ch = 0; ch < kChannels; ch++)
            {
                float v = 0.0f;
                if (!gSilent)
                {
                    v = gLevel * (float)sin(gPhase[ch] * 2.0 * M_PI);
                    gPhase[ch] += gFreq[ch] / kRate;
                    if (gPhase[ch] >= 1.0) gPhase[ch] -= 1.0;
                }
                out[i * kChannels + ch] = v;
            }
        }
    }
    gRendered += inNumberFrames;
    return noErr;
}

//--------------------------------------------------------------------------------------------------

static AudioDeviceID FindDeviceByUID(const char* uid, char* outName, size_t nameSize)
{
    AudioObjectPropertyAddress pa = { kAudioHardwarePropertyDevices,
                                      kAudioObjectPropertyScopeGlobal,
                                      kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &pa, 0, NULL, &size) != noErr)
        return kAudioObjectUnknown;

    UInt32 count = size / sizeof(AudioDeviceID);
    AudioDeviceID* devs = (AudioDeviceID*)malloc(size);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, NULL, &size, devs) != noErr)
    {
        free(devs);
        return kAudioObjectUnknown;
    }

    AudioDeviceID found = kAudioObjectUnknown;
    for (UInt32 i = 0; i < count; i++)
    {
        CFStringRef cfUID = NULL;
        UInt32 us = sizeof(cfUID);
        AudioObjectPropertyAddress ua = { kAudioDevicePropertyDeviceUID,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        if (AudioObjectGetPropertyData(devs[i], &ua, 0, NULL, &us, &cfUID) != noErr || cfUID == NULL)
            continue;

        char buf[256] = "";
        CFStringGetCString(cfUID, buf, sizeof(buf), kCFStringEncodingUTF8);
        CFRelease(cfUID);

        if (strcmp(buf, uid) != 0) continue;

        found = devs[i];
        if (outName != NULL)
        {
            CFStringRef cfName = NULL;
            UInt32 ns = sizeof(cfName);
            AudioObjectPropertyAddress na = { kAudioObjectPropertyName,
                                              kAudioObjectPropertyScopeGlobal,
                                              kAudioObjectPropertyElementMain };
            if (AudioObjectGetPropertyData(found, &na, 0, NULL, &ns, &cfName) == noErr && cfName)
            {
                CFStringGetCString(cfName, outName, (CFIndex)nameSize, kCFStringEncodingUTF8);
                CFRelease(cfName);
            }
            else
            {
                snprintf(outName, nameSize, "?");
            }
        }
        break;
    }
    free(devs);
    return found;
}

static void Usage(void)
{
    printf("用法: tone-source [选项]\n");
    printf("  --seconds N   播放时长，默认 5 秒\n");
    printf("  --level F     幅度 0~1，默认 0.25\n");
    printf("  --silent      输出静音（测链路不出声）\n");
    printf("  --freq L R    左/右声道频率，默认 440 660\n");
}

int main(int argc, char** argv)
{
    double seconds = 5.0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) seconds = atof(argv[++i]);
        else if (strcmp(argv[i], "--level") == 0 && i + 1 < argc) gLevel = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--silent") == 0) gSilent = 1;
        else if (strcmp(argv[i], "--freq") == 0 && i + 2 < argc)
        {
            gFreq[0] = atof(argv[++i]);
            gFreq[1] = atof(argv[++i]);
        }
        else { Usage(); return 2; }
    }

    signal(SIGINT, OnSignal);
    signal(SIGTERM, OnSignal);

    char devName[256] = "?";
    AudioDeviceID dev = FindDeviceByUID(kTargetUID, devName, sizeof(devName));
    if (dev == kAudioObjectUnknown)
    {
        fprintf(stderr, "❌ 找不到 MacHead 虚拟设备（UID=%s）\n", kTargetUID);
        fprintf(stderr, "   → 驱动没装载？先跑 sudo ./driver/gate-test.sh --keep\n");
        return 1;
    }
    printf("目标设备 : %s (ID %u)\n", devName, (unsigned)dev);

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (comp == NULL) { fprintf(stderr, "❌ 找不到 HAL 输出 AudioUnit\n"); return 1; }

    AudioUnit unit = NULL;
    OSStatus st = AudioComponentInstanceNew(comp, &unit);
    if (st != noErr) { fprintf(stderr, "❌ 创建 AudioUnit 失败: %d\n", (int)st); return 1; }

    // 只设输出，不启用输入（避免触发麦克风权限）
    UInt32 enable = 1, disable = 0;
    AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &enable, sizeof(enable));
    AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 0, &disable, sizeof(disable));

    st = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_CurrentDevice,
                              kAudioUnitScope_Global, 0, &dev, sizeof(dev));
    if (st != noErr) { fprintf(stderr, "❌ 绑定设备失败: %d\n", (int)st); goto fail; }

    // 直接把设备格式（48k float32 interleaved stereo）设到 AU 的输入侧
    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = kRate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    fmt.mChannelsPerFrame = kChannels;
    fmt.mBitsPerChannel = 32;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = kChannels * sizeof(float);
    fmt.mBytesPerPacket = fmt.mBytesPerFrame;

    st = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                              kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
    if (st != noErr)
    {
        fprintf(stderr, "⚠️ 设置 48k/2ch 格式失败: %d，让 AU 自行协商\n", (int)st);
    }

    AURenderCallbackStruct cb;
    cb.inputProc = RenderProc;
    cb.inputProcRefCon = NULL;
    st = AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback,
                              kAudioUnitScope_Input, 0, &cb, sizeof(cb));
    if (st != noErr) { fprintf(stderr, "❌ 设置回调失败: %d\n", (int)st); goto fail; }

    st = AudioUnitInitialize(unit);
    if (st != noErr) { fprintf(stderr, "❌ AudioUnitInitialize 失败: %d\n", (int)st); goto fail; }

    st = AudioOutputUnitStart(unit);
    if (st != noErr) { fprintf(stderr, "❌ 启动输出失败: %d\n", (int)st); goto fail; }

    printf("音源     : %s %0.0fHz / 右 %0.0fHz，幅度 %.2f\n",
           gSilent ? "静音" : "正弦", gFreq[0], gFreq[1], gLevel);
    printf("时长     : %.1f 秒（Ctrl-C 提前结束）\n", seconds);
    printf("注意     : 系统默认输出没有被改动\n");
    fflush(stdout);

    struct timespec ts = { 0, 50 * 1000 * 1000 };   // 50ms
    double start = (double)time(NULL);
    while (!gStop)
    {
        nanosleep(&ts, NULL);
        if ((double)time(NULL) - start >= seconds) break;
    }

    AudioOutputUnitStop(unit);
    AudioUnitUninitialize(unit);
    AudioComponentInstanceDispose(unit);

    printf("\n已渲染 %llu 帧 (%.2f 秒音频)\n",
           (unsigned long long)gRendered, (double)gRendered / kRate);
    return 0;

fail:
    AudioComponentInstanceDispose(unit);
    return 1;
}
