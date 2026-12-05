// pid-cpu —— 按 pid 精确测 CPU 占用（不需要 ps / top）
//
// 为什么不用 ps 的 %cpu：macOS 的 %cpu 是「过去一分钟的衰减平均值」。
// 进程刚起来（coreaudiod 重启、HAL 宿主装载十几个插件）时会给出 130%~160% 的假高值，
// 我们已经被它骗过一次，误判成"驱动把宿主拖进死循环"。这里读的是累计 CPU 时间，
// 两次采样求增量再除以时间窗，得到的就是真实占用。
//
// 用法：
//   pid-cpu <pid> [秒]                      单次测量，打印一行
//   pid-cpu --monitor <pid> [间隔] [次数]   每秒一行 "t=N cpu=XX.X"，供脚本看门狗消费
//
// 退出码：0 正常；1 读不到（进程不存在或权限不足）；2 参数错误

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libproc.h>
#include <sys/resource.h>

static double CPUSeconds(int pid, int* ok)
{
    struct rusage_info_v4 ri;
    memset(&ri, 0, sizeof(ri));
    int r = proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t*)&ri);
    if (r != 0) { *ok = 0; return -1.0; }
    *ok = 1;
    return (double)ri.ri_user_time / 1e9 + (double)ri.ri_system_time / 1e9;
}

static double Measure(int pid, double span, int* ok)
{
    int okA = 0, okB = 0;
    double a = CPUSeconds(pid, &okA);
    if (!okA) { *ok = 0; return -1.0; }
    usleep((useconds_t)(span * 1e6));
    double b = CPUSeconds(pid, &okB);
    if (!okB) { *ok = 0; return -1.0; }
    *ok = 1;
    double d = b - a;
    if (d < 0.0) d = 0.0;
    return d / span * 100.0;      // 相对单个核心
}

int main(int argc, char** argv)
{
    if (argc >= 2 && strcmp(argv[1], "--monitor") == 0)
    {
        if (argc < 3) { fprintf(stderr, "用法: pid-cpu --monitor <pid> [间隔秒] [次数]\n"); return 2; }
        int pid = atoi(argv[2]);
        double interval = (argc > 3) ? atof(argv[3]) : 1.0;
        int count = (argc > 4) ? atoi(argv[4]) : 60;
        if (interval < 0.2) interval = 0.2;

        for (int i = 1; i <= count; i++)
        {
            int ok = 0;
            double pct = Measure(pid, interval, &ok);
            if (!ok) { printf("t=%d gone\n", i); fflush(stdout); return 1; }
            printf("t=%d cpu=%.1f\n", i, pct);
            fflush(stdout);
        }
        return 0;
    }

    if (argc < 2) { fprintf(stderr, "用法: pid-cpu <pid> [秒]\n"); return 2; }
    int pid = atoi(argv[1]);
    double span = (argc > 2) ? atof(argv[2]) : 2.0;
    if (span < 0.2) span = 0.2;

    char name[2 * MAXPATHLEN] = "?";
    proc_name(pid, name, sizeof(name));

    int ok = 0;
    double pct = Measure(pid, span, &ok);
    if (!ok)
    {
        printf("pid %d 读不到 CPU（进程不存在，或需要 root 才能读其它用户的进程）\n", pid);
        return 1;
    }
    printf("pid %-7d %-44.44s CPU %.1f%%（单核=100%%，窗口 %.1fs）\n", pid, name, pct, span);
    return 0;
}
