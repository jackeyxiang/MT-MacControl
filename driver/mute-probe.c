/*
 * mute-probe.c —— 静音读值探针的「客户端侧」工具（P1-9 验证用）
 *
 * 要回答的问题：
 *   本驱动在静音时把 VolumeScalar 读成 0，而 VolumeDecibels 仍返回真实音量。
 *   若某个客户端做「读标量 → 改一点 → 写回」，读到的 0 就会被写回，
 *   把真实音量烧成 0；之后解除静音就是彻底无声，用户只会觉得「声音丢了」。
 *
 * 这个工具做三件事：
 *   1. 打印三条读路径在同一时刻的实际返回值（device scalar / device dB / control scalar），
 *      用于证明「不对称」是否真的存在；
 *   2. 能设/清静音，让验证脚本不依赖人去点控制中心；
 *   3. 能**故意模拟**一个读-改-写客户端（--echo-back / --nudge），
 *      用来确认驱动的探针真的抓得到（否则「计数为 0」可能只是仪表坏了）。
 *
 * 用法：
 *   mute-probe                     只读：打印静音状态与三条读路径
 *   mute-probe --mute 1            设静音
 *   mute-probe --mute 0            解除静音
 *   mute-probe --echo-back         读 device VolumeScalar 后原样写回（最坏情况客户端）
 *   mute-probe --nudge 0.0625      读到值加上 delta 写回（滑块微调类客户端）
 *   mute-probe --device Foo        指定设备名子串（默认 "MacHead"）
 *
 * 退出码：0 正常；2 找不到设备；3 属性不可读写。
 */
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void CopyName(AudioObjectID obj, char* out, size_t n)
{
    out[0] = '\0';
    AudioObjectPropertyAddress a = { kAudioObjectPropertyName,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain };
    CFStringRef s = NULL;
    UInt32 size = sizeof(s);
    if (AudioObjectGetPropertyData(obj, &a, 0, NULL, &size, &s) == noErr && s != NULL)
    {
        CFStringGetCString(s, out, (CFIndex)n, kCFStringEncodingUTF8);
        CFRelease(s);
    }
}

static AudioObjectID FindDevice(const char* hint)
{
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyDevices,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size) != noErr)
        return 0;

    AudioObjectID* ids = (AudioObjectID*)malloc(size);
    if (ids == NULL) return 0;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids) != noErr)
    {
        free(ids);
        return 0;
    }

    AudioObjectID found = 0;
    char name[256];
    const UInt32 count = size / sizeof(AudioObjectID);
    for (UInt32 i = 0; i < count; i++)
    {
        CopyName(ids[i], name, sizeof(name));
        if (strstr(name, hint) != NULL) { found = ids[i]; break; }
    }
    free(ids);
    return found;
}

// 设备级主控（element 0 / kAudioObjectPropertyElementMain）
static int ReadScalar(AudioObjectID dev, Float32* out)
{
    AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeScalar,
                                     kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain };
    UInt32 size = sizeof(*out);
    return (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, out) == noErr);
}

static int WriteScalar(AudioObjectID dev, Float32 v)
{
    AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeScalar,
                                     kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain };
    return (AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof(v), &v) == noErr);
}

static int ReadDecibels(AudioObjectID dev, Float32* out)
{
    AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeDecibels,
                                     kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain };
    UInt32 size = sizeof(*out);
    return (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, out) == noErr);
}

static int ReadMute(AudioObjectID dev, UInt32* out)
{
    AudioObjectPropertyAddress a = { kAudioDevicePropertyMute,
                                     kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain };
    UInt32 size = sizeof(*out);
    return (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, out) == noErr);
}

static int WriteMute(AudioObjectID dev, UInt32 v)
{
    AudioObjectPropertyAddress a = { kAudioDevicePropertyMute,
                                     kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain };
    Boolean settable = false;
    if (AudioObjectIsPropertySettable(dev, &a, &settable) != noErr || !settable) return 0;
    return (AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof(v), &v) == noErr);
}

