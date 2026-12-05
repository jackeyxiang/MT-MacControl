#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libproc.h>
#include <sys/types.h>

#define MAXP 4096

typedef struct { int pid; unsigned long long t; char name[128]; } Ent;

static int Snapshot(Ent* e, int cap)
{
    int pids[MAXP];
    int n = proc_listallpids(pids, sizeof(pids));
    if (n <= 0) return 0;
    int k = 0;
    for (int i = 0; i < n && k < cap; i++)
    {
        struct proc_taskinfo ti;
        memset(&ti, 0, sizeof(ti));
        if (proc_pidinfo(pids[i], PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) != sizeof(ti)) continue;
        char nm[128] = "?";
        proc_name(pids[i], nm, sizeof(nm));
        if (nm[0] == '\0') snprintf(nm, sizeof(nm), "pid%d", pids[i]);
        e[k].pid = pids[i];
        e[k].t = ti.pti_total_user + ti.pti_total_system;
        snprintf(e[k].name, sizeof(e[k].name), "%s", nm);
        k++;
    }
    return k;
}

int main(int argc, char** argv)
{
    double span = (argc > 1) ? atof(argv[1]) : 2.0;
    int topN = (argc > 2) ? atoi(argv[2]) : 10;

    static Ent a[MAXP], b[MAXP];
    int na = Snapshot(a, MAXP);
    usleep((useconds_t)(span * 1e6));
    int nb = Snapshot(b, MAXP);
    if (na == 0 || nb == 0) { printf("拿不到进程列表\n"); return 1; }
    printf("快照 %d / %d 个进程\n\n", na, nb);

    typedef struct { double pct; int pid; char name[128]; } Row;
    static Row rows[MAXP];
    int rn = 0;
    for (int i = 0; i < nb; i++)
    {
        for (int j = 0; j < na; j++)
        {
            if (a[j].pid != b[i].pid) continue;
            double d = (double)(b[i].t - a[j].t);
            if (d <= 0) break;
            rows[rn].pct = d / 1e9 / span * 100.0;   // 相对单个核心
            rows[rn].pid = b[i].pid;
            snprintf(rows[rn].name, sizeof(rows[rn].name), "%s", b[i].name);
            rn++;
            break;
        }
    }
    for (int i = 0; i < rn; i++)
        for (int j = i + 1; j < rn; j++)
            if (rows[j].pct > rows[i].pct) { Row t = rows[i]; rows[i] = rows[j]; rows[j] = t; }

    printf("%-8s %-46s %s\n", "pid", "进程", "CPU（单核=100%）");
    for (int i = 0; i < rn && i < topN; i++)
        printf("%-8d %-46.46s %6.1f%%\n", rows[i].pid, rows[i].name, rows[i].pct);
    return 0;
}
