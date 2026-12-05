# MacHead 虚拟音频驱动 —— 排期与实施方案

> 目标：不开 eqMac，让 DELL P2415Q 这类「DDC 音量不可控 + 无硬件音量属性」的显示器
> 也能用软件调音量，且**声音仍从显示器喇叭出来**。

---

## 1. 为什么必须做驱动（技术前提）

| 事实 | 证据 |
|---|---|
| DELL P2415Q 经 DP 直通，系统里**没有** `VolumeScalar` 可写属性 | CoreAudio 探针：`settable=false` |
| 该屏 DDC 音量**读写都不通** | 写入返回 true 但用户实测无任何声音变化 |
| eqMac 能调，是因为它**自建了虚拟音频设备** | 已装 `eqMac.driver` 内含 `AppDriverSharedMemory` + `RingBuffer` |

所以唯一的软件通道是：**系统声音先进入我们自己的虚拟设备（软件增益），再由我们转发到 DELL**。
这就是 eqMac 的原理，也是本方案要复刻的东西。

### 架构

```
应用 → 默认输出 = MacHead Virtual Output（HAL 驱动，跑在 coreaudiod 内）
                            │  ProcessOutput：施加软件增益
                            ↓
                   共享内存环形缓冲（无锁）
                            ↓
       MacHead App 转发引擎（AUHAL → DELL P2415Q 设备，非默认设备）
                            ↓
                       DELL P2415Q 喇叭
```

**关键点**：转发引擎必须显式绑定 DELL 的设备 ID。若用「默认输出」作为目标，会因为默认输出正是虚拟设备而形成回环啸叫。

---

## 2. 阶段排期

| 阶段 | 内容 | 产出 | 验收标准 | 预估 |
|---|---|---|---|---|
| **G0** | 可行性关卡：ad-hoc 签名驱动能否被 `coreaudiod` 加载 | `driver/`、`build/MacHeadAudio.driver`、`gate-test.sh` | 系统音频设备列表出现 `MacHead Virtual Output` | ✅ 已通过（2026-12-04 09:11，ad-hoc 即可） |
| **P1** | 驱动接入共享内存环形缓冲 + 控制块 | 驱动内 lock-free ring buffer | 用户态工具能持续读到音频数据，无溢出、无丢帧 | ✅ 真机通过（2026-12-04 11:05）：1500 次回调 / 交付 99.9% / 溢出 0 / 左440右660 |
| **P2** | 转发引擎：AUHAL 直连 DELL，拉取 ring buffer 播放 | `driver/machead-forward.c`（C 版验证器，稳定后再搬进 Swift） | 环里的音频推进 DELL 的 IO 缓冲且非静音 | ✅ 代码完成（2026-12-04 11:50），待真机 `sudo ./driver/forward-test.sh` |
| **P3** | 时钟漂移补偿（最难） | 自适应重采样 | 连续播放 30 分钟无爆音、无累积延迟 | 1–2 天 |
| **P4** | 通道编排与安全兜底 | 启停编排 + watchdog | 强杀引擎后声音自动回到 DELL，不哑火 | 0.5 天 |
| **P5** | 安装/卸载/构建集成 | `install-driver.sh`、`build.sh` 集成 | 干净机器一键安装成功，可完整卸载 | 0.5 天 |
| **P6** | 回归与文档 | 文档、验证清单、回滚方案 | DDC 可用的屏（PHL）仍走 DDC，不被虚拟驱动接管 | 0.5–1 天 |

**合计约 5–7 个工作日**（不含等待证书审批）。

---

## 3. G0 关卡（当前卡点）

### 为什么这是卡点

- 本机**没有 Developer ID 证书**（`security find-identity` 只有 Apple Development / iPhone 证书）
- 系统里现存的第三方 HAL 驱动（eqMac、Oray）**全部是 Developer ID 签名 + 公证**
- `coreaudiod` 对 HAL 插件有签名校验；ad-hoc 签名是否被接受**必须实测**，不能靠推断

### 执行方式

```bash
cd /Users/jackey/code/MT-MacControl
sudo ./driver/gate-test.sh
```

脚本行为（可逆、不改默认输出）：
1. **轮次 A**：ad-hoc 签名 → 安装 → `killall coreaudiod` → 轮询检测
2. **轮次 B**（仅当 A 失败）：用 `Apple Development` 证书重签再测一次
3. 输出结果矩阵 + `coreaudiod` 日志 + 崩溃报告

这样一次运行就能区分「签名身份问题」和「代码/系统策略问题」：A、B 都失败 ⇒ 与签名无关。

卸载：`sudo ./driver/gate-test.sh --cleanup`

### 第一轮失败与修复（2026-12-04 07:50）

第一次 G0 结果为 `FAIL`，系统日志里**完全没有** `MacHeadAudio` 的记录，也没有"签名被拒"的报错。

根因是驱动自身的 bug，不是签名：

```c
// 错误写法
*outInterface = &gState;          // 返回了状态结构体
// 正确写法
*outInterface = inDriver;         // 必须返回驱动接口表
```

`QueryInterface` 是 `coreaudiod` 加载驱动后的**第一个调用**。返回错误的 vtable 会让 host 直接解析失败，设备自然无法枚举。

**原冒烟测试没抓到这个 bug 的原因**：它直接 `(AudioServerPlugInDriverInterface*)driver` 强转后就调 `Initialize`，完全跳过了 `QueryInterface`——而这恰恰是系统唯一必走、也是最容易写错的入口。

修复后：新增 `QueryInterface` 三项断言（返回指针一致性、未知 UUID 行为、接口表可读性），冒烟测试从 20 项扩到 **29 项，全部通过**。

**教训**：驱动类代码的冒烟测试必须按 host 的真实调用顺序走（Create → **QueryInterface** → Initialize → ...），不能跳步。

### 第二轮失败与修复（2026-12-04 07:53）

第二次 G0 结果：`A=FAIL`、`B=SIGN_ERROR`、日志里依然**没有任何** `MacHeadAudio` 记录、`coreaudiod` 没崩。

用三个对照实验（不依赖 sudo、不依赖系统日志）定位到 **2 个真 bug + 1 个环境 bug + 2 个工具缺陷**：

| # | 问题 | 证据 | 修复 |
|---|---|---|---|
| 1 | **工厂返回值约定错误**（最致命） | `eqMac.driver`（本机可用）`Create()` 返回的是「指针的指针」：`ret[0]` 才指向 vtable，`ret[1]` 不是代码地址。我们返回 vtable 本身，`_reserved == NULL`。宿主按 COM 约定解一次引用就拿到 `NULL`，于是**静默跳过整个驱动**——完全符合"无日志、无崩溃、无设备"的现象 | `gDriverInterface._reserved = (void*)&gDriverInterface`，两种约定都落到同一张表 |
| 2 | **Info.plist 违规** | 头文件明确规定：`AudioServerPlugIn_Network` 这个键「存在就必须为 true」，我们写了 `false` | 删除该键（P0 不需要网络） |
| 3 | 轮次 B 签名方式错 | `errSecInternalComponent` + root 的钥匙串里没有登录用户私钥 | 改为「以 `$SUDO_USER` 身份签好，再 `ditto` 安装」 |
| 4 | 检测手段不可靠 | `system_profiler` 每次 1~3 秒且有缓存，易假阴性 | 新增 `build/device-probe`，直接走 HAL API，毫秒级 |
| 5 | 无法区分"没加载"和"加载了没发布设备" | 原脚本只有一个信号 | 新增 `lsof` 判定 `coreaudiod` 是否装载了二进制 |

