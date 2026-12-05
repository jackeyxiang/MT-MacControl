/*
 * machead-volume.c —— 虚拟设备音量读写（P2.5）
 *
 * 为什么单独做一个命令行工具：
 *   1. 验证「拖音量滑块 → DELL 那边真的变响」这条链是否成立，需要能从脚本里
 *      精确设定音量、再读回确认，而不是靠人去拖滑块。
 *   2. 新装的虚拟设备第一次出现时，macOS 可能把音量恢复成一个极低的值
 *      （实测出现过 0.0278 ≈ -31 dB）。此时整条链都通、日志全绿，但人耳听不到，
 *      极容易被误判成「驱动没工作」。安装脚本需要在装完后兜一次底。
 *
 * 用法：
 *   machead-volume                 打印当前音量（不含参数只读不写）
 *   machead-volume 0.7             设为 0.7 并读回确认
 *   machead-volume --device Foo 0.5 指定设备名（子串匹配）
 */

#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

    UInt32 count = size / sizeof(AudioObjectID);
    AudioObjectID* ids = (AudioObjectID*)malloc(size);
    if (ids == NULL) return 0;
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids);
    count = size / sizeof(AudioObjectID);

    AudioObjectID found = 0;
    char name[256];
    for (UInt32 i = 0; i < count; i++)
    {
        CopyName(ids[i], name, sizeof(name));
        if (strstr(name, hint) != NULL) { found = ids[i]; break; }
    }
    free(ids);
    return found;
}

int main(int argc, char** argv)
{
    const char* hint  = "MacHead";
    const char* value = NULL;

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc)       hint  = argv[++i];
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            printf("用法: machead-volume [--device 名称子串] [音量 0.0~1.0]\n"
                   "  不带音量 = 只读；带音量 = 设值并读回确认\n");
            return 0;
        }
        else value = argv[i];
    }

    AudioObjectID dev = FindDevice(hint);
    if (dev == 0)
    {
        fprintf(stderr, "找不到设备（匹配 \"%s\"）—— 驱动没装？先 sudo ./driver/forward-test.sh\n", hint);
        return 2;
    }

    char name[256];
    CopyName(dev, name, sizeof(name));
    printf("设备: [%u] %s\n", dev, name);

    int writable = 0;
    int shown = 0;
    for (UInt32 e = 0; e < 4; e++)
    {
        AudioObjectPropertyAddress va = { kAudioDevicePropertyVolumeScalar,
                                          kAudioObjectPropertyScopeOutput, e };
        Boolean settable = false;
        if (AudioObjectIsPropertySettable(dev, &va, &settable) != noErr) continue;

        Float32 cur = -1.0f;
        UInt32 size = sizeof(cur);
        int readable = (AudioObjectGetPropertyData(dev, &va, 0, NULL, &size, &cur) == noErr);

        // 只在意真的暴露了音量的元件；其余 element 读不到属正常（HAL 只代理主控）
        if (!readable && !settable) continue;
        shown++;
        if (settable) writable = 1;

        printf("  element %u: ", e);
        if (readable) printf("%.4f（%.1f dB）", cur, 20.0 * log10(cur > 1e-6f ? cur : 1e-6f));
        else          printf("n/a");
        printf("  %s\n", settable ? "可写" : "只读");

        if (value != NULL && settable && readable)
        {
            Float32 want = (Float32)atof(value);
            if (want < 0.0f) want = 0.0f;
            if (want > 1.0f) want = 1.0f;

            if (AudioObjectSetPropertyData(dev, &va, 0, NULL, sizeof(want), &want) != noErr)
            {
                fprintf(stderr, "  ❌ 设置失败（driver 可能没实现 SetVolume）\n");
                return 3;
            }
            Float32 back = -1.0f;
            UInt32 bsz = sizeof(back);
            AudioObjectGetPropertyData(dev, &va, 0, NULL, &bsz, &back);
            printf("  → 设为 %.4f，读回 %.4f %s\n", want, back,
                   (fabsf(back - want) < 0.005f) ? "✅" : "⚠️ 读回值不一致");
            if (fabsf(back - want) >= 0.005f) return 4;
        }
    }

    if (shown == 0)
    {
        fprintf(stderr, "❌ 该设备没有任何音量属性 —— 系统音量对它无效\n");
        return 5;
    }
    if (!writable)
    {
        fprintf(stderr, "❌ 音量属性全都不可写 —— 软件音量这条路没通\n");
        return 6;
    }
    return 0;
}
