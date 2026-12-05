/*
 * driver-verify.c —— 对已装载的 MacHead 虚拟设备做「功能性」验证
 *
 * 为什么需要它：
 *   gate-test 原来用 lsof 判断「驱动有没有被装载」，在新版 macOS 上不可靠
 *   （HAL 插件跑在独立宿主进程里，lsof 常常什么也看不到），于是出现
 *   「设备在、却说没装载」的自相矛盾。
 *
 *   真正的证据是「功能能用」：
 *     UID 是我们写死的  → 这个设备确实由我们的代码发布
 *     音量能写能读回    → SetPropertyData / GetPropertyData 全链路通了
 *   本工具就是把这套证据打出来，取代 lsof 那种间接猜测。
 *
 * 用法：
 *   ./build/driver-verify                       # 用默认设备名
 *   ./build/driver-verify --name "MacHead Virtual Output"
 *
 * 退出码：
 *   0 = 全部通过   1 = 有用例失败   3 = HAL 无响应（超时）
 */

#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>

#define DEFAULT_NAME "MacHead Virtual Output"
#define EXPECT_UID   "MacHeadVirtualAudioDevice_UID"

static int gFailed = 0;
static int gPassed = 0;

static void pass(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void pass(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  \xe2\x9c\x85 ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    gPassed++;
}

static void fail(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void fail(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  \xe2\x9d\x8c ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    gFailed++;
}

/* HAL 无响应时不要无限挂着，直接报错退出 */
static void onAlarm(int sig)
{
    (void)sig;
    const char* msg = "\n  \xe2\x9d\x8c HAL \xe6\x97\xa0\xe5\x93\x8d\xe5\xba\x94\xef\xbc\x88\xe8\xb6\x85\xe6\x97\xb6 15 \xe7\xa7\x92\xef\xbc\x89\n";
    write(STDOUT_FILENO, msg, strlen(msg));
    _exit(3);
}

static OSStatus CopyStringProperty(AudioObjectID obj, AudioObjectPropertySelector sel,
                                   char* out, size_t outSize)
{
    out[0] = '\0';
    AudioObjectPropertyAddress addr = { sel, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain };
    CFStringRef value = NULL;
    UInt32 size = sizeof(value);
    OSStatus st = AudioObjectGetPropertyData(obj, &addr, 0, NULL, &size, &value);
    if (st != noErr || value == NULL) return st == noErr ? -1 : st;
    Boolean ok = CFStringGetCString(value, out, (CFIndex)outSize, kCFStringEncodingUTF8);
    CFRelease(value);
    return ok ? noErr : -1;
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
    const char* matchName = DEFAULT_NAME;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) matchName = argv[++i];
    }

    signal(SIGALRM, onAlarm);
    alarm(15);

    printf("=== MacHead 虚拟设备功能验证 ===\n");

    /* ---------- 1. 找到设备 ---------- */
    AudioObjectPropertyAddress listAddr = { kAudioHardwarePropertyDevices,
                                            kAudioObjectPropertyScopeGlobal,
                                            kAudioObjectPropertyElementMain };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &listAddr, 0, NULL, &size) != noErr || size == 0)
    {
        fail("读不到 HAL 设备列表（coreaudiod 无响应）");
        return 1;
    }
    UInt32 count = size / (UInt32)sizeof(AudioObjectID);
    AudioObjectID* devices = (AudioObjectID*)malloc(size);
    if (devices == NULL) return 1;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &listAddr, 0, NULL, &size, devices) != noErr)
    {
        free(devices);
        fail("读设备列表失败");
        return 1;
    }
    count = size / (UInt32)sizeof(AudioObjectID);

    AudioObjectID dev = kAudioObjectUnknown;
    char foundName[256] = {0};
    for (UInt32 i = 0; i < count; i++)
    {
        char name[256];
        if (CopyStringProperty(devices[i], kAudioObjectPropertyName, name, sizeof(name)) != noErr) continue;
        if (strcmp(name, matchName) == 0) { dev = devices[i]; snprintf(foundName, sizeof(foundName), "%s", name); break; }
    }
    free(devices);

    if (dev == kAudioObjectUnknown)
    {
        fail("设备「%s」不在 HAL 列表里 —— 驱动没被装载，或装载了但在发布设备前崩了", matchName);
        printf("\n结果: 0 项通过 / 1 项失败\n");
        return 1;
    }
    pass("设备存在：%s（ID %u）", foundName, (unsigned)dev);

    /* ---------- 2. 身份核对：UID 必须是我们写死的那一个 ---------- */
    char uid[256];
    if (CopyStringProperty(dev, kAudioDevicePropertyDeviceUID, uid, sizeof(uid)) == noErr && strcmp(uid, EXPECT_UID) == 0)
        pass("UID 匹配：%s（确认是本驱动发布的设备，不是别的插件）", uid);
    else
        fail("UID 不符：期望 %s，实际 \"%s\"", EXPECT_UID, uid);

    /* ---------- 3. 传输类型 ---------- */
    UInt32 transport = CopyUInt32Property(dev, kAudioDevicePropertyTransportType, 0);
    if (transport == kAudioDeviceTransportTypeVirtual) pass("传输类型：virtual");
    else fail("传输类型应为 virtual，实际 0x%08x", (unsigned)transport);

    /* ---------- 4. 流：输出 1 条、输入 0 条 ---------- */
    AudioObjectPropertyAddress outStreams = { kAudioDevicePropertyStreams,
                                              kAudioObjectPropertyScopeOutput,
                                              kAudioObjectPropertyElementMain };
    UInt32 outSize = 0;
    UInt32 outCount = 0;
    if (AudioObjectGetPropertyDataSize(dev, &outStreams, 0, NULL, &outSize) == noErr)
        outCount = outSize / (UInt32)sizeof(AudioObjectID);
    if (outCount >= 1) pass("输出流：%u 条", (unsigned)outCount);
    else fail("输出流数量为 0（系统会认为这设备不出声）");

    AudioObjectPropertyAddress inStreams = { kAudioDevicePropertyStreams,
                                             kAudioObjectPropertyScopeInput,
                                             kAudioObjectPropertyElementMain };
    UInt32 inSize = 0;
    UInt32 inCount = 0;
    if (AudioObjectGetPropertyDataSize(dev, &inStreams, 0, NULL, &inSize) == noErr)
        inCount = inSize / (UInt32)sizeof(AudioObjectID);
    if (inCount == 0) pass("输入流：0 条（符合预期）");
    else fail("输入流应为 0 条，实际 %u 条", (unsigned)inCount);

    /* ---------- 5. 控制对象（系统音量条走这条） ---------- */
    AudioObjectPropertyAddress ctrlList = { kAudioObjectPropertyControlList,
                                            kAudioObjectPropertyScopeGlobal,
                                            kAudioObjectPropertyElementMain };
    AudioObjectID ctrls[16];
    UInt32 clSize = sizeof(ctrls);
    UInt32 ctrlCount = 0;
    if (AudioObjectGetPropertyData(dev, &ctrlList, 0, NULL, &clSize, ctrls) == noErr)
        ctrlCount = clSize / (UInt32)sizeof(AudioObjectID);

    AudioObjectID volCtrl = kAudioObjectUnknown, muteCtrl = kAudioObjectUnknown;
    for (UInt32 i = 0; i < ctrlCount; i++)
    {
        AudioObjectPropertyAddress ca = { kAudioObjectPropertyClass,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        AudioClassID cls = 0;
        UInt32 csz = sizeof(cls);
        if (AudioObjectGetPropertyData(ctrls[i], &ca, 0, NULL, &csz, &cls) != noErr) continue;
        if (cls == kAudioVolumeControlClassID && volCtrl == kAudioObjectUnknown) volCtrl = ctrls[i];
        if (cls == kAudioMuteControlClassID && muteCtrl == kAudioObjectUnknown) muteCtrl = ctrls[i];
    }

    if (ctrlCount > 0) pass("ControlList 有 %u 个控制对象", (unsigned)ctrlCount);
    else fail("ControlList 为空 —— 系统永远认不出这个设备有音量");

    if (volCtrl != kAudioObjectUnknown) pass("找到音量控制 vlme（ID %u）", (unsigned)volCtrl);
    else fail("没有 vlme 音量控制 —— 系统音量条推不动就是这个原因");
    if (muteCtrl != kAudioObjectUnknown) pass("找到静音控制 mute（ID %u）", (unsigned)muteCtrl);
    else fail("没有 mute 静音控制");

    /* ---------- 6. 音量写入 → 读回 ---------- */
    if (volCtrl != kAudioObjectUnknown)
    {
        AudioObjectPropertyAddress vol = { kAudioLevelControlPropertyScalarValue,
                                           kAudioObjectPropertyScopeOutput,
                                           kAudioObjectPropertyElementMain };
        Boolean settable = false;
        OSStatus st = AudioObjectIsPropertySettable(volCtrl, &vol, &settable);
        if (st == noErr && settable) pass("音量控制可写（lcsv / output / main）");
        else fail("音量控制不可写（OSStatus=%d, settable=%d）", (int)st, (int)settable);

        if (st == noErr && settable)
        {
            Float32 original = 1.0f;
            UInt32 vsize = sizeof(original);
            AudioObjectGetPropertyData(volCtrl, &vol, 0, NULL, &vsize, &original);

            Float32 probe = 0.42f;
            if (AudioObjectSetPropertyData(volCtrl, &vol, 0, NULL, sizeof(probe), &probe) == noErr)
            {
                Float32 readback = -1.0f;
                vsize = sizeof(readback);
                if (AudioObjectGetPropertyData(volCtrl, &vol, 0, NULL, &vsize, &readback) == noErr)
                {
                    if (readback > 0.40f && readback < 0.44f) pass("音量写入 0.42 → 读回 %.3f", readback);
                    else fail("音量写入 0.42 → 读回 %.3f（值没被接受）", readback);
                }
                else fail("音量写入成功但读不回来");
            }
            else fail("音量写入被拒绝（SetPropertyData 返回错误）");

            AudioObjectSetPropertyData(volCtrl, &vol, 0, NULL, sizeof(original), &original);
        }
    }

    /* ---------- 7. 静音写入 → 读回 ---------- */
    if (muteCtrl != kAudioObjectUnknown)
    {
        AudioObjectPropertyAddress mute = { kAudioBooleanControlPropertyValue,
                                            kAudioObjectPropertyScopeOutput,
                                            kAudioObjectPropertyElementMain };
        Boolean muteSettable = false;
        if (AudioObjectIsPropertySettable(muteCtrl, &mute, &muteSettable) == noErr && muteSettable)
        {
            UInt32 on = 1, off = 0, got = 9;
            UInt32 msize = sizeof(got);
            if (AudioObjectSetPropertyData(muteCtrl, &mute, 0, NULL, sizeof(on), &on) == noErr &&
                AudioObjectGetPropertyData(muteCtrl, &mute, 0, NULL, &msize, &got) == noErr && got == 1)
                pass("静音写入 1 → 读回 1");
            else
                fail("静音写入后读不回（got=%u）", (unsigned)got);
            AudioObjectSetPropertyData(muteCtrl, &mute, 0, NULL, sizeof(off), &off);
        }
        else fail("静音控制不可写");
    }

    printf("\n结果: %d 项通过 / %d 项失败\n", gPassed, gFailed);
    if (gFailed == 0)
    {
        printf("判定: 驱动已装载且功能正常（不只是「出现在设备列表里」）\n");
        return 0;
    }
    printf("判定: 驱动在跑，但功能有缺口 —— 看上面 ✘ 项\n");
    return 1;
}
