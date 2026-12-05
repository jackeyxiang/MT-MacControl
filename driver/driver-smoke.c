/*
 * driver-smoke.c —— 驱动冒烟测试（不需要 sudo、不安装到系统）
 *
 * 在自身进程内 dlopen 驱动 bundle，按 coreaudiod 的调用顺序走一遍：
 *   Create → Initialize → CreateDevice → 读属性 → 设音量 → StartIO → DoIOOperation(验证增益)
 *
 * 作用：在动系统之前，先确认 vtable 布局、属性读写、IO 回调逻辑正确。
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "MacHeadSharedMemory.h"
#include "MacHeadIODiag.h"

static int gFailures = 0;
static int gChecks = 0;

// 假 host：只统计 PropertiesChanged 次数。
// 存在的意义是守一条回归：广播绝不能在 SetPropertyData 的调用栈里同步发生 ——
// 那会让 HAL 在自己的命令门内回头 Reconcile 插件对象，与当前调用栈互等，
// 整个 coreaudiod 从此不响应任何客户端（2026-12-04 用 sample 抓到过）。
static volatile int gHostNotifyCount = 0;
static OSStatus FakeHost_PropertiesChanged(AudioServerPlugInHostRef inHost,
                                           AudioObjectID inObjectID,
                                           UInt32 inNumberAddresses,
                                           const AudioObjectPropertyAddress* inAddresses)
{
    (void)inHost; (void)inObjectID; (void)inNumberAddresses; (void)inAddresses;
    gHostNotifyCount++;
    return noErr;
}
static AudioServerPlugInHostInterface gFakeHost = {
    .PropertiesChanged = FakeHost_PropertiesChanged
};

// 驱动按 IO 周期混音后再写环（多客户端不能各写一份），
// 所以增益/静音只能在周期的最后一个调用之后从共享内存里验证。
static MacHeadSharedMemory* gRing = NULL;

// 测试用独立环文件名（与线上 /tmp/com.machead.audio.ring 隔离）
// 线上环此时可能正被真实 coreaudiod 每 4ms 写入 192 帧，
// 若测试直接用它，断言全是噪声，而且测试数据会混进用户正在听的音频。
static const char* SmokeShmPath(void)
{
    static char path[512];
    if (path[0] == '\0')
    {
        const char* env = getenv("MACHEAD_SHM_PATH");
        const Boolean usable = (env != NULL && env[0] != '\0' &&
                                strcmp(env, kMacHeadShmPath) != 0);
        snprintf(path, sizeof(path), "%s",
                 usable ? env : "/tmp/mh-smoke-ring.bin");
    }
    return path;
}

static MacHeadSharedMemory* SmokeRing(void)
{
    if (gRing != NULL) return gRing;
    int fd = open(SmokeShmPath(), O_RDWR);
    if (fd < 0) return NULL;
    void* p = mmap(NULL, kMacHeadShmPayloadSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    gRing = (MacHeadSharedMemory*)p;
    return gRing;
}

// 读环里最近 n 帧的某个声道样本（用于验证增益/静音已生效）
static Float32 RingSample(uint64_t endFrame, uint32_t backFrames, uint32_t channel)
{
    if (gRing == NULL) return 0.0f;
    uint64_t idx = (endFrame - backFrames) % gRing->header.capacityFrames;
    return gRing->data[idx * gRing->header.channels + channel];
}

// 读诊断文件里的静音探针快照（v5）。
// 为什么要在用例内部取差值而不是最后统一断言：探针的价值恰恰是"能不能抓到"，
// 用「用例前 vs 用例后」的净增量才能证明不是别的东西凑出来的数。
static void SmokeReadMuteProbe(MacHeadMuteProbe* out)
{
    memset((void*)out, 0, sizeof(*out));
    char dpath[512];
    snprintf(dpath, sizeof(dpath), "%s.iodiag", SmokeShmPath());
    int fd = open(dpath, O_RDONLY);
    if (fd < 0) return;
    MacHeadIODiag* dg = (MacHeadIODiag*)mmap(NULL, sizeof(MacHeadIODiag),
                                             PROT_READ, MAP_SHARED, fd, 0);
    if (dg != MAP_FAILED)
    {
        memcpy((void*)out, (const void*)&dg->muteProbe, sizeof(*out));
        munmap(dg, sizeof(MacHeadIODiag));
    }
    close(fd);
}

#define CHECK(cond, msg)                                    \
    do {                                                    \
        gChecks++;                                          \
        if (cond) { printf("  ✅ %s\n", msg); }              \
        else { printf("  ❌ %s\n", msg); gFailures++; }       \
    } while (0)

// 带参数的版本（需要把具体数值打出来时才用）
#define CHECKF(cond, ...)                                   \
    do {                                                    \
        gChecks++;                                          \
        if (cond) { printf("  ✅ "); printf(__VA_ARGS__); printf("\n"); } \
        else { printf("  ❌ "); printf(__VA_ARGS__); printf("\n"); gFailures++; } \
    } while (0)

// 字符串属性类型校验：宿主拿到 CFStringRef 后会直接 CFStringGetLength。
// 如果这里的类型不是真正的 CFString，宿主就会 PAC 崩溃（本项目踩过这个坑）。
static void CheckStringProperty(AudioServerPlugInDriverInterface* iface, void* driver,
                                AudioObjectID obj, AudioObjectPropertySelector sel,
                                const char* label)
{
    AudioObjectPropertyAddress a = { sel, kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain };
    CFStringRef value = NULL;
    UInt32 used = 0;
    OSStatus st = iface->GetPropertyData(driver, obj, 0, &a, 0, NULL, sizeof(value), &used, &value);
    CHECK(st == noErr && value != NULL && CFGetTypeID(value) == CFStringGetTypeID(), label);
}

int main(int argc, char** argv)
{
    const char* path = (argc > 1) ? argv[1] : "build/MacHeadAudio.driver";
    char binary[1024];
    snprintf(binary, sizeof(binary), "%s/Contents/MacOS/MacHeadAudio", path);

    // 先把驱动指向沙盒环，再 dlopen —— 驱动的 ShmPath() 在 Attach 时读环境变量。
    // unlink 确保每个用例都从干净的 header / 指针 0 开始。
    setenv("MACHEAD_SHM_PATH", SmokeShmPath(), 1);
    // 写环聚合是给真实 HAL 的（缓冲可能只有 24 帧）；测试里的断言按「每周期写一次」写，
    // 用这个钩子把聚合关掉，避免为了适配聚合把 6 处帧数断言全部重算。
    setenv("MACHEAD_OUTPUT_CHUNK", "1", 1);
    unlink(SmokeShmPath());
    printf("=== 0. 沙盒环 %s ===\n", SmokeShmPath());

    printf("=== 1. 加载 bundle ===\n");
    void* handle = dlopen(binary, RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL)
    {
        printf("  ❌ dlopen 失败: %s\n", dlerror());
        return 1;
    }
    printf("  ✅ dlopen 成功: %s\n", binary);

    void* (*createFn)(CFAllocatorRef, CFUUIDRef) = (void* (*)(CFAllocatorRef, CFUUIDRef))dlsym(handle, "Create");
    CHECK(createFn != NULL, "导出符号 Create 存在");
    if (createFn == NULL) return 1;

    printf("=== 2. 创建驱动实例 ===\n");
    void* driver = createFn(NULL, kAudioServerPlugInTypeUUID);
    CHECK(driver != NULL, "Create(kAudioServerPlugInTypeUUID) 返回非空");
    if (driver == NULL) return 1;

    void* wrongType = createFn(NULL, CFUUIDCreate(NULL));
    CHECK(wrongType == NULL, "非目标类型 UUID 返回 NULL");

    // 双约定校验：CFPlugIn 是 COM 风格，宿主可能把工厂返回值当 IUnknownVTbl**
    // 再解一次引用。必须保证两种读法拿到同一张接口表，否则宿主会静默跳过驱动。
    void* viaCom = *(void**)driver;
    CHECK(viaCom == driver, "指针的指针约定下解引用仍指向同一张接口表");

    printf("=== 2b. QueryInterface（coreaudiod 必经路径）===\n");
    AudioServerPlugInDriverInterface* iface = NULL;
    CFUUIDRef ifaceUUID = CFUUIDCreateFromString(NULL, CFSTR("EEA5773D-CC43-49F1-8E00-8F96E7D23B17"));
    CFUUIDBytes ifaceBytes = CFUUIDGetUUIDBytes(ifaceUUID);
    void* queried = NULL;
    HRESULT hr = ((AudioServerPlugInDriverInterface*)driver)->QueryInterface(driver, ifaceBytes, &queried);
    CHECK(hr == S_OK && queried == driver, "QueryInterface 返回的接口指针与 Create 一致");
    iface = (AudioServerPlugInDriverInterface*)queried;

    void* bogus = (void*)0x1;
    CFUUIDRef other = CFUUIDCreate(NULL);
    CFUUIDBytes otherBytes = CFUUIDGetUUIDBytes(other);
    hr = iface->QueryInterface(driver, otherBytes, &bogus);
    CHECK(hr == E_NOINTERFACE && bogus == (void*)0x1, "未知 UUID 返回 E_NOINTERFACE 且不写输出");

    // 接口表可读性校验：关键成员指针必须有效
    CHECK(iface->QueryInterface != NULL && iface->GetPropertyData != NULL, "接口表成员指针有效");

    printf("=== 3. Initialize ===\n");
    OSStatus st = iface->Initialize(driver, &gFakeHost);
    CHECK(st == noErr, "Initialize 返回 noErr");

    printf("=== 4. CreateDevice ===\n");
    AudioObjectID devID = kAudioObjectUnknown;
    st = iface->CreateDevice(driver, NULL, NULL, &devID);
    CHECK(st == noErr && devID != kAudioObjectUnknown, "CreateDevice 返回有效设备 ID");
    printf("     设备 ID = %u\n", devID);

    printf("=== 5. 驱动级属性 ===\n");
    AudioObjectPropertyAddress addr;
    UInt32 size = 0;
    UInt32 dataSize = 0;

    // 设备列表
    memset(&addr, 0, sizeof(addr));
    addr.mSelector = kAudioPlugInPropertyDeviceList;
    addr.mScope = kAudioObjectPropertyScopeGlobal;
    addr.mElement = kAudioObjectPropertyElementMain;
    st = iface->GetPropertyDataSize(driver, kAudioObjectPlugInObject, 0, &addr, 0, NULL, &size);
    CHECK(st == noErr && size == sizeof(AudioObjectID), "kAudioPlugInPropertyDeviceList 尺寸正确");

    AudioObjectID listedDev = kAudioObjectUnknown;
    st = iface->GetPropertyData(driver, kAudioObjectPlugInObject, 0, &addr, 0, NULL, sizeof(listedDev), &dataSize, &listedDev);
    CHECK(st == noErr && listedDev == devID, "设备列表内容与 CreateDevice 一致");

    printf("=== 6. 设备属性（名称/UID/传输类型）===\n");
    addr.mSelector = kAudioObjectPropertyName;
    CFStringRef name = NULL;
    dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(name), &dataSize, &name);
    CHECK(st == noErr && name != NULL, "读取设备名称成功");
    if (name != NULL)
    {
        char buf[256] = {0};
        CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
        printf("     设备名称 = \"%s\"\n", buf);
    }

    addr.mSelector = kAudioDevicePropertyTransportType;
    UInt32 transport = 0;
    dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(transport), &dataSize, &transport);
    CHECK(st == noErr && transport == kAudioDeviceTransportTypeVirtual, "传输类型 = Virtual");

    addr.mSelector = kAudioDevicePropertyDeviceCanBeDefaultDevice;
    UInt32 canDefault = 0;
    dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(canDefault), &dataSize, &canDefault);
    CHECK(st == noErr && canDefault == 1, "可被设为默认输出设备");

    printf("=== 6b. 字符串属性必须是真 CFString（宿主会直接 CFStringGetLength）===\n");
    CheckStringProperty(iface, driver, kAudioObjectPlugInObject, kAudioObjectPropertyName,
                        "插件 Name 是 CFString");
    CheckStringProperty(iface, driver, kAudioObjectPlugInObject, kAudioObjectPropertyManufacturer,
                        "插件 Manufacturer 是 CFString");
    CheckStringProperty(iface, driver, devID, kAudioObjectPropertyName, "设备 Name 是 CFString");
    CheckStringProperty(iface, driver, devID, kAudioObjectPropertyManufacturer, "设备 Manufacturer 是 CFString");
    CheckStringProperty(iface, driver, devID, kAudioDevicePropertyDeviceUID, "设备 UID 是 CFString");
    CheckStringProperty(iface, driver, devID, kAudioDevicePropertyModelUID, "设备 ModelUID 是 CFString");

    // 'rsrc' 的类型是 CFBundleRef/CFURLRef，绝不能拿 CFString 顶替
    AudioObjectPropertyAddress rsrc = { kAudioPlugInPropertyResourceBundle,
                                        kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain };
    CHECK(!iface->HasProperty(driver, kAudioObjectPlugInObject, 0, &rsrc),
          "不声明 'rsrc'（类型为 CFBundleRef，用 CFString 顶替会让宿主崩溃）");

    printf("=== 6c. OwnedObjects 必须按 qualifier 过滤 ===\n");
    {
        // 宿主会带「只要这几类」的 qualifier 来问。问 stream 时不能回 device。
        AudioClassID wantStream = kAudioStreamClassID;
        AudioObjectPropertyAddress oo = { kAudioObjectPropertyOwnedObjects,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        UInt32 qSize = 0;
        st = iface->GetPropertyDataSize(driver, kAudioObjectPlugInObject, 0, &oo,
                                        sizeof(wantStream), &wantStream, &qSize);
        CHECK(st == noErr && qSize == 0, "向插件要 stream 时返回 0 个（不会把 device 冒充成 stream）");

        AudioClassID wantDevice = kAudioDeviceClassID;
        qSize = 0;
        st = iface->GetPropertyDataSize(driver, kAudioObjectPlugInObject, 0, &oo,
                                        sizeof(wantDevice), &wantDevice, &qSize);
        CHECK(st == noErr && qSize == sizeof(AudioObjectID), "向插件要 device 时返回 1 个");
    }

    printf("=== 6d. 输入方向没有流 ===\n");
    {
        AudioObjectPropertyAddress inStreams = { kAudioDevicePropertyStreams,
                                                 kAudioObjectPropertyScopeInput,
                                                 kAudioObjectPropertyElementMain };
        UInt32 qSize = 0;
        st = iface->GetPropertyDataSize(driver, devID, 0, &inStreams, 0, NULL, &qSize);
        CHECK(st == noErr && qSize == 0, "输入 scope 的 Streams 为 0（本设备只做输出）");
    }

    printf("=== 6e. 元素名 / 配置 App 等「宿主必问的 CFString 属性」===\n");
    {
        AudioObjectPropertyAddress elem = { kAudioObjectPropertyElementName,
                                            kAudioObjectPropertyScopeGlobal,
                                            1 };
        UInt32 elemSize = 0;
        st = iface->GetPropertyDataSize(driver, devID, 0, &elem, 0, NULL, &elemSize);
        CHECK(st == noErr && elemSize == sizeof(CFStringRef),
              "声明了元素名属性（宿主会按 CFString 打包，未声明会打包到垃圾指针）");
    }
    CheckStringProperty(iface, driver, devID, kAudioObjectPropertyElementName, "设备元素名是 CFString");
    CheckStringProperty(iface, driver, devID, kAudioObjectPropertyElementCategoryName,
                        "设备元素类别名是 CFString");
    CheckStringProperty(iface, driver, devID, kAudioObjectPropertyElementNumberName,
                        "设备元素编号名是 CFString");
    CheckStringProperty(iface, driver, devID, kAudioDevicePropertyConfigurationApplication,
                        "配置 App（'capp'）是 CFString");

    // 宿主对 CFString 属性是按「+1 拥有」处理的：打包完会 CFRelease。
    // 如果驱动返回的是自己 Create 的堆对象，第一次取值后就被释放，第二次取值即悬垂指针。
    // 这条断言专门守这个坑（顺序必须是「取 → release → 再取」）。
    {
        CFStringRef nm = NULL;
        UInt32 nmSize = 0;
        AudioObjectPropertyAddress nameAddr = { kAudioObjectPropertyName,
                                                kAudioObjectPropertyScopeGlobal,
                                                kAudioObjectPropertyElementMain };
        st = iface->GetPropertyData(driver, devID, 0, &nameAddr, 0, NULL,
                                    sizeof(nm), &nmSize, &nm);
        CHECK(st == noErr && nm != NULL, "取到设备名字符串");
        if (nm != NULL) CFRelease(nm);   // 模拟宿主取走所有权
        CheckStringProperty(iface, driver, devID, kAudioObjectPropertyName,
                            "宿主 CFRelease 后再次取值仍是合法 CFString");
    }

    printf("=== 7. 音量属性读写 ===\n");
    addr.mSelector = kAudioDevicePropertyVolumeScalar;

    // 类型必须与 HAL 属性类型表一致：VolumeScalar 是 Float32（4 字节）。
    // 之前实现声明成 Float64，宿主打包时长度对不上直接丢掉该属性，
    // 外部表现就是「音量可写 = false」。这两条断言专门守这个坑。
    UInt32 volSize = 0;
    st = iface->GetPropertyDataSize(driver, devID, 0, &addr, 0, NULL, &volSize);
    CHECK(st == noErr && volSize == sizeof(Float32), "音量属性尺寸为 4 字节（Float32）");

    Float32 vol = -1.0f;
    dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(vol), &dataSize, &vol);
    CHECK(st == noErr && fabs(vol - 1.0f) < 0.001f, "初始音量为 1.0");
    CHECK(dataSize == sizeof(Float32), "返回值长度与声明一致（4 字节）");

    Boolean settable = false;
    st = iface->IsPropertySettable(driver, devID, 0, &addr, &settable);
    CHECK(st == noErr && settable, "音量属性可写");

    Float32 target = 0.35f;
    st = iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(target), &target);
    CHECK(st == noErr, "写入音量 0.35 成功");
    vol = -1.0f; dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(vol), &dataSize, &vol);
    CHECK(st == noErr && fabs(vol - 0.35f) < 0.001f, "回读音量为 0.35");

    // === 广播时序回归（曾导致 coreaudiod 整体死锁）===
    int notifyBefore = gHostNotifyCount;
    Float32 target2 = 0.55f;
    st = iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(target2), &target2);
    CHECK(st == noErr, "写入音量 0.55 成功");
    CHECK(gHostNotifyCount == notifyBefore, "SetPropertyData 返回前不同步广播（否则 HAL 命令门互等死锁）");
    usleep(150000);
    CHECK(gHostNotifyCount > notifyBefore, "广播在离开 HAL 调用栈后异步送达（ControlCenter 才会刷新滑块）");

    printf("=== 8. 静音属性 ===\n");
    addr.mSelector = kAudioDevicePropertyMute;
    UInt32 mute = 99;
    dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(mute), &dataSize, &mute);
    CHECK(st == noErr && mute == 0, "初始未静音");
    UInt32 muteOn = 1;
    st = iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(muteOn), &muteOn);
    CHECK(st == noErr, "写入静音成功");
    mute = 99; dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(mute), &dataSize, &mute);
    CHECK(st == noErr && mute == 1, "回读已静音");
    UInt32 muteOff = 0;
    iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(muteOff), &muteOff);

    printf("=== 9. 流属性 ===\n");
    addr.mSelector = kAudioDevicePropertyStreams;
    addr.mScope = kAudioObjectPropertyScopeOutput;
    AudioObjectID streamID = kAudioObjectUnknown;
    dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(streamID), &dataSize, &streamID);
    CHECK(st == noErr && streamID != kAudioObjectUnknown, "存在输出流");
    printf("     流 ID = %u\n", streamID);

    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    addr.mSelector = kAudioStreamPropertyVirtualFormat;
    addr.mScope = kAudioObjectPropertyScopeGlobal;
    dataSize = 0;
    st = iface->GetPropertyData(driver, streamID, 0, &addr, 0, NULL, sizeof(asbd), &dataSize, &asbd);
    CHECK(st == noErr && asbd.mChannelsPerFrame == 2 && asbd.mBitsPerChannel == 32, "流格式为 2ch/32bit float");
    printf("     采样率 = %.0f Hz, 每帧字节 = %u\n", asbd.mSampleRate, asbd.mBytesPerFrame);

    printf("=== 9.4 关联设备（禁止自引用）===\n");
    {
        AudioObjectPropertyAddress ra = { kAudioDevicePropertyRelatedDevices,
                                          kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        // 之前这里返回 {kObjectID_Device}（设备自己）→ 宿主沿自环遍历设备关系图，
        // 属性日志突然中断、CPU 打满、设备始终发布不出来（实测 164%）。
        CHECK(!iface->HasProperty(driver, devID, 0, &ra),
              "不发布 RelatedDevices（杜绝自引用死循环）");
    }

    printf("=== 9.5 控制对象（系统音量条真正认的东西）===\n");
    // HAL 不代理设备级 VolumeScalar，客户端只认 ControlList 里的 vlme / mute。
    // 这几条断言守住「音量可写 = false」那个坑。
    addr.mSelector = kAudioObjectPropertyControlList;
    addr.mScope = kAudioObjectPropertyScopeGlobal;
    AudioObjectID ctrls[4] = {0};
    dataSize = 0;
    st = iface->GetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(ctrls), &dataSize, &ctrls);
    UInt32 ctrlCount = dataSize / (UInt32)sizeof(AudioObjectID);
    CHECK(st == noErr && ctrlCount == 2, "ControlList 返回 2 个控制对象");

    // size 与 data 必须一致。宿主按 size 分配缓冲区：
    // size 报 0 而 data 回 8 字节 = 控制表建不起来，宿主会反复重建（本机实测 CPU 136%）。
    UInt32 ctrlListSize = 0;
    st = iface->GetPropertyDataSize(driver, devID, 0, &addr, 0, NULL, &ctrlListSize);
    CHECKF(st == noErr && ctrlListSize == dataSize,
           "ControlList 的 size(%u) 与 data(%u) 一致",
           (unsigned)ctrlListSize, (unsigned)dataSize);

    if (ctrlCount == 2)
    {
        AudioClassID c0 = 0, c1 = 0;
        AudioObjectPropertyAddress ca = { kAudioObjectPropertyClass, kAudioObjectPropertyScopeGlobal,
                                          kAudioObjectPropertyElementMain };
        UInt32 csz = sizeof(c0);
        iface->GetPropertyData(driver, ctrls[0], 0, &ca, 0, NULL, csz, &csz, &c0);
        csz = sizeof(c1);
        iface->GetPropertyData(driver, ctrls[1], 0, &ca, 0, NULL, csz, &csz, &c1);
        CHECK(c0 == kAudioVolumeControlClassID, "第一个控制是音量控制（vlme）");
        CHECK(c1 == kAudioMuteControlClassID, "第二个控制是静音控制（mute）");

        AudioObjectPropertyAddress va = { kAudioLevelControlPropertyScalarValue,
                                          kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain };
        Boolean vs = false;
        st = iface->IsPropertySettable(driver, ctrls[0], 0, &va, &vs);
        CHECK(st == noErr && vs, "音量控制可写");

        Float32 v = 0.25f;
        st = iface->SetPropertyData(driver, ctrls[0], 0, &va, 0, NULL, sizeof(v), &v);
        CHECK(st == noErr, "通过音量控制写入 0.25");
        Float32 back = -1.0f; dataSize = 0;
        st = iface->GetPropertyData(driver, ctrls[0], 0, &va, 0, NULL, sizeof(back), &dataSize, &back);
        CHECK(st == noErr && fabsf(back - 0.25f) < 0.001f, "音量控制读回 0.25");

        AudioObjectPropertyAddress ma = { kAudioBooleanControlPropertyValue,
                                          kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain };
        UInt32 mon = 1; UInt32 mgot = 9; dataSize = 0;
        st = iface->SetPropertyData(driver, ctrls[1], 0, &ma, 0, NULL, sizeof(mon), &mon);
        CHECK(st == noErr, "通过静音控制写入 1");
        st = iface->GetPropertyData(driver, ctrls[1], 0, &ma, 0, NULL, sizeof(mgot), &dataSize, &mgot);
        CHECK(st == noErr && mgot == 1, "静音控制读回 1");
        UInt32 moff = 0;
        iface->SetPropertyData(driver, ctrls[1], 0, &ma, 0, NULL, sizeof(moff), &moff);
        Float32 full = 1.0f;
        iface->SetPropertyData(driver, ctrls[0], 0, &va, 0, NULL, sizeof(full), &full);
    }

    printf("=== 10. IO 回调与增益 ===\n");
    st = iface->StartIO(driver, devID, 1);
    CHECK(st == noErr, "StartIO 成功");

    Float64 sampleTime = 0; UInt64 hostTime = 0; UInt64 seed = 0;
    st = iface->GetZeroTimeStamp(driver, devID, 1, &sampleTime, &hostTime, &seed);
    CHECK(st == noErr && hostTime != 0, "GetZeroTimeStamp 返回有效时间戳");
    // 权威语义（tympan-aspl DeviceClock）：返回「最近一个已过去的周期边界」，
    // 即 hostTime <= now。若返回未来时刻，HAL 会 sleep 到那个点，IO 被拖成几秒一次。
    CHECK(st == noErr && hostTime <= mach_absolute_time(), "零时间戳落在过去/现在（<= now）");
    CHECK(st == noErr && sampleTime == 0.0, "StartIO 后首个时间戳在周期起点（sampleTime=0）");

    Boolean willDo = false, inPlace = false;
    // 根本性修正：只在 WriteMix 抓输出（每周期一次、完整混音），不处理 ProcessOutput。
    st = iface->WillDoIOOperation(driver, devID, 1, kAudioServerPlugInIOOperationWriteMix, &willDo, &inPlace);
    CHECK(st == noErr && willDo && inPlace, "声明处理 WriteMix 且就地处理（每周期一次完整混音）");
    willDo = true; inPlace = true;
    st = iface->WillDoIOOperation(driver, devID, 1, kAudioServerPlugInIOOperationProcessOutput, &willDo, &inPlace);
    CHECK(st == noErr && !willDo, "不声明 ProcessOutput（per-client 层抓输出会随客户端数翻倍）");

    // 音量设回 0.5，喂 100 帧全 1.0 的立体声，验证增益
    Float32 half = 0.5f;
    addr.mSelector = kAudioDevicePropertyVolumeScalar;
    iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(half), &half);

    Float32 buffer[200];
    for (int i = 0; i < 200; i++) buffer[i] = 1.0f;

    MacHeadSharedMemory* ring = SmokeRing();
    uint64_t w0 = ring ? ring->writer.writeFrame : 0;

    AudioServerPlugInIOCycleInfo cycle;
    memset(&cycle, 0, sizeof(cycle));
    cycle.mNominalIOBufferFrameSize = 100;

    // WriteMix：一次调用 = 一个完整 IO 周期 = 立即写环（不再需要跨周期才 flush）
    cycle.mIOCycleCounter = 1;
    iface->BeginIOOperation(driver, devID, 1, kAudioServerPlugInIOOperationWriteMix, 100, &cycle);
    st = iface->DoIOOperation(driver, devID, streamID, 1, kAudioServerPlugInIOOperationWriteMix, 100, &cycle, buffer, NULL);
    iface->EndIOOperation(driver, devID, 1, kAudioServerPlugInIOOperationWriteMix, 100, &cycle);
    CHECK(st == noErr, "DoIOOperation(WriteMix) 返回 noErr");
    CHECK(fabs(buffer[0] - 1.0f) < 0.001, "不修改调用方 buffer（只读出转存）");
    if (ring) {
        uint64_t w1 = ring->writer.writeFrame;
        CHECK(w1 == w0 + 100, "WriteMix 每次调用立即写一整块 100 帧");
        CHECK(fabs(RingSample(w1, 100, 0) - 0.5f) < 0.001 &&
              fabs(RingSample(w1, 1, 1) - 0.5f) < 0.001,
              "增益正确作用于全部声道样本");
    } else {
        CHECK(false, "增益正确作用于全部声道样本（共享内存映射失败）");
    }

    // 静音后应为 0（WriteMix 每次调用立即写，无需等周期边界）
    muteOn = 1;
    addr.mSelector = kAudioDevicePropertyMute;
    iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(muteOn), &muteOn);
    for (int i = 0; i < 200; i++) buffer[i] = 1.0f;
    cycle.mIOCycleCounter = 3;
    iface->DoIOOperation(driver, devID, streamID, 1, kAudioServerPlugInIOOperationWriteMix, 100, &cycle, buffer, NULL);
    if (ring) {
        uint64_t w2 = ring->writer.writeFrame;
        CHECK(fabs(RingSample(w2, 100, 0)) < 0.001 && fabs(RingSample(w2, 100, 1)) < 0.001,
              "静音后写入环的样本为 0");
    } else {
        CHECK(false, "静音后输出被归零（共享内存映射失败）");
    }

    // === 多客户端混音：用户实测的破音场景 ===
    // 关键语义：HAL 在内部把多路 client 混好，只在 WriteMix 里交给插件一次。
    // 所以插件收到 ioMainBuffer 时**多路已经是 0.2+0.3=0.5**，直接写出即可。
    // 每周期只调用一次 → 写入量恒为采样率，绝不随客户端数翻倍。
    printf("  -- 多客户端混音（HAL 已混好，WriteMix 只写一次）--\n");
    muteOn = 0;
    addr.mSelector = kAudioDevicePropertyMute;
    iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(muteOn), &muteOn);
    Float32 unity = 1.0f;
    addr.mSelector = kAudioDevicePropertyVolumeScalar;
    iface->SetPropertyData(driver, devID, 0, &addr, 0, NULL, sizeof(unity), &unity);

    // 模拟 HAL 混好的完整混音：0.2 + 0.3 = 0.5
    Float32 mixed[200];
    for (int i = 0; i < 200; i++) mixed[i] = 0.5f;

    cycle.mIOCycleCounter = 5;
    iface->DoIOOperation(driver, devID, streamID, 1, kAudioServerPlugInIOOperationWriteMix, 100, &cycle, mixed, NULL);
    uint64_t wm = ring ? ring->writer.writeFrame : 0;
    CHECK(fabs(mixed[0] - 0.5f) < 0.001, "不修改调用方 buffer（HAL 的混音只读出转存）");
    if (ring) {
        CHECK(wm > 0, "WriteMix 写出完整混音");
        CHECK(fabs(RingSample(wm, 1, 0) - 0.5f) < 0.001,
              "HAL 混好的 0.5 被原样写出（不重复累加、不丢源）");
    }

    // 限幅：混音结果超过 0dBFS 必须夹到 1.0
    if (ring) {
        Float32 hot[200];
        for (int i = 0; i < 200; i++) hot[i] = 1.6f;
        cycle.mIOCycleCounter = 6;
        iface->DoIOOperation(driver, devID, streamID, 1, kAudioServerPlugInIOOperationWriteMix, 100, &cycle, hot, NULL);
        uint64_t w4 = ring->writer.writeFrame;
        CHECK(fabs(RingSample(w4, 1, 0) - 1.0f) < 0.001, "超过 0dBFS 被限幅到 1.0（不削波破音）");
    } else {
        CHECK(false, "多客户端混音与限幅验证（共享内存映射失败）");
    }

    // === 核心回归：写入量与客户端数无关（十余轮「大叔声/电流声」的根因） ===
    // 真实 HAL 行为：n 个 client 每周期各调一次 ProcessOutput（我们不声明，
    // HAL 根本不会调），然后内部混音，只调一次 WriteMix。
    // 旧实现在 ProcessOutput 里抓输出 → n 个 client 就写 n 份 → 100Hz 变 50Hz。
    // 现在：即使强行喂 3 次 ProcessOutput，也不写环；1 次 WriteMix 只写 100 帧。
    printf("  -- 写入量与客户端数无关（WriteMix 根本性修正）--\n");
    if (ring) {
        Float32 one[200];
        for (int i = 0; i < 200; i++) one[i] = 0.12f;
        // 强行模拟 3 个 client 的 ProcessOutput（驱动未声明，应完全忽略）
        uint64_t before = ring->writer.writeFrame;
        cycle.mIOCycleCounter = 10;
        for (UInt32 cid = 1; cid <= 3; cid++)
        {
            iface->DoIOOperation(driver, devID, streamID, cid,
                                 kAudioServerPlugInIOOperationProcessOutput, 100, &cycle, one, NULL);
        }
        CHECK(ring->writer.writeFrame == before,
              "3 个 client 的 ProcessOutput 一个字节都不写（不再随客户端数翻倍）");

        // HAL 混好的完整混音，一次 WriteMix 交给我们
        Float32 fullmix[200];
        for (int i = 0; i < 200; i++) fullmix[i] = 0.12f;
        iface->DoIOOperation(driver, devID, streamID, 1,
                             kAudioServerPlugInIOOperationWriteMix, 100, &cycle, fullmix, NULL);
        CHECK(ring->writer.writeFrame == before + 100,
              "1 次 WriteMix 恰好写 100 帧（写入量=采样率，与 3 个 client 无关）");
        CHECK(fabs(RingSample(ring->writer.writeFrame, 1, 0) - 0.12f) < 0.001,
              "写出的是 HAL 混音的原值（不被重复累加成 0.36）");
    } else {
        CHECK(false, "写入量回归验证（共享内存映射失败）");
    }

    st = iface->StopIO(driver, devID, 1);
    CHECK(st == noErr, "StopIO 成功");

    // === 零时间戳周期必须跟随 IO 缓冲（2026-12-04 21:16 全静音事故的回归） ===
    // 权威语义：零时间戳周期恒为 48000（≥ SDK 下限 10923），与 IO 缓冲完全无关。
    // 旧版曾把它压到 lowbit(缓冲)=8，导致 HAL 把 IO 拖到几秒一次、写环冻结。
    printf("  -- 零时间戳周期恒定，不随缓冲变化 --\n");
    st = iface->StartIO(driver, devID, 1);
    CHECK(st == noErr, "StartIO 重启成功");

    const UInt32 bufs[] = { 24, 32, 64, 100, 128, 192, 256, 512, 1024, 4096 };
    for (UInt32 i = 0; i < sizeof(bufs) / sizeof(bufs[0]); i++)
    {
        UInt32 b = bufs[i];
        iface->BeginIOOperation(driver, devID, 1, kAudioServerPlugInIOOperationWriteMix, b, NULL);
        UInt32 p = ring ? ring->writer.zeroPeriod : 0;
        CHECKF(p == 48000, "缓冲 %u 帧 → 周期恒为 48000（实测 %u）", b, p);
        CHECKF(ring != NULL && ring->writer.lastIOBufferFrames == b,
               "缓冲 %u 帧 → 诊断字段记录真实缓冲", b);
    }

    // === 设备要对外声明「只支持 512 帧缓冲」===
    // 不声明时 HAL 会按自己的默认值来，实测 macOS 26 上压到 **24 帧**（0.5ms）：
    // 2000 次/秒的碎片写入 + 转发端频繁取空 → 听感全乱。声明后 HAL 会固定在 512。
    {
        AudioObjectPropertyAddress ba = { kAudioDevicePropertyBufferFrameSize,
                                          kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        UInt32 bsz = 0;
        st = iface->GetPropertyDataSize(driver, devID, 0, &ba, 0, NULL, &bsz);
        CHECK(st == noErr && bsz == sizeof(UInt32), "BufferFrameSize 数据大小 = 4");

        // 必须始终返回与 range 一致的声明值 512，不能返回 observed：
        // 返回 observed 会与 HAL 形成负反馈（HAL 用 24 → 观测 24 → 回答 24 → 锁死 24），
        // 导致 range=512 却回报 24 的矛盾状态，实测 IO 只跑 1~2 周期就停。
        UInt32 bv = 0; bsz = sizeof(bv);
        st = iface->GetPropertyData(driver, devID, 0, &ba, 0, NULL, sizeof(bv), &bsz, &bv);
        CHECKF(st == noErr && bv == 512, "BufferFrameSize 恒定返回声明值 512（%u）", bv);

        Boolean settable = true;
        st = iface->IsPropertySettable(driver, devID, 0, &ba, &settable);
        CHECK(st == noErr && !settable, "BufferFrameSize 不接受客户端改写（避免被压到 24）");

        AudioObjectPropertyAddress ra = { kAudioDevicePropertyBufferFrameSizeRange,
                                          kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        bsz = 0;
        st = iface->GetPropertyDataSize(driver, devID, 0, &ra, 0, NULL, &bsz);
        CHECK(st == noErr && bsz == sizeof(AudioValueRange), "BufferFrameSizeRange 数据大小 = AudioValueRange");
        AudioValueRange rv = { 0.0, 0.0 }; bsz = sizeof(rv);
        st = iface->GetPropertyData(driver, devID, 0, &ra, 0, NULL, sizeof(rv), &bsz, &rv);
        CHECK(st == noErr && rv.mMinimum == 512.0 && rv.mMaximum == 512.0, "BufferFrameSizeRange 固定 512..512");
    }

    // 权威语义：period = 48000（≥ SDK 下限 10923），sampleTime 恒为 period 的整数倍，
    // 运行期间 seed 恒定，hostTime 落在已过去的边界（<= now）。
    UInt32 ztp = 0; UInt32 zbsz = sizeof(ztp);
    {
        AudioObjectPropertyAddress za = { kAudioDevicePropertyZeroTimeStampPeriod,
                                          kAudioObjectPropertyScopeGlobal, 0 };
        st = iface->GetPropertyData(driver, devID, 0, &za, 0, NULL, sizeof(ztp), &zbsz, &ztp);
        CHECKF(st == noErr && ztp >= 10923, "零时间戳周期 >= SDK 下限 10923（实测 %u）", ztp);
    }
    Float64 stam1 = 0, stam2 = 0; UInt64 ht1 = 0, ht2 = 0, sd1 = 0, sd2 = 0;
    iface->GetZeroTimeStamp(driver, devID, 1, &stam1, &ht1, &sd1);
    usleep(15000);
    iface->GetZeroTimeStamp(driver, devID, 1, &stam2, &ht2, &sd2);
    CHECKF((UInt64)stam1 % ztp == 0 && (UInt64)stam2 % ztp == 0,
           "sampleTime 恒为 period 的整数倍（%u）", ztp);
    CHECK(stam2 >= stam1, "sampleTime 非递减（同一周期内可相等）");
    CHECK(sd1 == sd2, "运行期间 seed 恒定（时间轴未跳变）");
    CHECK(ht1 <= mach_absolute_time() && ht2 <= mach_absolute_time(),
          "hostTime 始终落在过去/现在（<= now）");

    // 缓冲在运行中变化不得改 period、不得换 seed：缓冲与零时间戳周期无关。
    UInt64 seedBefore = sd2;
    iface->BeginIOOperation(driver, devID, 1, kAudioServerPlugInIOOperationWriteMix, 192, NULL);
    Float64 stam3 = 0; UInt64 ht3 = 0, sd3 = 0;
    iface->GetZeroTimeStamp(driver, devID, 1, &stam3, &ht3, &sd3);
    CHECK(sd3 == seedBefore, "缓冲变化时 seed 不变（不再无谓重置时间轴）");
    CHECK(ring != NULL && ring->writer.zeroPeriod == 48000, "周期恒定 48000（不随缓冲收敛）");

    st = iface->StopIO(driver, devID, 1);
    CHECK(st == noErr, "StopIO 成功（收尾）");

    // === v4 音量写入者溯源：用真实 pid 写一次 ===
    // 前面所有音量用例都以 pid=0 调用（= 宿主代写），只能验证"记录本身"；
    // 这一条用本进程真实 pid，验证 proc_pidpath 解析与按进程聚合确实通了。
    printf("  -- v4 音量写入者 --\n");
    {
        addr.mSelector = kAudioDevicePropertyVolumeScalar;
        Float32 vSelf = 0.42f;
        st = iface->SetPropertyData(driver, devID, getpid(), &addr, 0, NULL,
                                    sizeof(vSelf), &vSelf);
        CHECK(st == noErr, "以真实 pid 写入音量成功");

        // P1-8：再写一次完全相同的值 —— 必须被幂等吸收（noErr，但不发布不广播）
        st = iface->SetPropertyData(driver, devID, getpid(), &addr, 0, NULL,
                                    sizeof(vSelf), &vSelf);
        CHECK(st == noErr, "重复写同值仍返回 noErr（幂等路径不报错）" );
    }

    // === v5 静音读值探针 + P1-10 语义（静音不再读成 0）===
    // 真机已证：静音读 0 会被客户端写回，把 volume 烧成 0。这里锁死新语义：
    //   · 静音时标量读回保留音量（对齐原生设备，音量条保持原位）
    //   · 静音时写同值 = 回声，既不吸收音量也不解除静音
    //   · 静音时写不同值才是用户操作，解除静音
    // 探针方面：证明「0 值写入」仍被抓得到（否则回归监控是瞎的）。
    printf("  -- v5 静音读值/语义 --\n");
    {
        AudioObjectPropertyAddress muteAddr = { kAudioDevicePropertyMute,
                                                kAudioObjectPropertyScopeOutput,
                                                kAudioObjectPropertyElementMain };
        // 显式指定地址，不依赖上一段留下的 mSelector
        addr.mSelector = kAudioDevicePropertyVolumeScalar;
        addr.mScope    = kAudioObjectPropertyScopeOutput;
        addr.mElement  = kAudioObjectPropertyElementMain;

        // 前置：写一个明确的非零值。它绝不能被算进 "0 值写入"。
        Float32 keep = 0.5f;
        CHECK(iface->SetPropertyData(driver, devID, getpid(), &addr, 0, NULL,
                                     sizeof(keep), &keep) == noErr, "前置：写入音量 0.5");

        MacHeadMuteProbe before;
        SmokeReadMuteProbe(&before);

        UInt32 on = 1;
        CHECK(iface->SetPropertyData(driver, devID, getpid(), &muteAddr, 0, NULL,
                                     sizeof(on), &on) == noErr, "静音成功");

        // 关键断言 1：静音时标量读回保留值，不是 0
        Float32 rb = -1.0f;
        UInt32 sz = sizeof(rb);
        CHECK(iface->GetPropertyData(driver, devID, getpid(), &addr, 0, NULL,
                                     sizeof(rb), &sz, &rb) == noErr, "静音下读 VolumeScalar 成功");
        CHECKF(rb > 0.4f,
               "静音时标量读回保留音量 %.4f（不再是 0）—— 客户端无从把 0 写回",
               (double)rb);

        // 关键断言 2：dB 与标量必须一致（改动前这里会分叉成 0 / -6.02）
        Float32 dbOn = -1.0f;
        UInt32 dsz = sizeof(dbOn);
        AudioObjectPropertyAddress dbAddr = { kAudioDevicePropertyVolumeDecibels,
                                              kAudioObjectPropertyScopeOutput,
                                              kAudioObjectPropertyElementMain };
        if (iface->GetPropertyData(driver, devID, getpid(), &dbAddr, 0, NULL,
                                   sizeof(dbOn), &dsz, &dbOn) == noErr)
            CHECKF(dbOn > -12.0f, "静音时 Decibels 与标量一致（%.2f dB，不是 -96）", (double)dbOn);

        // 关键断言 3：HAL 回声（同值写回）绝不能解除静音
        st = iface->SetPropertyData(driver, devID, getpid(), &addr, 0, NULL,
                                    sizeof(rb), &rb);
        CHECK(st == noErr, "把读到的保留值原样写回（模拟 HAL Reconcile）");
        UInt32 mutedAfter = 0;
        UInt32 msz = sizeof(mutedAfter);
        iface->GetPropertyData(driver, devID, getpid(), &muteAddr, 0, NULL,
                               sizeof(mutedAfter), &msz, &mutedAfter);
        CHECKF(mutedAfter == 1u, "同值写回没有解除静音（mute=%u）—— 否则等于换个方式翻车",
               (unsigned)mutedAfter);

        // 关键断言 4：真用户改值才解除静音
        Float32 user = 0.31f;
        iface->SetPropertyData(driver, devID, getpid(), &addr, 0, NULL, sizeof(user), &user);
        msz = sizeof(mutedAfter);
        iface->GetPropertyData(driver, devID, getpid(), &muteAddr, 0, NULL,
                               sizeof(mutedAfter), &msz, &mutedAfter);
        CHECKF(mutedAfter == 0u, "改成不同值后解除静音（mute=%u）—— 与系统行为一致",
               (unsigned)mutedAfter);

        // 探针：再静音并写一次 0 —— P1-11 起这次写入会被吸收（不改音量、不解除静音），
        // 但必须仍然记账：回归监控要能看见「有人试图写 0」。
        iface->SetPropertyData(driver, devID, getpid(), &muteAddr, 0, NULL, sizeof(on), &on);
        Float32 zero = 0.0f;
        iface->SetPropertyData(driver, devID, getpid(), &addr, 0, NULL, sizeof(zero), &zero);

        Float32 stillThere = -1.0f;
        sz = sizeof(stillThere);
        iface->GetPropertyData(driver, devID, getpid(), &addr, 0, NULL,
                               sizeof(stillThere), &sz, &stillThere);
        CHECKF(stillThere > 0.2f,
               "静音态写 0 被吸收，真实音量没被烧掉（仍为 %.4f）", (double)stillThere);

        MacHeadMuteProbe after;
        SmokeReadMuteProbe(&after);
        CHECKF(after.zeroWrites == before.zeroWrites + 1,
               "0 值写入恰好计一次、非零写入不计（%llu → %llu）",
               (unsigned long long)before.zeroWrites, (unsigned long long)after.zeroWrites);
        CHECKF(after.zeroWritesWhileMuted == before.zeroWritesWhileMuted + 1,
               "静音态写 0 仍被标记为危险信号（%llu → %llu）",
               (unsigned long long)before.zeroWritesWhileMuted,
               (unsigned long long)after.zeroWritesWhileMuted);
        CHECKF(after.zeroWritesAfterMutedRead == before.zeroWritesAfterMutedRead + 1,
               "读标量后 1 秒内的 0 写入被归因为回写（%llu → %llu）",
               (unsigned long long)before.zeroWritesAfterMutedRead,
               (unsigned long long)after.zeroWritesAfterMutedRead);
        CHECKF(after.mutedScalarReads > before.mutedScalarReads,
               "静音态读标量被计数（%llu → %llu）",
               (unsigned long long)before.mutedScalarReads,
               (unsigned long long)after.mutedScalarReads);
        CHECKF(after.lastZeroWritePid == (uint32_t)getpid(),
               "最近一次 0 值写入的 pid 被记录（期望 %d，实测 %u）",
               (int)getpid(), after.lastZeroWritePid);

        // 收尾：解除静音并恢复音量，避免污染真机状态与后续断言
        UInt32 off = 0;
        iface->SetPropertyData(driver, devID, getpid(), &muteAddr, 0, NULL, sizeof(off), &off);
        Float32 restore = 0.42f;
        iface->SetPropertyData(driver, devID, getpid(), &addr, 0, NULL,
                               sizeof(restore), &restore);
    }

    // === v3 争用探针：方案 A 之后锁已无非实时持有者，overlapEvents 必须为 0 ===
    // 这一项同时验证两件事：StartIO/StopIO 在正常边界不会误报"撞上实时线程"，
    // 以及 WriteMix 确实在记持锁耗时（maxHoldTicks > 0 说明埋点接上了）。
    printf("  -- v3 争用探针 --\n");
    {
        char dpath[512];
        snprintf(dpath, sizeof(dpath), "%s.iodiag", SmokeShmPath());
        int dfd = open(dpath, O_RDONLY);
        if (dfd < 0)
        {
            CHECKF(false, "诊断文件可打开（%s）", dpath);
        }
        else
        {
            MacHeadIODiag* dg = (MacHeadIODiag*)mmap(NULL, sizeof(MacHeadIODiag),
                                                     PROT_READ, MAP_SHARED, dfd, 0);
            if (dg == MAP_FAILED)
            {
                CHECK(false, "诊断文件可 mmap");
            }
            else
            {
                CHECK(dg->magic == kMacHeadIODiagMagic, "诊断文件 magic 正确");
                CHECKF(dg->version >= 3u, "诊断布局为 v3（实测 v%u）", dg->version);
                CHECKF(dg->overlapEvents == 0,
                       "正常 StartIO/StopIO 边界不误报争用（实测 %llu 次）",
                       (unsigned long long)dg->overlapEvents);
                CHECKF(dg->maxHoldTicks > 0,
                       "WriteMix 持锁耗时已记录（maxHoldTicks=%llu）",
                       (unsigned long long)dg->maxHoldTicks);
                CHECKF(dg->doCalled[kIODiag_WriteMix] > 0,
                       "WriteMix doCalled 增长（%llu 次）",
                       (unsigned long long)dg->doCalled[kIODiag_WriteMix]);

                // v4：音量写入者溯源
                CHECKF(dg->version >= 4u, "诊断布局为 v4（实测 v%u）", dg->version);
                CHECKF(dg->volWriters.totalWrites > 0,
                       "音量/静音写入已被记录（%llu 次）",
                       (unsigned long long)dg->volWriters.totalWrites);
                {
                    // 用真实 pid 写入的那一次必须被解析成可执行文件名，
                    // 而不是退回 "pid NNNN"（那说明 proc_pidpath 没成功）。
                    int found = 0;
                    char name[kVolPathLen + 1];
                    for (uint32_t i = 0; i < dg->volWriters.usedSlots && i < (uint32_t)kVolWriterSlots; i++)
                    {
                        const MacHeadVolWriter* w = &dg->volWriters.slots[i];
                        memcpy(name, (const void*)w->path, kVolPathLen);
                        name[kVolPathLen] = '\0';
                        if ((pid_t)w->lastPid == getpid() && strstr(name, "driver-smoke") != NULL)
                            found = 1;
                    }
                    CHECKF(found, "真实 pid 被解析成可执行文件名（共 %u 个槽位）",
                           (unsigned)dg->volWriters.usedSlots);
                }
                // P1-8：回声必须被吸收。上面显式重复写过同值，这里至少要有 1 次。
                CHECKF(dg->volWriters.absorbedWrites >= 1,
                       "重复写入被幂等吸收（absorbed=%u / 总写入=%llu）",
                       (unsigned)dg->volWriters.absorbedWrites,
                       (unsigned long long)dg->volWriters.totalWrites);
                CHECKF(dg->volWriters.absorbedWrites < dg->volWriters.totalWrites,
                       "并非所有写入都被吸收（生效=%llu）",
                       (unsigned long long)(dg->volWriters.totalWrites
                                            - dg->volWriters.absorbedWrites));

                // v5：静音读值探针（P1-9）。上面已制造过一次「静音读 0 → 写回 0」，
                // 这里断言计数器确实接上了；同时确认 0 值计数没有把正常写入算进来。
                CHECKF(dg->version >= 5u, "诊断布局为 v5（实测 v%u）", dg->version);
                CHECKF(dg->muteProbe.mutedScalarReads >= 1,
                       "静音读标量计数已接上（%llu 次）",
                       (unsigned long long)dg->muteProbe.mutedScalarReads);
                CHECKF(dg->muteProbe.zeroWritesWhileMuted >= 1,
                       "静音态写 0 已被捕获（%llu 次）",
                       (unsigned long long)dg->muteProbe.zeroWritesWhileMuted);
                CHECKF(dg->muteProbe.zeroWritesAfterMutedRead >= 1,
                       "发出 0 后 1 秒内的 0 写入已被归因（%llu 次）",
                       (unsigned long long)dg->muteProbe.zeroWritesAfterMutedRead);
                CHECKF(dg->muteProbe.zeroWrites < dg->volWriters.totalWrites,
                       "0 值写入只占写入总数的一部分（%llu / %llu）—— 非零写入未被误计",
                       (unsigned long long)dg->muteProbe.zeroWrites,
                       (unsigned long long)dg->volWriters.totalWrites);
                munmap(dg, sizeof(MacHeadIODiag));
            }
            close(dfd);
        }
    }

    printf("\n=== 结果 ===\n");
    if (gFailures == 0) printf("✅ 全部通过（%d 项检查）\n", gChecks);
    else printf("❌ %d / %d 项失败\n", gFailures, gChecks);

    return gFailures == 0 ? 0 : 1;
}