**关键外部事实**：macOS 26 起 `coreaudiod` 拒绝未签名与 ad-hoc 签名的驱动，必须有真实 Team ID（社区实证 + 本机所有可用的第三方 HAL 驱动都带 Team ID：`eqMac`=JZA6C97KJA、`Oray`=ZBNMDRTU32）。因此**轮次 A 的 ad-hoc 失败是预期行为，不是代码问题**——真正决定成败的是轮次 B。

同时确认代码侧无问题：用 `CFPlugIn` 的真实加载路径（`CFPlugInCreate` → `CFPlugInInstanceCreate`，与 `coreaudiod` 同一条路）加载我们的 bundle，工厂注册、`Create`、`Initialize`、`OwnedObjects` 全部正常，`OwnedObjects` 正确返回设备 ID 2。

### 第三轮：驱动其实被加载了，是崩溃（2026-12-04 08:03）

这一轮彻底翻掉了前两轮的结论。决定性证据只有一行内核日志：

```
kernel: Core Audio Driver (MacHeadAudio.[70159] Corpse failure, too many 6
```

含义：

| 之前的推断 | 实际情况 |
|---|---|
| "系统层面没加载" | **加载了**。新版 macOS 的 HAL 插件跑在独立宿主进程 `com.apple.audio.Core-Audio-Driver-Service.helper`（`lsof` 里显示为 `Core Audio`），进程崩溃就消失，所以 `lsof` 抓不到 → 假阴性 |
| "ad-hoc 签名被拒绝" | **ad-hoc 是被接受的**。轮次 A 装的就是 ad-hoc 版本，它被加载后才崩的；轮次 B 反而因为签名 bug 没装上去 |
| "没有崩溃报告" | 有。文件名是 `com.apple.audio.Core-Audio-Driver-Service.helper-*.ips`，原来的 `grep -i coreaudio` 匹配不到（名字里带空格） |

崩溃栈（自动解析）：

```
__CF_IS_OBJC ← CFStringGetLength ← AMCP::HAL::pack_property_data(HAL_Property_Type_Code,...)
             ← -[Core_Audio_Driver get_property_data:qualifier:data_size:reply:]
```

**真 bug**：`kAudioPlugInPropertyResourceBundle`（`'rsrc'`）的类型是 **CFBundleRef / CFURLRef**，不是 CFString。
我们回了一个 CFString（`gEmptyStringRef`），宿主按 bundle 去解引用 → PAC 校验失败 → 进程被杀。

本地复现验证：把任意 CFString 传给 `CFBundleCopyBundleURL()`，得到 `Trace/BPT trap: 5`
（`EXC_BREAKPOINT`，与崩溃报告的异常类型一致）。

**修复**：本驱动没有资源包，直接不声明 `'rsrc'`（`HasProperty` / `GetPropertyDataSize` / `GetPropertyData` 三处全删）。
宿主不会来问未声明的属性。

同时修掉两个同类隐患（同一个"别让宿主拿到错误类型/错误对象"的思路）：

- `kAudioObjectPropertyOwnedObjects` 原实现忽略 qualifier。宿主问"这个插件下有哪些 stream"时会把 device ID 当 stream 回过去。
  现在按 qualifier 里的类过滤，只回直接子对象。
- `kAudioDevicePropertyStreams` 原实现忽略 scope，输入方向也回一个输出流。现在输入 scope 回 0 个。

配套加固：

- 冒烟测试新增「字符串属性类型校验」7 项 + OwnedObjects/输入流 3 项：每个 CFString 属性都必须通过 `CFGetTypeID() == CFStringGetTypeID()`，
  并断言不再声明 `'rsrc'`。整套 **40 项全过**。
- `gate-test.sh` 新增 `driver_crash_count()`：从内核日志数 `Corpse` 次数。**崩溃次数 > 0 优先于装载状态判定**，
  避免再次被 `lsof` 假阴性误导。
- 诊断段自动解析最近一份 `.ips` 的栈顶 6 帧，不用再手工 python 解 JSON。
- 修轮次 B 的 `Permission denied`：`mktemp -d` 建的是 0700 root 目录，以登录用户签名进不去 → `chmod 755`。

### 第四轮：`'rsrc'` 不是唯一一处（2026-12-04 08:09）

去掉 `'rsrc'` 后仍然崩，栈完全一样：

```
__CF_IS_OBJC(x0=7=CFString 的 typeID, x1=垃圾指针) ← CFStringGetLength
  ← AMCP::HAL::pack_property_data ← -[Core_Audio_Driver get_property_data:...]
```

说明还有别的 CFString 属性在「宿主按 CFString 打包、我们却没给字符串」。

关键机制（从宿主二进制里读出来的）：宿主并不调用 `HasProperty` 来筛选要打包的类型，
它按 **属性类型表** 决定打包方式：类型是 CFString 就把回复缓冲区前 8 字节当 `CFStringRef` 解引用。
所以我们一旦对某个 CFString 属性返回错误/空回复，缓冲区里就是未初始化内存（本次是 `0x7891018540`），
`CFStringGetLength` 直接 PAC 失败被 SIGKILL。

补齐所有 CFString 类型属性（返回合法空串，`gEmptyStringRef`）：

| 属性 | fourcc | 之前的处理 |
|---|---|---|
| `kAudioObjectPropertyElementName` | `elem` | 未实现（宿主按通道元素名来问） |
| `kAudioObjectPropertyElementCategoryName` | `elcn` | 未实现 |
| `kAudioObjectPropertyElementNumberName` | `elnm` | 未实现 |
| `kAudioDevicePropertyConfigurationApplication` | `capp` | 未实现 |

三处（`HasProperty` / `GetPropertyDataSize` / `GetPropertyData`）× 三个对象（PlugIn / Device / Stream）全部对齐。

配套：驱动内新增 `os_log` 调用轨迹（subsystem `com.machead.audio`），
`gate-test.sh` 诊断段直接回放「最后 30 条 GET/SET」——若再崩，最后一行就是出事属性，
不需要再猜。冒烟测试补到 **45 项**（新增元素名/`capp` 类型断言）。

### 第五轮：真凶是「堆字符串被宿主 release 掉」（2026-12-04 08:24）

加了 os_log 调用轨迹后，崩溃前最后两条记录是：

```
GET obj=2 sel=lnam scope=glob el=0 size=8   08:24:16.354825
GET obj=2 sel=lnam scope=glob el=0 size=8   08:24:16.355120   ← 10 微秒后进程被杀
```

