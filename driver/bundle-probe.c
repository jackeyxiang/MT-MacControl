/*
 * bundle-probe.c —— 免 sudo 验证 bundle 的「注册 + 工厂」是否合规
 *
 * 与 driver-smoke.c 的分工：
 *   driver-smoke.c  dlopen + dlsym("Create")，验证的是**代码逻辑**（vtable、属性、IO）
 *                   —— 它绕过了 Info.plist 的 CFPlugInFactories / CFPlugInTypes 注册，
 *                      所以哪怕 plist 写错，冒烟测试照样全绿。
 *   bundle-probe.c  CFPlugInCreate + CFPlugInInstanceCreate，走的是**coreaudiod 真实的加载路径**，
 *                   验证的是**注册**：plist 里声明的工厂 UUID、类型 UUID、导出符号名是否对得上。
 *
 * 用法：./build/bundle-probe build/MacHeadAudio.driver
 * 退出码：0 全部通过；1 有问题
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int gFailures = 0;

static void Check(int cond, const char* msg)
{
    printf("  %s %s\n", cond ? "✅" : "❌", msg);
    if (!cond) gFailures++;
}

int main(int argc, char** argv)
{
    const char* path = (argc > 1) ? argv[1] : "build/MacHeadAudio.driver";
    printf("=== 1. CFPlugIn 加载（coreaudiod 同一条路径）===\n");

    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        NULL, (const UInt8*)path, (CFIndex)strlen(path), true);
    if (url == NULL) { printf("  ❌ 路径非法: %s\n", path); return 1; }

    CFPlugInRef plugIn = CFPlugInCreate(NULL, url);
    CFRelease(url);
    Check(plugIn != NULL, "CFPlugInCreate 成功（bundle 结构与 Info.plist 可解析）");
    if (plugIn == NULL) return 1;

    printf("=== 2. 类型注册 ===\n");
    CFArrayRef factories = CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plugIn);
    long factoryCount = factories ? (long)CFArrayGetCount(factories) : 0L;
    Check(factoryCount == 1, "CFPlugInTypes 注册了 1 个 AudioServerPlugIn 工厂");
    if (factoryCount != 1) return 1;

    CFUUIDRef factoryUUID = (CFUUIDRef)CFArrayGetValueAtIndex(factories, 0);
    char factoryName[64] = {0};
    CFStringRef factoryStr = CFUUIDCreateString(NULL, factoryUUID);
    CFStringGetCString(factoryStr, factoryName, sizeof(factoryName), kCFStringEncodingUTF8);
    CFRelease(factoryStr);
    printf("     工厂 UUID = %s\n", factoryName);

    printf("=== 3. 工厂函数 ===\n");
    void* driver = CFPlugInInstanceCreate(NULL, factoryUUID, kAudioServerPlugInTypeUUID);
    Check(driver != NULL,
          "CFPlugInInstanceCreate 返回非空（Info.plist 里的函数名与导出符号一致）");
    if (driver == NULL) return 1;

    // 两种约定都要成立：直接当 vtable 用，和解一次引用再当 vtable 用
    AudioServerPlugInDriverInterface* direct = (AudioServerPlugInDriverInterface*)driver;
    AudioServerPlugInDriverInterface* viaCom = (AudioServerPlugInDriverInterface*)(*(void**)driver);
    Check(direct->QueryInterface != NULL, "直接按 vtable 使用：QueryInterface 有效");
    Check(viaCom->QueryInterface == direct->QueryInterface,
          "按 COM 约定解一次引用：落到同一张 vtable");

    // 隔离：Initialize 会建/清共享内存环与 IO 诊断文件。若用生产路径，
    // 本探针会把正在跑的 coreaudiod 驱动实例的环清零（writeFrame→0、sessionId 变），
    // 转发器因此判定"驱动重启"退出重连 —— 表现为构建后音频瞬断 + 延迟相位重建。
    // 探针只验 bundle 结构，不需要真环，隔离到临时文件即可。
    setenv("MACHEAD_SHM_PATH", "/tmp/mh-bundleprobe-ring.bin", 1);

    printf("=== 4. Initialize / 设备发布 ===\n");
    AudioServerPlugInHostRef host = NULL;   // 无宿主也能完成初始化（本驱动不依赖 host 服务）
    OSStatus st = direct->Initialize(driver, host);
    Check(st == noErr, "Initialize 返回 noErr");

    AudioObjectPropertyAddress addr = { kAudioObjectPropertyOwnedObjects,
                                        kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain };
    AudioObjectID owned[8] = {0};
    UInt32 size = 0;
    st = direct->GetPropertyData(driver, kAudioObjectPlugInObject, 0, &addr, 0, NULL,
                                 sizeof(owned), &size, owned);
    Check(st == noErr && size >= sizeof(AudioObjectID) && owned[0] != kAudioObjectUnknown,
          "插件对象发布了设备（OwnedObjects 非空）");
    if (st == noErr && size >= sizeof(AudioObjectID))
        printf("     设备 ID = %u\n", owned[0]);

    printf("\n%s\n", gFailures == 0 ? "✅ bundle 注册与工厂全部合规"
                                   : "❌ 有问题，coreaudiod 会静默跳过这个驱动");
    return gFailures == 0 ? 0 : 1;
}
