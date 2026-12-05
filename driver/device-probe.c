/*
 * device-probe.c —— 直接向 coreaudiod 查询当前所有音频设备
 *
 * 为什么不用 system_profiler：
 *   system_profiler 慢（每次 1~3 秒）、有缓存、且只输出人类可读文本，
 *   在 gate-test 里做轮询既不可靠也难判定。本工具直接走 HAL API，
 *   毫秒级返回设备名 / UID / 传输类型 / 音量是否可写。
 *
 * 用法：
 *   ./build/device-probe            # 表格输出全部设备
 *   ./build/device-probe --name "MacHead Virtual Output"   # 命中返回 0，否则 1
 */

#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <string.h>

static void CopyStringProperty(AudioObjectID obj, AudioObjectPropertySelector sel,
                               char* out, size_t outSize)
{
    out[0] = '\0';
    AudioObjectPropertyAddress addr = { sel, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain };
    CFStringRef value = NULL;
    UInt32 size = sizeof(value);
    OSStatus st = AudioObjectGetPropertyData(obj, &addr, 0, NULL, &size, &value);
    if (st == noErr && value != NULL)
    {
        CFStringGetCString(value, out, (CFIndex)outSize, kCFStringEncodingUTF8);
        CFRelease(value);
    }
}

static UInt32 CopyUInt32Property(AudioObjectID obj, AudioObjectPropertySelector sel, UInt32 fallback)
{
    AudioObjectPropertyAddress addr = { sel, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain };
    UInt32 value = fallback;
    UInt32 size = sizeof(value);
    if (AudioObjectGetPropertyData(obj, &addr, 0, NULL, &size, &value) != noErr) return fallback;
    return value;
}

int main(int argc, char** argv)
{
    const char* matchName = NULL;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) matchName = argv[++i];
    }

    AudioObjectPropertyAddress addr = { kAudioHardwarePropertyDevices,
                                        kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr)
    {
        printf("无法读取设备列表（coreaudiod 未响应）\n");
        return 2;
    }

    UInt32 count = size / (UInt32)sizeof(AudioObjectID);
    AudioObjectID* devices = (AudioObjectID*)malloc(size);
    if (devices == NULL) return 2;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, devices) != noErr)
    {
        printf("读取设备列表失败\n");
        free(devices);
        return 2;
    }
    count = size / (UInt32)sizeof(AudioObjectID);

    int found = 0;
    printf("设备总数: %u\n", count);
    printf("%-4s %-34s %-10s %-6s %s\n", "ID", "名称", "传输类型", "输出流", "音量可写");
    for (UInt32 i = 0; i < count; i++)
    {
        AudioObjectID dev = devices[i];
        char name[256];
        CopyStringProperty(dev, kAudioObjectPropertyName, name, sizeof(name));

        UInt32 transport = CopyUInt32Property(dev, kAudioDevicePropertyTransportType, 0);
        const char* transportName = "other";
        switch (transport)
        {
            case kAudioDeviceTransportTypeBuiltIn: transportName = "builtin"; break;
            case kAudioDeviceTransportTypeVirtual: transportName = "virtual"; break;
            case kAudioDeviceTransportTypeUSB:     transportName = "usb"; break;
            case kAudioDeviceTransportTypeHDMI:    transportName = "hdmi"; break;
            case kAudioDeviceTransportTypeDisplayPort: transportName = "dp"; break;
            case kAudioDeviceTransportTypeAirPlay: transportName = "airplay"; break;
            case kAudioDeviceTransportTypeBluetooth: transportName = "bt"; break;
            case kAudioDeviceTransportTypeAggregate: transportName = "aggregate"; break;
            default: break;
        }

        AudioObjectPropertyAddress streamAddr = { kAudioDevicePropertyStreams,
                                                  kAudioObjectPropertyScopeOutput,
                                                  kAudioObjectPropertyElementMain };
        UInt32 streamSize = 0;
        AudioObjectGetPropertyDataSize(dev, &streamAddr, 0, NULL, &streamSize);
        UInt32 outputStreams = streamSize / (UInt32)sizeof(AudioObjectID);

        AudioObjectPropertyAddress volAddr = { kAudioDevicePropertyVolumeScalar,
                                               kAudioObjectPropertyScopeOutput,
                                               kAudioObjectPropertyElementMain };
        Boolean settable = false;
        AudioObjectIsPropertySettable(dev, &volAddr, &settable);

        printf("%-4u %-34s %-10s %-6u %s\n", dev, name, transportName, outputStreams,
               settable ? "yes" : "no");

        if (matchName != NULL && strstr(name, matchName) != NULL) found = 1;
    }
    free(devices);

    if (matchName != NULL)
    {
        printf("\n匹配 \"%s\": %s\n", matchName, found ? "已出现 ✅" : "未出现 ❌");
        return found ? 0 : 1;
    }
    return 0;
}