`lnam` = `kAudioObjectPropertyName`（设备名，CFString 类型）。**第一次取值成功，第二次取值就崩**。

结论：宿主对 CFString 属性按「+1 拥有」处理——打包完就 `CFRelease` 掉它。
我们用 `CFStringCreateWithCString` 建的堆字符串 refcount=1，第一次取值后即被释放，
第二次拿到的是悬垂指针；读到的对象头是 malloc 空闲链表的 PAC 签名值（`0x7891018540`、`x8=0x88..07`），
再被当 CFString 解引用 → `PAC_EXCEPTION` → SIGKILL。

**修复**：改用 `CFSTR()` 生成永生常量字符串（retain/release 都是空操作），与 Apple 官方 HAL 样例一致。

冒烟测试新增两条守坑断言（47 项全过）：

```
✅ 取到设备名字符串
✅ 宿主 CFRelease 后再次取值仍是合法 CFString
```

这条断言的顺序就是「取 → CFRelease → 再取」，是唯一能复现该 bug 的写法；
原来 45 项全绿却抓不到，因为测试从来不释放取到的字符串。

### 第六轮：G0 实际通过，但结论被 lsof 假阴性遮住了（2026-12-04 09:11）

本轮 gate-test 输出：

```
✅ 轮次 A（ad-hoc） 通过：设备已出现在 HAL 设备列表
·  驱动二进制未被装载（系统层面没加载）        ← 自相矛盾
A（ad-hoc 无 Team ID）  PASS   no   yes   0
```

**设备在、还说没装载，是判定写错了，不是驱动有问题。** 理由很硬：

- 设备名 `MacHead Virtual Output` 和 UID `MacHeadVirtualAudioDevice_UID` **都是驱动 `GetPropertyData` 的返回值**。
  宿主要拿到这两个字符串，只能先 `dlopen` 我们的 bundle、调 `Create`、过 `QueryInterface`、再调 `GetPropertyData`。
- 设备出现在 HAL 列表 + 崩溃次数 0 ＝ 驱动已装载并稳定运行。

`lsof` 之所以看不到，是因为 HAL 插件跑在独立宿主进程 `com.apple.audio.Core-Audio-Driver-Service.helper`，
新版 macOS 下 `lsof` 对这类进程的映射经常直接不给（连 eqMac / Oray 这些能正常工作的驱动也扫不到）。
**结论：`lsof` 只能当参考信号，不能当判据。**

判定改为三信号交叉（`driver/gate-test.sh`）：

| 信号 | 权重 | 说明 |
|---|---|---|
| 设备名/UID 能读出来 | **决定性** | 字符串由驱动返回，读到即证明代码在跑 |
| 驱动 os_log（`GET/SET` 条数） | **决定性** | 驱动自己打的日志，宿主不可能伪造 |
| `lsof` 有映射 | 参考 | 为空不代表没加载，只用来加分 |
| 崩溃次数 > 0 | 否决 | 优先于一切，说明装载后崩了 |

#### 顺带挖出的真 bug：音量属性类型写错（Float64 vs Float32）

修判定时顺手对了一遍 HAL 属性类型表，发现音量四件套全按 `Float64`（8 字节）声明并返回：

```c
case kAudioDevicePropertyVolumeScalar:      // 规范是 Float32
    *outDataSize = sizeof(Float64);          // ← 声明 8 字节
```

宿主按 `pack_property_data` 的类型表（Float32 / 4 字节）打包，长度对不上就把整个属性丢掉。
外部表现正是 `device-probe` 里那行 **`MacHead Virtual Output ... 音量可写 no`** ——
`AudioObjectIsPropertySettable` 在客户端永远返回 false，系统音量条推不动。

修复：`VolumeScalar` / `VolumeDecibels` / `VolumeScalarToDecibels` / `VolumeDecibelsToScalar`
四处尺寸与返回值统一改成 `Float32`。

#### 新增 `driver/driver-verify`：用功能证明装载

不再靠推断，直接跑一条真实业务链路：

| 断言 | 意义 |
|---|---|
| 设备存在且 UID == `MacHeadVirtualAudioDevice_UID` | 确认是本驱动的实例，不是同名残留 |
| 输出流 ≥ 1、输入流 == 0 | 系统不会把它当输入设备 |
| `VolumeScalar` 可写 | 能调音量 |
| 写 0.42 → 读回 0.42（±0.02） | Set/Get 全链路通，不只是"属性存在" |
| `Mute` 写 1 → 读回 1，再还原 | 静音可用 |

`gate-test.sh` 在设备出现后自动跑它，结果矩阵新增「功能验证」列：`全绿` / `有失败项`。
**「设备出现」只算 G0 通过；「功能全绿」才算真正能调音量。**

另外给 `device-probe` 的所有调用加了 6 秒超时（`perl alarm`）：万一驱动把音频宿主拖死，
脚本会明确报 `HAL 无响应` 并自动重启 `coreaudiod`，而不是无限挂住。

### 第七轮：CPU 打满 + 音量真正缺的是「控制对象」（2026-12-04 10:30）

轮次 A/B 现场：A 有 630 条属性日志但设备没出现；B 设备一出现，15 秒内 HAL 就无响应，机器 CPU 打满。

重启后逐个属性探测，得到两条硬结论：

| 探测项 | 结果 |
|---|---|
| 设备级 `VolumeScalar`（`volm`） | `has=0`，OSStatus `'what'`（unknown property） |
| `ControlList` | 只有 HAL 自动加的 `evis`，没有 `vlme` / `mute` |
| 对照：`MacBook Air扬声器` / `OrayVirtualAudioDevice` | `controlList` 都含 `vlme` + `mute`，设备级音量也 `has=1` |

**结论：HAL 不代理「设备级 VolumeScalar」。** 系统只认 `ControlList` 里的控制对象；
控制对象存在时，HAL 才会顺手把设备级音量也合成出来（对照组的 `volHas=1` 就是这么来的）。
我们返回空控制列表 → 客户端一律 `'what'` → 音量条推不动。

#### 修复

1. **新增两个控制对象**：`kObjectID_VolumeControl`(4, `vlme`) + `kObjectID_MuteControl`(5, `mute`)。
   - 设备 `ControlList` 返回这两个 ID；`OwnedObjects` 支持按 `kAudioControlClassID` 过滤。
   - 音量控制属性：`lcsv`(ScalarValue) / `lcdv`(DecibelValue) / `lcdr`(Range) / `lcsd` / `lcds`，全部 `Float32`。
   - 静音控制属性：`bcvl`(Value)，`UInt32`。
   - `SetPropertyData` 入口原本硬性 `inObjectID != kObjectID_Device` 直接拒绝，必须放开控制对象。
2. **零时间戳修正**：`kZeroTimeStampPeriod` 4800 → **512**，并把 `outSampleTime` 对齐到周期边界、
   保证单调不减。原实现每次调用都返回变化的值且不对齐，宿主会不停重问 → IO 线程空转。
3. **日志限流**：`GetPropertyData` 前 40 条逐条打，之后 1/256 抽样。宿主高频轮询时，
   逐条 `os_log` 自己就会变成热点。