// 音量控制对象（kAudioVolumeControlClassID）的标量值：静音时同样返回 0
static int ReadControlScalar(AudioObjectID dev, Float32* out)
{
    AudioObjectPropertyAddress la = { kAudioObjectPropertyControlList,
                                      kAudioObjectPropertyScopeGlobal,
                                      kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &la, 0, NULL, &size) != noErr || size == 0) return 0;

    AudioObjectID* ctrls = (AudioObjectID*)malloc(size);
    if (ctrls == NULL) return 0;
    if (AudioObjectGetPropertyData(dev, &la, 0, NULL, &size, ctrls) != noErr)
    {
        free(ctrls);
        return 0;
    }

    int ok = 0;
    const UInt32 n = size / sizeof(AudioObjectID);
    for (UInt32 i = 0; i < n; i++)
    {
        AudioClassID cls = 0;
        AudioObjectPropertyAddress ca = { kAudioObjectPropertyClass,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        UInt32 cs = sizeof(cls);
        if (AudioObjectGetPropertyData(ctrls[i], &ca, 0, NULL, &cs, &cls) != noErr) continue;
        if (cls != kAudioVolumeControlClassID) continue;

        AudioObjectPropertyAddress va = { kAudioLevelControlPropertyScalarValue,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        UInt32 vs = sizeof(*out);
        if (AudioObjectGetPropertyData(ctrls[i], &va, 0, NULL, &vs, out) == noErr) ok = 1;
        break;
    }
    free(ctrls);
    return ok;
}

int main(int argc, char** argv)
{
    const char* hint = "MacHead";
    int wantMute = -1;
    int echoBack = 0;
    int hasNudge = 0;
    double nudge = 0.0;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) hint = argv[++i];
        else if (strcmp(argv[i], "--mute") == 0 && i + 1 < argc) wantMute = atoi(argv[++i]);
        else if (strcmp(argv[i], "--echo-back") == 0) echoBack = 1;
        else if (strcmp(argv[i], "--nudge") == 0 && i + 1 < argc) { nudge = atof(argv[++i]); hasNudge = 1; }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            printf("用法: mute-probe [--device 子串] [--mute 0|1] [--echo-back] [--nudge Δ]\n"
                   "  不带动作 = 只读打印；--echo-back / --nudge 会主动写回，用于验证探针有效\n");
            return 0;
        }
    }

    const AudioObjectID dev = FindDevice(hint);
    if (dev == 0)
    {
        fprintf(stderr, "找不到设备（匹配 \"%s\"）\n", hint);
        return 2;
    }

    char name[256];
    CopyName(dev, name, sizeof(name));

    if (wantMute >= 0)
    {
        if (!WriteMute(dev, wantMute ? 1u : 0u))
        {
            fprintf(stderr, "写 mute 失败（属性不可写？）\n");
            return 3;
        }
        printf("[%u] %s  静音已设为 %d\n", dev, name, wantMute ? 1 : 0);
        // 给 HAL 一点时间把广播走完，避免紧接着的读数还是旧值
        usleep(120 * 1000);
    }

    UInt32 muted = 0;
    const int hasMute = ReadMute(dev, &muted);

    if (echoBack || hasNudge)
    {
        Float32 cur = 1.0f;
        if (!ReadScalar(dev, &cur))
        {
            fprintf(stderr, "读 VolumeScalar 失败，无法模拟读-改-写\n");
            return 3;
        }
        Float32 want = echoBack ? cur : (Float32)(cur + nudge);
        if (want < 0.0f) want = 0.0f;
        if (want > 1.0f) want = 1.0f;
        if (!WriteScalar(dev, want))
        {
            fprintf(stderr, "写 VolumeScalar 失败\n");
            return 3;
        }
        printf("模拟客户端：读到 %.4f → 写回 %.4f%s\n", cur, want,
               echoBack ? "（原样回声）" : "（微调）");
        usleep(60 * 1000);
    }

    Float32 scalar = -1.0f, db = -1.0f, ctrl = -1.0f;
    const int okScalar = ReadScalar(dev, &scalar);
    const int okDb     = ReadDecibels(dev, &db);
    const int okCtrl   = ReadControlScalar(dev, &ctrl);

    printf("[%u] %s\n", dev, name);
    printf("  静音            : %s\n",
           hasMute ? (muted ? "是 (1)" : "否 (0)") : "n/a");
    if (okScalar)
        printf("  device scalar   : %.4f%s\n", scalar,
               scalar <= 1e-6f ? "   ← 读出 0，客户端可能据此写回" : "");
    else
        printf("  device scalar   : n/a\n");
    if (okDb) printf("  device decibels : %.2f dB\n", db);
    if (okCtrl) printf("  control scalar  : %.4f\n", ctrl);

    return 0;
}
