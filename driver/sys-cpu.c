#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/host_info.h>

static int Read(host_cpu_load_info_data_t* o, mach_msg_type_number_t* c)
{
    *c = HOST_CPU_LOAD_INFO_COUNT;
    return host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)o, c);
}

int main(int argc, char** argv)
{
    double span = (argc > 1) ? atof(argv[1]) : 2.0;
    host_cpu_load_info_data_t a, b; mach_msg_type_number_t c;
    if (Read(&a, &c) != KERN_SUCCESS) { printf("读取失败\n"); return 1; }
    usleep((useconds_t)(span * 1e6));
    if (Read(&b, &c) != KERN_SUCCESS) { printf("读取失败\n"); return 1; }

    unsigned long long u = b.cpu_ticks[CPU_STATE_USER]   - a.cpu_ticks[CPU_STATE_USER];
    unsigned long long s = b.cpu_ticks[CPU_STATE_SYSTEM] - a.cpu_ticks[CPU_STATE_SYSTEM];
    unsigned long long n = b.cpu_ticks[CPU_STATE_NICE]   - a.cpu_ticks[CPU_STATE_NICE];
    unsigned long long i = b.cpu_ticks[CPU_STATE_IDLE]   - a.cpu_ticks[CPU_STATE_IDLE];
    unsigned long long t = u + s + n + i;
    if (t == 0) { printf("样本为 0\n"); return 1; }
    printf("整机 CPU（%.1fs 窗口）：user %.1f%%  sys %.1f%%  idle %.1f%%\n",
           span, 100.0*u/t, 100.0*s/t, 100.0*i/t);
    return 0;
}