#### 安全网（本轮重点：不再把用户机器烧掉）

`gate-test.sh` 新增：

| 机制 | 行为 |
|---|---|
| 启动前自清理 | 检测到已安装副本先卸载再测（重启后系统会自动装载旧版，必须清） |
| CPU 看门狗 `guard_spin` | 连续 3 次采样 `coreaudiod` / 驱动宿主，**≥40%** 判定死循环 |
| 自动回滚 `rollback_driver` | 删驱动 + 重启音频，机器立刻恢复正常 |
| 死循环即中止 | 轮次 A 命中后**不再进轮次 B**，避免把坏驱动再装回去 |
| 验证超时重试 | `driver-verify` 首次超时再试一次，两次都超时才判定宿主被拖死 |
| `--keep` | 保留现场（供 `sample` 抓栈） |
| `--cpu` | 只打印 CPU 前 12 + 音频进程 + 安装状态，不碰驱动 |

冒烟测试同步扩到 **57 项**（新增 8 项控制对象断言：ControlList 数量、`vlme`/`mute` 类别、
可写、写入 0.25 读回 0.25、静音写 1 读 1）。

### 第八轮：CPU 136% 的真因 —— ControlList 尺寸不一致（2026-12-04 10:32）

#### 现场证据（用户真机 gate-test）

驱动属性轨迹在枚举完 `clkd` 之后，只剩一种调用，每秒约 217 次，一直持续到进程被杀：

```
GET obj=2 sel=tran scope=glob el=0 size=4  #39  (10:27:51.744)
GET obj=2 sel=tran scope=glob el=0 size=4  #256 (10:27:52.876)
GET obj=2 sel=tran scope=glob el=0 size=4  #512 (10:27:54.055)
```

`tran` = `kAudioDeviceTransportType`。宿主在 4.6ms 的节奏上反复问传输类型 = "在等某个条件成立"的轮询；
而 217 次 XPC/秒撑不起 1.4 个核，说明真正空转的是宿主内部的设备/控制表维护线程，属性调用只是它的副产物。

#### 根因：`GetPropertyDataSize` 报 0，`GetPropertyData` 却回 8 字节

| 调用 | 修前 | 修后 |
|---|---|---|
| `GetPropertyDataSize(device, ControlList)` | **0** | `2 × sizeof(AudioObjectID) = 8` |
| `GetPropertyData(device, ControlList)` | 2 个 ID（8 字节） | 8 字节 |

宿主按 size 分配缓冲区 → 拿到 0 字节 → 认为设备没有控制对象；但 `OwnedObjects` 里又明确有
`vlme` / `mute` 两个控制。于是宿主进入 **注册 → 刷新时消失 → 注销 → 再注册** 的循环，每轮都要
重建设备状态（含反复读 `tran`），CPU 直接打满。这是上一轮加控制对象时漏改 size 造成的。

#### 第二个规范违反：零时间戳返回了"过去"

`GetZeroTimeStamp` 之前返回的是**本周期起点**（已经过去的 host time）。Apple NullAudio 示例的语义是
返回**下一个**零时间戳，`outHostTime` 必须严格大于当前时刻。返回过去时刻会让宿主认为错过一个周期、
立刻再问 → IO 线程忙等。

修法：周期号 `n` 单调递增，取满足 `n × period / rate > elapsed` 的最小 n；
`outSampleTime = n × period`，`outHostTime = anchor + n × period / rate`。

#### 诊断盲区补齐

之前只记录属性调用，`GetZeroTimeStamp` / `StartIO` 一条日志都没有 —— 恰好是 IO 线程空转的盲区。
现补：`STARTIO` / `STOPIO` 逐次记录，`ZTS` 前 5 次 + 每 20000 次抽样。

#### 安全网升级

| 机制 | 变化 |
|---|---|
| CPU 采样口径 | 只认 `coreaudiod` 与 `MacHeadAudio` 宿主，避免被 eqMac / Oray 的 helper 误判 |
| 命中死循环时 | **先自动取证再回滚**：`sample <pid> 2` 抓调用栈、导出驱动日志、打印 `STARTIO/ZTS` 轨迹 |
| 产物 | `/tmp/machead-spin-<时间>.txt`（调用栈）、`/tmp/machead-spin-log-<时间>.txt`（驱动日志） |

冒烟测试补 2 条断言：`ControlList` 的 size 与 data 一致；`GetZeroTimeStamp` 的 host time 落在未来。共 **59 项**。

### 第九轮：164% 是误报 + 找到真正的自引用死循环（2026-12-04 10:40）

#### 先纠正测量错误

上一轮报出的 136% / 164% 是**假警**。`sample` 抓到的 coreaudiod 全部线程都停在
`mach_msg_trap` / `__workq_kernreturn`（空闲），驱动属性日志在 `#512` 之后停了 4.4 秒没有任何调用。

原因：macOS `ps` 的 `%cpu` 按 man page 定义是
**"a decaying average over up to a minute of previous real time"**。
coreaudiod 每次重启都要装载十几个 HAL 插件，头 2 秒天然能到 150%+，于是**刚重启就测必然误报**。

改为：**只测「驱动自己的宿主进程」（`Core Audio Driver (MacHeadAudio.driver)`）**，
用 `ps -o time=`（累计 CPU 秒）在 1.5 秒窗口内取增量占比。coreaudiod 装载其它插件的开销不再计入。
健康值 <20%，≥80% 判定空转。

同时把看门狗从「设备探测之后」前移到「restart_audio 之后」——异常窗口就在驱动刚装载的那几秒，
等 6 秒探测完再测，热点早凉了（这就是上一轮 sample 抓到空闲线程的原因）。

#### 真正的问题：设备把自己列为"关联设备"

```c
case kAudioDevicePropertyRelatedDevices:
    { AudioObjectID v = kObjectID_Device; RETURN_DATA(&v, sizeof(v)); }   // ← 返回了自己
```

`kAudioDevicePropertyRelatedDevices` 的语义是"与本设备相关的**其它**设备"，规范禁止包含自身。
宿主在构建设备关系图、做时钟归组时会沿这张图遍历，遇到自环就进入死循环：

- 循环里**不再调用驱动的任何属性** → 属性日志戛然而止（与实测的 #512 后静默完全吻合）
- CPU 被打满，但 `sample` 看起来像是宿主内部在转
- 设备**始终发布不出来**（本轮实测 `设备=no`）

修法：**直接不实现该属性**（Apple 的 NullAudio 示例也不实现），宿主不会来问。
冒烟测试补断言「不发布 RelatedDevices」，防回归。

### 分支处置

| 结果 | 处置 |
|---|---|
| **PASS** | 进入 P1，方案成立 |
| **FAIL（签名被拒）** | 改用 `Apple Development` 证书签名重试一次；仍失败则必须申请 Developer ID（付费账号，约 1–2 天审批），否则此路不通 |

---

## 4. 主要风险

