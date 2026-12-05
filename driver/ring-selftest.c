/*
 * ring-selftest.c
 * 共享内存环的纯逻辑自测：不需要驱动、不需要 sudo，直接 malloc 一块同样大小的内存跑读写。
 *
 * 覆盖：基本读写、跨边界回绕、满时丢弃新数据、丢弃后可恢复、部分读。
 * 这几条如果挂了，真机测试一定白跑，所以放在构建里强制跑。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "MacHeadSharedMemory.h"

static int gPass = 0, gFail = 0;

#define CHECK(cond, fmt, ...)                                        \
    do {                                                             \
        if (cond) { gPass++; }                                       \
        else { gFail++; printf("  ❌ " fmt "\n", ##__VA_ARGS__); }   \
    } while (0)

static MacHeadSharedMemory* NewShm(void)
{
    MacHeadSharedMemory* shm = (MacHeadSharedMemory*)calloc(1, kMacHeadShmPayloadSize);
    shm->header.magic = kMacHeadShmMagic;
    shm->header.version = kMacHeadShmVersion;
    shm->header.sampleRate = 48000;
    shm->header.channels = kMacHeadChannels;
    shm->header.bytesPerFrame = kMacHeadBytesPerFrame;
    shm->header.capacityFrames = kMacHeadRingFrames;
    return shm;
}

// 生成可校验的模式：值 = (绝对帧号 * 2 + 声道) 的低 16 位
static void FillPattern(float* buf, uint32_t frames, uint64_t startFrame)
{
    for (uint32_t i = 0; i < frames; i++)
    {
        buf[i * 2 + 0] = (float)(((startFrame + i) * 2 + 0) & 0xFFFF);
        buf[i * 2 + 1] = (float)(((startFrame + i) * 2 + 1) & 0xFFFF);
    }
}

static int VerifyPattern(const float* buf, uint32_t frames, uint64_t startFrame)
{
    for (uint32_t i = 0; i < frames; i++)
    {
        float l = (float)(((startFrame + i) * 2 + 0) & 0xFFFF);
        float r = (float)(((startFrame + i) * 2 + 1) & 0xFFFF);
        if (buf[i * 2 + 0] != l || buf[i * 2 + 1] != r) return 0;
    }
    return 1;
}

int main(void)
{
    printf("=== 共享内存环逻辑自测 ===\n");
    printf("容量 %u 帧，payload %zu 字节\n", kMacHeadRingFrames, kMacHeadShmPayloadSize);

    MacHeadSharedMemory* shm = NewShm();
    float* buf = (float*)malloc((size_t)2 * kMacHeadRingFrames * sizeof(float));

    // ---- 1. 初始为空 ----
    CHECK(shm->writer.writeFrame == 0 && shm->reader.readFrame == 0, "初始指针不为 0");
    CHECK(mh_available(shm) == 0, "初始可用不为 0");
    CHECK(mh_free(shm) == kMacHeadRingFrames, "初始空闲不等于容量");

    // ---- 2. 基本写读 ----
    FillPattern(buf, 512, 0);
    uint32_t wrote = mh_write(shm, buf, 512);
    CHECK(wrote == 512, "写 512 只写进 %u", wrote);
    CHECK(shm->writer.writeFrame == 512, "writeFrame 应为 512，实际 %llu",
          (unsigned long long)shm->writer.writeFrame);
    CHECK(mh_available(shm) == 512, "可用应为 512");

    memset(buf, 0, sizeof(float) * 2 * 512);
    uint32_t got = mh_read(shm, buf, 512);
    CHECK(got == 512, "读 512 只读到 %u", got);
    CHECK(VerifyPattern(buf, 512, 0), "读回的数据与写入不一致");
    CHECK(shm->reader.readFrame == 512, "readFrame 应为 512");
    CHECK(mh_available(shm) == 0, "读完后可用应为 0");

    // ---- 3. 跨边界回绕 ----
    // 让写入起点落在「边界前 300 帧」附近，然后分两批写满整个环：
    // 第二批必然跨越 32768 边界 → 同时验证写的两段拷贝和读的两段拷贝。
    {
        uint64_t avail = mh_available(shm);
        if (avail > 0) mh_read(shm, buf, (uint32_t)avail);
        CHECK(mh_available(shm) == 0, "回绕前清空失败");

        uint64_t w0 = shm->writer.writeFrame;
        uint32_t base = (uint32_t)(w0 & (kMacHeadRingFrames - 1));
        uint32_t toBoundary = (uint32_t)kMacHeadRingFrames - base;
        uint32_t pre = toBoundary - 300;     // 第一批：写到边界前 300 帧

        FillPattern(buf, pre, w0);
        CHECK(mh_write(shm, buf, pre) == pre, "回绕前第一批写失败");
        CHECK((shm->writer.writeFrame & (kMacHeadRingFrames - 1)) ==
              (uint64_t)kMacHeadRingFrames - 300,
              "第一批后指针位置不对：base=%llu，期望 %u",
              (unsigned long long)(shm->writer.writeFrame & (kMacHeadRingFrames - 1)),
              kMacHeadRingFrames - 300);

        // 第二批 300 帧：起点 base=32668，必然跨界
        uint32_t n = 300;
        uint64_t w1 = shm->writer.writeFrame;
        FillPattern(buf, n, w1);
        CHECK(mh_write(shm, buf, n) == n, "跨边界那批写失败");
        CHECK(mh_available(shm) == pre + n, "环内应有 %u 帧，实际 %llu",
              pre + n, (unsigned long long)mh_available(shm));

        // 一次读出全部：起点 base 也接近末尾，读同样会跨越边界
        uint32_t total = pre + n;
        float* out = (float*)malloc((size_t)total * 2 * sizeof(float));
        memset(out, 0, (size_t)total * 2 * sizeof(float));
        uint32_t r2 = mh_read(shm, out, total);
        CHECK(r2 == total, "跨边界读 %u 帧只读到 %u", total, r2);
        CHECK(VerifyPattern(out, total, w0), "跨边界数据错位（回绕两段拷贝有 bug）");
        free(out);
        CHECK(mh_available(shm) == 0, "跨界读完后环应为空");
    }

    // ---- 4. 满时丢弃新数据，writeFrame 不得推进 ----
    {
        uint64_t avail = mh_available(shm);
        if (avail > 0) mh_read(shm, buf, (uint32_t)avail);
        CHECK(mh_available(shm) == 0, "清空后可用应为 0");

        uint64_t overrunBefore = shm->writer.overrunFrames;
        uint64_t wBefore = shm->writer.writeFrame;

        // 填满整个环
        uint32_t half = kMacHeadRingFrames / 2;
        FillPattern(buf, half, wBefore);
        CHECK(mh_write(shm, buf, half) == half, "填满前半失败");
        CHECK(mh_write(shm, buf, half) == half, "填满后半失败");
        CHECK(mh_available(shm) == kMacHeadRingFrames, "环应已满");

        // 再写必须被拒，且 writeFrame 不动
        uint32_t rejected = mh_write(shm, buf, 512);
        CHECK(rejected == 0, "环满时居然写进了 %u 帧", rejected);
        CHECK(shm->writer.overrunFrames == overrunBefore + 512,
              "overrun 应 +512，实际 +%llu",
              (unsigned long long)(shm->writer.overrunFrames - overrunBefore));
        CHECK(shm->writer.writeFrame == wBefore + kMacHeadRingFrames,
              "环满时 writeFrame 不该推进（这是会导致永久卡死的 bug）");

        // ---- 5. 丢弃后仍能恢复 ----
        uint32_t drained = mh_read(shm, buf, 1024);
        CHECK(drained == 1024, "清出 1024 帧失败");
        FillPattern(buf, 512, 999999);
        CHECK(mh_write(shm, buf, 512) == 512, "腾出空间后仍写不进（环被卡死）");
    }

    // ---- 6. 部分读 ----
    {
        uint64_t avail = mh_available(shm);
        if (avail > 0) mh_read(shm, buf, (uint32_t)avail);
        FillPattern(buf, 100, 777777);
        mh_write(shm, buf, 100);

        float* out = (float*)malloc((size_t)200 * 2 * sizeof(float));
        memset(out, 0, (size_t)200 * 2 * sizeof(float));
        uint32_t r = mh_read(shm, out, 200);
        CHECK(r == 100, "只有 100 帧时请求 200，应返回 100，实际 %u", r);
        CHECK(VerifyPattern(out, 100, 777777), "部分读数据不一致");
        free(out);
    }

    // ---- 7. 空读 ----
    {
        uint32_t r = mh_read(shm, buf, 128);
        CHECK(r == 0, "空环读取应返回 0，实际 %u", r);
    }

    // ---- 8. 跳帧 mh_skip（积压治理用）----
    {
        // 先清空，再灌 1000 帧，跳过 600 帧，应剩 400 帧可读
        uint64_t left = mh_available(shm);
        if (left > 0) mh_read(shm, buf, (uint32_t)left);

        FillPattern(buf, 1000, 888888);
        CHECK(mh_write(shm, buf, 1000) == 1000, "跳帧用例：写入 1000 帧失败");

        uint64_t skipped = mh_skip(shm, 600);
        CHECK(skipped == 600, "mh_skip 应跳 600 帧，实际 %llu", (unsigned long long)skipped);
        CHECK(mh_available(shm) == 400, "跳帧后应剩 400 帧，实际 %llu",
              (unsigned long long)mh_available(shm));

        // 跳过头要夹住，不能把读指针推到写指针之外（否则 avail 变负数语义）
        uint64_t over = mh_skip(shm, 100000);
        CHECK(over == 400, "超额跳帧应被夹到剩余 400，实际 %llu", (unsigned long long)over);
        CHECK(mh_available(shm) == 0, "夹住后环应为空");

        // 跳过 0 帧不应改变任何状态
        CHECK(mh_skip(shm, 0) == 0, "skip 0 应返回 0");
        CHECK(mh_read(shm, buf, 64) == 0, "空环仍应读不到");
    }

    // ---- 9. 重新对齐 mh_resync（启动时丢弃历史积压）----
    {
        FillPattern(buf, 500, 123123);
        mh_write(shm, buf, 500);
        uint64_t dropped = mh_resync(shm);
        CHECK(dropped == 500, "mh_resync 应丢 500 帧，实际 %llu", (unsigned long long)dropped);
        CHECK(mh_available(shm) == 0, "resync 后环应为空");
        CHECK(mh_resync(shm) == 0, "空环 resync 应返回 0");

        // resync 之后必须还能正常写读，不能把环搞坏
        FillPattern(buf, 300, 456456);
        CHECK(mh_write(shm, buf, 300) == 300, "resync 后写入失败（环被搞坏）");
        float* out = (float*)malloc((size_t)300 * 2 * sizeof(float));
        CHECK(mh_read(shm, out, 300) == 300, "resync 后读取失败");
        CHECK(VerifyPattern(out, 300, 456456), "resync 后数据不一致");
        free(out);
    }

    free(buf);
    free(shm);

    printf("\n结果: %d 项通过 / %d 项失败\n", gPass, gFail);
    printf("判定: %s\n", gFail == 0 ? "✅ 环逻辑正确" : "❌ 环逻辑有 bug，真机测试无意义");
    return gFail == 0 ? 0 : 1;
}