| # | 风险 | 影响 | 对策 |
|---|---|---|---|
| R1 | ad-hoc 签名被 `coreaudiod` 拒绝 | 方案无法落地 | G0 立即暴露；备选 Developer ID 签名 |
| R2 | 虚拟设备与 DELL 时钟漂移（ppm 级） | 爆音、逐渐延迟 | P3 自适应重采样 + 水位反馈 |
| R3 | 转发引擎崩溃 → 系统静音 | 用户以为电脑坏了 | P4 watchdog：引擎失联自动切回物理输出 |
| R4 | 与 eqMac 驱动冲突 | 两个虚拟设备抢默认输出 | 启动时检测 `eqMac.driver`，提示二选一 |
| R5 | 系统升级（macOS 28+）兼容 | 驱动失效 | 驱动独立安装位，可单独升级；保留音量代理兜底 |
| R6 | 实时线程内加锁/分配内存 | 爆音、优先级反转 | 驱动 IO 回调内只用原子操作，不 malloc、不加锁 |

---

## 5. 与现有「音量代理」的关系

现阶段已实现的**音量代理**（DDC 不可控时把默认输出切到内置扬声器）保留为**兜底方案**：

- 虚拟驱动可用 → 优先用虚拟驱动，声音仍从 DELL 出，体验与 eqMac 一致
- 虚拟驱动不可用（未安装 / 加载失败） → 回落到音量代理
- 用户可显式选择：`虚拟驱动` / `切换内置扬声器` / `不处理`

---

## 6. 当前已交付文件

| 文件 | 作用 |
|---|---|
| `driver/MacHeadAudioDriver.c` | HAL 驱动实现（设备枚举、音量/静音属性、IO 软件增益） |
| `driver/Info.plist` | CFPlugIn 声明（工厂 UUID、AudioServerPlugIn 类型） |
| `driver/build-driver.sh` | 构建 Universal bundle + ad-hoc 签名 |
| `driver/driver-smoke.c` | 进程内冒烟测试（60 项，不需要 sudo） |
| `driver/MacHeadSharedMemory.h` | P1 共享内存契约 + SPSC 读写内联 |
| `driver/ring-reader.c` | 从环读音频 + 统计 + 存 WAV |
| `driver/tone-source.c` | AUHAL 定向播放测试音（不改默认输出） |
| `driver/ring-feeder.c` | 模拟写端（调试用） |
| `driver/ring-selftest.c` | 环逻辑自测（30 项） |
| `driver/ring-test.sh` | P1 一键关卡 |
| `driver/gate-test.sh` | G0 关卡：安装 → 重启音频服务 → 检测 → 报告 |
| `driver/device-probe.c` | HAL 设备探针（直接查设备列表，替代 `system_profiler`） |
| `build/MacHeadAudio.driver` | 构建产物 |

冒烟测试结果：**60/60 通过**（工厂双约定、设备枚举、名称、传输类型、音量读写、静音、流格式、
IO 增益、静音归零、控制对象 vlme/mute、ControlList 尺寸一致性、零时间戳单调性、不复发布
RelatedDevices）。环逻辑自测 **30/30**。

---

## 7. P1 实施：RingBuffer 转发层（2026-12-04 11:00）

### 目标收敛

用户明确：**P1 只做转发，不断音质、不做时钟补偿、不碰音量以外的逻辑**。
验收标准：用户态能持续从驱动读到音频数据，连续、无溢出、无欠帧。

### 共享内存载体：文件映射，不是 POSIX shm

第一版按常规写了 `shm_open` + `ftruncate`，实测直接踩坑：

```
shm_open("/MacHeadAudioRing", O_CREAT|O_RDWR, 0666) → fd 正常
ftruncate(fd, 262336)                              → -1, EINVAL
fstat                                              → size = 0
mmap                                               → MAP_FAILED, EINVAL
```

macOS 的 POSIX 共享内存对象**不支持定长**（Linux 可以），于是对象永远是 0 字节。
改用 `/tmp/com.machead.audio.ring` + `ftruncate` + `MAP_SHARED`：跨进程一致，
256 KB 的环常驻页缓存，对磁盘零压力。驱动以 root 创建并显式 `fchmod 0666`，
普通用户态工具才能读写。

### 布局（driver/MacHeadSharedMemory.h）

```
[Header 64B][Writer 64B][Reader 64B][data: 32768 帧 × 2ch × Float32 = 256KB]
```

三个区各自 64 字节对齐，读写指针不共 cache line。标准 SPSC 无锁环：
驱动只写 `writeFrame`，用户态只写 `readFrame`，靠 acquire/release 语义同步。

| 字段 | 归属 | 用途 |
|---|---|---|
| `sessionId` | 驱动 | 每次宿主加载换一个；reader 发现变化就重对齐指针 |
| `writeFrame` / `readFrame` | 各自独占 | 单调递增的累计帧号，永不回绕到 0（用位与取模） |
| `overrunFrames` | 驱动 | 环满被丢弃的帧数 |
| `ioCallbackCount` | 驱动 | `ProcessOutput` 被调用次数 —— **P1 的核心证据** |
| `maxIOBufferFrames` / `emptyCallbacks` | 驱动 | 诊断宿主用多大缓冲、有没有空 buffer |
| `volumeBits` / `muted` | 驱动 | 音量镜像（Float32 位模式），转发引擎据此做增益 |

### 踩坑：溢出不能推进 writeFrame

初版在环满时"丢弃本批但推进 `writeFrame` 保证时间线连续"。这是个**死锁式错误**：
`writeFrame - readFrame` 会永久大于容量，之后每次判断都是"满"，环再也写不进去。
改为 drop-new：满就只累加 `overrunFrames`，指针不动，让读端看到积压后自己追。
`ring-selftest` 里专门有一条断言盯死这个行为。

### 新增文件

| 文件 | 作用 |
|---|---|
| `driver/MacHeadSharedMemory.h` | 共享内存契约 + SPSC 读写内联函数（驱动/工具共用） |
| `driver/ring-reader.c` | 从环读音频，统计速率/溢出/欠载，可存 32-bit float WAV |
| `driver/tone-source.c` | AUHAL **定向**播放测试音到虚拟设备，**不改系统默认输出** |
| `driver/ring-feeder.c` | 模拟写端（不装驱动也能端到端验证 reader 自身） |
| `driver/ring-selftest.c` | 环逻辑自测：跨界读写、满丢弃、恢复、部分读（30 项） |
| `driver/ring-test.sh` | 一键：装驱动 → 播测试音 → 读环 → 判定 → 诊断 |

### 自验结果（不需要 sudo）

- `ring-selftest`：**30/30** —— 跨界两段拷贝、满时 drop-new、丢弃后可恢复、部分读全对
- 端到端（ring-feeder → ring-reader）：速率 **48000/s 精确**、`overrun=0`、WAV 内容
  峰值 0.200、左声道 440 Hz、双声道一致
- `afinfo` 能正常解析产物：`2 ch, 48000 Hz, Float32, interleaved`

### 自验中修掉的三个工具 bug

| 现象 | 根因 | 修法 |
|---|---|---|
| 只读到 40000 帧/秒，判定"链路不稳" | `usleep(10ms)` 实际约 12ms，固定块大小让消费落后 | 按经过时间算应读帧数，一次补齐 |
| `underrun` 累加到上亿 | 环空时既没 sleep 又重置时间轴，纯忙等 | 环空才 sleep，保留欠账等数据到达后一次追回 |
| WAV 系统完全打不开 | `"wb"` 模式下 `fread` 回填头部必然失败，size 全 0 | 用参数重建头部覆盖写入 |

### 撤回的改动：IOThreadOSWorkgroup

尝试补 `kAudioDevicePropertyIOThreadOSWorkgroup`（Apple 示例称其为必需），
写完后冒烟测试段错误。单独验证：

```c
os_workgroup_create_with_workgroup("test.wg", NULL);   // → SIGSEGV (exit 139)
```

Apple 旧示例的"传 NULL 表示继承当前线程"在当前 macOS 上会直接崩，不是返回 NULL。
已全部撤回，冒烟恢复 60/60。若真机出现「HAL 不启动 IO」，再改用
`os_workgroup_create_with_port` 或从宿主取 workgroup。

### 仍需真机验证

本地无法确认的只有一件事：**HAL 是否真的会调用 `ProcessOutput`**。
判断信号 `ioCallbackCount > 0`。若为 0，说明宿主没有为该设备启动 IO 线程。

---

## 8. P1 真机验收（2026-12-04 11:05）

### 关键结论：转发通路是通的，HAL 确实在调 ProcessOutput

第一次真机跑 `ring-test.sh`，最终判定是 `⚠️ 只收到 64.1%`，但拆开看每个数字都闭环：

| 观测 | 数值 | 说明 |
|---|---|---|
| IO 回调次数 | 962 | HAL 真的在往虚拟设备渲染 |
| 峰值缓冲 | 192 帧 | 192 × 250 次/s = 48000/s，与采样率吻合 |
| 驱动写入帧 | 962 × 192 = 184704 | 与读者读出的帧数**完全相等** |
| 驱动侧溢出 | 0 帧 | 环没满过，一帧没丢 |
| WAV 内容 | 左 440Hz / 右 660Hz、峰值 0.250 | 声道没串、音高正确 |

即：**从驱动到用户态零丢帧**。64.1% 是统计口径错误，不是链路问题。

### 错在哪：分母用错了

原实现用「墙钟 × 采样率」当期望帧数。但音源（AUHAL）从启动到 HAL 真正开始拉数据有
2~4 秒预热（设备枚举 + `AudioUnitInitialize` + 首缓冲预滚），这段空转被算成「应该收到却没收到」：

```
运行时长 6.00s → expected = 288007
实际有声 3.85s → totalRead = 184704
184704 / 288007 = 64.1%   ← 假失败
```

正确分母是**驱动实际从 HAL 收到的帧数**：`(writeFrame - base) + (overrunFrames - base)`。

### 三处修正

| 问题 | 根因 | 修法 |
|---|---|---|
| 达成率虚低到 64% | 分母含音源启动前的空转 | `ring-reader` 加 `--wait-io`：先等 `ioCallbackCount` 变化，再取基线开始计时；达成率 = 读出帧 / 驱动收到帧 |
| 判定门槛与音量耦合 | 驱动写入环的是**已乘音量**的样本；实测设备音量 0.110 时峰值只有 0.0274，固定阈值 0.05 会误判成静音 | 内容校验改成与音量无关：非静音（>0.002）+ 每声道主频必须是另一频率的 4 倍以上 |
| 脚本报 `RING_RC?: unbound variable` | macOS 自带 **bash 3.2** 按字节切变量名，`$RING_RC` 后紧跟全角 `）` 时把 `）` 首字节吃进变量名 | 改用 `${RING_RC}`；全仓脚本规则：**变量后紧跟中文标点一律加花括号** |

顺带把 `ring-test.sh` 的判定改成双闸门（读取统计 + WAV 内容），并新增 4.5 节自动做
Goertzel 频谱校验，不再需要人工听。

### 修完的复跑结果（真机，无需 sudo 重跑读数）

```
驱动收到   : 288000 帧 = 6.00 秒（1500 次回调，平均缓冲 192 帧）
我们读出   : 287808 帧 = 6.00 秒（实测速率 47958/s，标称 48000/s）
交付率     : 99.9%
溢出/欠帧  : 0 / 192 帧（192 = 退出时留在环里的一个缓冲，属正常）
判定       : ✅ 转发链路通
```

WAV 内容：左 440Hz（0.01368）/ 右 660Hz（0.01370），交叉频率仅 0.00003 —— 分离度 456:1。

### 遗留观察（不影响 P1 结论）

音源启动阶段有约 2 秒的「AU 已在渲染、但 HAL 尚未回调本设备」的预热期
（`tone-source` 报渲染 8.94 秒，驱动侧只收到约 6.8 秒）。稳态速率精确等于 48000/s，
说明不是丢帧，而是 AUHAL 首缓冲预滚。P2 接上 DELL 输出后若表现为「起始延迟」，
再考虑在转发引擎里做预填充。

---

## 9. P2 实施：转发器（2026-12-04 11:50）

### 目标收敛

P2 只做一件事：把环里的音频推到真实设备（DELL P2415Q）的 IO 缓冲，让声音真的出来。
不做：时钟漂移补偿、重采样、多设备路由、App 内嵌。

### 两个设计决定

**决定一：消费节奏由目标设备驱动，不用墙钟。**

转发器的渲染回调（挂在 DELL 的 AUHAL 输出单元上）每次要 N 帧，就从环里取 N 帧：

```
DELL 说"给我 192 帧" → mh_read(shm, 192) → 有就拿走，不够补静音并记 underrun
```

这样环的读端被 DELL 的时钟牵着走，**两个时钟域不会各自漂移**：
虚拟设备写多少、DELL 要多少，差额直接体现在环的水位上，而不是累积成延迟。
墙钟节流（`ring-reader` 的做法）只适合测量，不适合真实输出。

**决定二：绝不再乘音量。**

驱动写进环的样本**已经乘过** volume/mute。转发器再乘一次就是双重衰减——
音量 0.5 时实际只出 0.25，而且用户会觉得"音量条不线性"。这条写在两处注释里防止后人踩。

### 为什么测 P2 不切系统默认输出

真正的产品形态是"把虚拟设备设为默认输出，所有 App 的声音都走这条路"。但那一刀切下去，
一旦转发器没起来就是**全系统静音**，风险远大于收益。

所以 P2 关卡用另一条路验证同一件事：`tone-source` 仍然**定向**把测试音送进虚拟设备，
转发器再把环里的数据推给 DELL。测的是「环 → DELL」这段新链路，系统声音设置全程不动。
切默认输出留到 P3，且必须先把转发器交给 launchd 托管。

### 关键指标：音频峰值

只统计"转发了多少帧"无法区分**真音频**和**一路静音**（欠载时补的都是 0）。
所以转发器在搬运时顺带扫一遍峰值：

- `peak = 0.000` → 设备在跑、但环里没货（欠载或音源没起来）
- `peak ≈ 音源幅度 × 设备音量` → 音频真的穿过了这条路径

这是"能不能出声"之前最强的一条自动化证据。剩下的只有喇叭响不响，只能人耳。

### 顺序细节：先起音源，再挂转发器

转发器先起会对着空环补静音，预热期（音源启动要 2~4 秒）的欠载会全部计入分母，
判定必然虚高。所以脚本先播 3 秒，让环进入"有数据"的稳态，再挂转发器。

### 新增文件

| 文件 | 作用 |
|---|---|
| `driver/machead-forward.c` | 转发器：环 → AUHAL → 目标设备；`--ring-only` 可完全离线自测；`--list` 列设备 |
| `driver/forward-test.sh` | P2 关卡：装驱动 → 起音源 → 起转发器 → 判定（回调数/帧数/峰值/欠载率） |

转发器自带三种模式：

```
./build/machead-forward --list                          # 看有哪些输出设备
./build/machead-forward --device "P2415Q"               # 真转发，Ctrl-C 结束
./build/machead-forward --ring-only --seconds 4         # 不碰音频设备，只测读环
```

### 自验结果（不需要 sudo、不碰音频设备）

`--ring-only` + `ring-feeder` 端到端：

```
t= 1.0s  pulled=48057  rate=47999/s  avail=277  under=334  peak=0.200
t= 2.0s  pulled=96063  rate=48000/s  avail=271  under=334  peak=0.200
```

速率精确 48000/s；`peak=0.200` 与 feeder 的幅度完全一致，证明峰值指标可信；
`under=334` 只出现在启动瞬间，之后不再增长。

### 仍未验证（必须真机）

1. DELL 是否接受 AUHAL 绑定并真的跑起来（`READY` 行 + 回调数 > 0）
2. 若 DELL 是 44.1k，AUHAL 的自动采样率转换是否干净
3. **人耳**：DELL 到底响不响

命令：`sudo ./driver/forward-test.sh`

---

## 10. P2 首次真机跑：脚本崩了，顺带补上「失败也不会留下烂摊子」（2026-12-04 12:00）

### 现场

```
======== 2. 启动测试音（定向到虚拟设备）========
./driver/forward-test.sh: line 164: DEVICE_HINT?: unbound variable
```

脚本在第 164 行（启动转发器之前）就退出了，**转发器一次都没跑起来**，P2 仍未验证。

### 根因：bash 3.2 按字节切变量名

`echo "======== 3. 启动转发器（→ $DEVICE_HINT）========"` 里，`$DEVICE_HINT` 后面紧跟全角
`）`。macOS 自带的是 bash 3.2，它把 `）` 的首字节（0xEF）当成变量名的一部分，于是要找的变量
叫 `DEVICE_HINT\xef`，`set -u` 下直接报 `DEVICE_HINT?: unbound variable`。

这是**同一类错误的第二次**（上次是 `ring-test.sh` 的 `RING_RC`，报 `RING_RC?: unbound variable`）。
所以这次不只是修，而是加了硬闸门：`build-driver.sh` 里新增「脚本变量引用检查」，用 perl 扫
`driver/*.sh`，凡是 `$VAR` 后面紧跟非 ASCII 字节就直接让构建失败。

### 比崩溃更糟的是崩溃之后

脚本退出时驱动已经装好了，**没有任何代码负责卸载**。结果是：

| 现象 | 值 | 说明 |
|---|---|---|
| `startIO/stopIO` | 1 / 1 | IO 起过也停过 |
| `ioCallbackCount` | 10035 | ≈ 40 秒的 IO（10035 × 192 帧 / 48000） |
| `overrunFrames` | 1894080 | 环满丢弃 ≈ 39.5 秒 |
| `writeFrame` | 32640 | 环满后冻结（drop-new 生效，行为正确） |

即：脚本死掉、音源被 trap 杀掉之后，**HAL 宿主又对着这个设备空转了约 40 秒**，一直往一个
满了的环里塞静音，最后才 StopIO。用户看到的「CPU 100%」大概率就发生在这段时间里
（宿主在拆一个已经死掉的客户端）。这条是推断，不是实测——见下面「无法自证的部分」。

### 三个加固

| 改动 | 位置 | 作用 |
|---|---|---|
| 失败自动卸载 | `forward-test.sh` / `ring-test.sh` 的 EXIT trap 读 `$?` | 任何非 0 退出（含 Ctrl-C）都会 `rm -rf` 驱动并重启 coreaudiod；`--keep` 可保留 |
| 优雅停客户端 | `stop_tool()` | 先 SIGTERM（两个工具都注册了 handler，会走 `AudioUnitUninitialize` → StopIO），8×0.25s 不退才 SIGKILL。避免再出现「客户端被硬杀 + 宿主空转」 |
| CPU 看门狗 | 转发期间每秒采样宿主 CPU | 超过 80% 立刻中止 → `sample` 抓栈 → 自动卸载。判定与 gate-test 同一口径 |

### 新增：CPU 归因三件套

`ps` 的 `%cpu` 是「过去一分钟衰减平均值」，已经骗过我们两次（136% / 164% 假高值）；而
coreaudiod 和 HAL 宿主都是 **root 进程**，普通用户读不到它们的 rusage。所以自建：

| 工具 | 作用 |
|---|---|
| `build/pid-cpu <pid> [秒]` | 单进程 CPU（`proc_pid_rusage` 累计时间增量），`--monitor` 供看门狗消费 |
| `build/proc-cpu [秒] [N]` | 全进程 CPU 排序（`libproc`），能在 root 下看见音频宿主 |
| `build/sys-cpu [秒]` | 整机 user/sys/idle 占比（`host_statistics`） |

配套模式：`sudo ./driver/forward-test.sh --cpu` —— 只读归因，不装不卸不改任何设置，5 秒出结果。

### 无法自证的部分（必须说清）

1. 我这边 `log show`、`ps`、`top` 全被沙箱拦掉（`operation not permitted`），读不到 root 进程
   的 CPU，**所以「100% 是哪个进程」我没有实测数据**。
2. 能确定的只有：`ioCallbackCount` 已冻结（驱动当前没有在拉 IO）、我们这个进程树里没有残留的
   `tone-source` / `machead-forward` / `ring-reader`。
3. 结论要等用户在真机跑 `--cpu` 才能落定。

---

## 11. P2 真机通过（2026-12-04 12:20）

### 结果

```
目标设备 : DELL P2415Q（ID 59）    设备采样率 48000 Hz
回调 760 次 × 512 帧 = 389120 帧 = 8.11 秒音频
实测 47907/s（标称 48000/s）   欠载 0 帧   峰值 0.2500
判定: ✅ 转发正常
```

| 指标 | 值 | 说明 |
|---|---|---|
| 回调次数 | 760 | DELL 的 AUHAL 真的在拉数据 |
| 峰值缓冲 | 512 帧 | AUHAL 在 DELL 上选了 512（虚拟设备侧是 192，两边不必相同） |
| 转发帧数 | 389120 | = 760 × 512，账对得上 |
| 欠载 | **0** | 一次都没出现"环里没数据"，稳态供得上 |
| 音频峰值 | **0.2500** | 等于音源幅度，说明环里的样本被原样搬到了 DELL 的 IO 缓冲 |

同轮 `--cpu`：整机 idle **92.5%**，进程表最高 0.3%（UURemoteServer/WindowServer），
MacHead 宿主当时未加载。→ 上一轮那次 100% 是"脚本崩溃 + 驱动残留 + 宿主空转"的瞬时现象，
不可复现，现在有看门狗兜底。

### 新增观察：稳态环水位 = 262ms 延迟

`avail` 在 12352 ~ 12736 之间震荡（不单调增长），均值约 12.5k 帧：
**转发链路固定引入约 262ms 延迟**（12.5k / 48000）。来源是转发器启动时环里已积了 3 秒音源
（脚本刻意先播 3 秒），启动后生产/消费速率相等，水位就停在初始值不再回落。

对"调音量"这个目标无影响；但如果 P4 要拿它放视频/会议，需要压到 50ms 量级
（做法：启动时把 readFrame 直接拉到 writeFrame - 2400，或在 App 内做首帧对齐）。

### 时钟漂移：暂未观察到，但样本不足

虚拟设备按我们自己的锚时钟走，DELL 按它自己的晶振走，两者不同源。8 秒内 `avail` 只是震荡
（±250 帧），没有单调累积，说明这一轮没测到漂移。但 8 秒太短——若真有 0.2% 偏差，
约 3~4 分钟就会把 683ms 的环撑满开始丢帧。**P3 之前应先跑一次 60 秒长跑**看 `overrun` 是否仍为 0。

### 60 秒长跑（2026-12-04 12:25）—— 漂移结论：不需要补偿

```
62.10 秒 / 5820 次回调 × 512 = 2979840 帧（62.08 秒音频）
实测 47987/s（99.97%）  欠载 0 帧  峰值 0.2500  判定 ✅
```

`avail` 全程在 **6336 ~ 6976** 之间震荡，60 个采样点前 30 均值 6622、后 30 均值 6694，
**净累积只有 73 帧**。

对照：若两个设备真有 0.2% 时钟偏差，60 秒应累积 `48000 × 0.002 × 60 = 5760` 帧。
实测只有理论值的 1.3%，换算成漂移率约 **1.2 帧/秒（0.0025%）**，且远小于采样噪声。

按此速率，环的剩余空间（`32768 - 6976 = 25792` 帧）要 **约 6 小时**才会撑满。
结论：

- **P3 不需要做重采样/漂移补偿**，风险窗口在 6 小时以外
- 但作为常驻守护进程（跑几天）仍需一条兜底：`avail > 容量 80%` 时主动跳过 2400 帧（50ms）
  做一次复位，代价是一次极小的时间跳变，换来永不丢帧
- 稳态延迟由 262ms 降到 **138ms**（`6592 / 48000`）—— 水位继承自转发器启动那一刻的环内积压，
  脚本给的预热时长不同，水位就不同。要固定延迟，启动时显式对齐读指针即可

顺手修掉一个文案 bug：成功提示里写死「刚才那 6 秒」，跑 60 秒时也是说 6 秒，已改成 `${SECONDS_RUN}`。

## 12. P1-9 / P1-10：静音读值语义（2026-12-05）

**症状**：音量滑块偶尔自己跳、有时跳到最大，甚至「声音突然变小 / 没了」。

**P1-7 溯源结论**（v4 诊断）：`SetPropertyData` 的 `inClientProcessID` 确实透传真实 pid，
真机抓到 `ControlCenter.app`(1299) 与 `MacHead.app` 两个写入者，`coreaudiod(host)` 只在启动写 2 次。
20 秒被动采样写入数不动 → 不是驱动自振，是两个 UI 各写各的。

**P1-8 幂等**：每次 `SetPropertyData`（哪怕值一模一样）都会 `ShmPublishVolume + PropertiesChanged`，
HAL 收到广播即 Reconcile、必要时再写回一次。改为 `|Δ|<=1e-6` 视为回声：只记台账，不发布不广播。

**P1-9 静音读值探针**（v5，`sizeof` 864→920，`magic@360` 不变）：发现一处不对称 ——
静音时 `VolumeScalar` 返回 0 而 `VolumeDecibels` 返回真实值。真机结论是风险已落地：

| 证据 | 数值 |
|---|---|
| 0 值写入全部落在静音态 | 5 / 5 |
| 最近一次写 0 的进程 | `pid=1299`（ControlCenter.app），当时处于静音 |
| 「读到 0 再原样写回」的后果 | Decibels 从 -6.02 → **-96.00**，即 `gState.volume` 被烧成 0 |

**P1-10 修复**：静音不再体现在标量值上，只由 `Mute` 属性表达（对齐原生设备 ——
静音时音量条保持原位）。IO 增益仍按静音归零，改的只是「对外报告的值」。

同时收紧幂等：静音下**只有值真的变了**才算用户调音量。否则改语义后 HAL 一次回读
（读到保留值 → 写回）就能把静音顶开，等于把「读 0 烧音量」换成「读真值解静音」。

**回归监控**（探针保留）：`zeroWritesWhileMuted` / `zeroWritesAfterMutedRead` 改完后
应为 0。再涨只有两种解释 —— 用户把滑块拖到了底，或未更新的旧客户端拿着缓存的 0 在写。

自验：`driver-smoke` **138 项**（新增「静音时标量读回保留音量」「dB 与标量一致」
「同值写回不解除静音」「改不同值解除静音」），`ring-selftest` 43/43。

**P1-11 收尾**：P1-10 上线后真机 A 段全绿（静音读回 0.5000、回读不顶开静音），但 B 段拖滑块时
ControlCenter 仍写了 1 次 0。查证 `zeroWritesAfterMutedRead = 0` → **不是回写**，而是它拖到边缘时
「先写 0 再写目标值」（防爆音），随后写回 0.5260。它只是路过 0，但路过一次就把 `gState.volume` 砸平。

处理：静音态收到的 0 值写入一律吸收（不改音量、不解除静音、只记账）。
依据是静音下「把滑块拖到 0」的意图等价于静音本身，没有额外信息量；而拖动中间值都 > 0，
会先解除静音再逐步设值，所以正常调音量不受影响。

`iodiag-read` 的判读也随之分层：`读后写0` 非 0 才是硬故障（真回写），
`静音态写0` 非 0 但 `读后写0` 为 0 只说明有技术性归零，已吸收、无影响。

自验：`driver-smoke` **139 项**（新增「静音态写 0 被吸收、真实音量没被烧掉」）。
`mh-verify-p21.sh` 三层断言在旧驱动上实测能准确报出第 3 层失败（解除静音后音量 0.0000，
即用户最初报的「声音突然没了」），证明断言有效。

> 验证场景约定：DELL P2415Q 无麦克风，通话类场景对本问题无信息量，
> 后续验证一律只用音频播放/切歌/拖滑块/切输出设备。
