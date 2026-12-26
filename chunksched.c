/* ChunkSched 0.1.0 (eksperimental): penjadwal PRIORITAS THREAD untuk Bedrock Android.
 * Tidak meng-hook kode game dan tidak mengurutkan chunk. Hanya membaca
 * /proc/self/task dan menurunkan prioritas (menaikkan nice) thread yang Anda pilih. */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "ChunkSched", __VA_ARGS__)
#else
#define LOG(...) (printf(__VA_ARGS__), putchar('\n'), fflush(stdout))
#endif

enum { MAX_T = 768, MAX_P = 16 };
typedef struct { int apply, interval, nice, n; char pat[MAX_P][16]; } Config;
typedef struct { int tid, nice; unsigned long long ticks, delta; char name[17]; } Thread;

static atomic_bool running;
static char cfg_path[1024];
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void load_config(Config *c) {
    *c = (Config){ .interval = 5, .nice = 4 };
    FILE *f = fopen(cfg_path, "r");
    if (!f) { LOG("config tidak terbaca, mode log: %s", cfg_path); return; }
    char line[128];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strcmp(line, "mode=apply")) c->apply = 1;
        else if (!strncmp(line, "interval=", 9)) c->interval = atoi(line + 9);
        else if (!strncmp(line, "nice=", 5)) c->nice = atoi(line + 5);
        else if (!strncmp(line, "thread=", 7) && line[7] && c->n < MAX_P)
            snprintf(c->pat[c->n++], sizeof c->pat[0], "%.15s", line + 7);
    }
    fclose(f);
    if (c->interval < 2) c->interval = 2;
    if (c->interval > 60) c->interval = 60;
    if (c->nice < 1) c->nice = 1;
    if (c->nice > 10) c->nice = 10;
}

static bool read_thread(int tid, Thread *t) {
    char path[64], buf[512];
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *a = strchr(buf, '('), *b = strrchr(buf, ')');
    if (!a || !b || b <= a || !b[1]) return false;
    unsigned long long user, sys;
    int nice_now;
    if (sscanf(b + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %*d %*d %*d %d",
               &user, &sys, &nice_now) != 3) return false;
    *t = (Thread){ .tid = tid, .nice = nice_now, .ticks = user + sys };
    snprintf(t->name, sizeof t->name, "%.*s", (int)(b - a - 1), a + 1);
    return true;
}

static int scan(const Thread *prev, int nprev, Thread *cur) {
    DIR *d = opendir("/proc/self/task");
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while (n < MAX_T && (e = readdir(d))) {
        int tid = atoi(e->d_name);
        if (tid <= 0 || !read_thread(tid, &cur[n])) continue;
        for (int i = 0; i < nprev; i++)
            if (prev[i].tid == tid) { cur[n].delta = cur[n].ticks - prev[i].ticks; break; }
        n++;
    }
    closedir(d);
    return n;
}

/* Thread utama, render, dan modul ini sendiri tidak pernah disentuh. */
static bool is_protected(const Thread *t) {
    return t->tid == getpid() || t->tid == gettid() ||
           strcasestr(t->name, "render") || strcasestr(t->name, "main");
}

static void apply_one(const Config *c, const Thread *t) {
    if (!c->apply || t->nice >= c->nice || is_protected(t)) return;
    for (int i = 0; i < c->n; i++) {
        if (!strstr(t->name, c->pat[i])) continue;
        if (setpriority(PRIO_PROCESS, (id_t)t->tid, c->nice) == 0)
            LOG("nice %d -> %d: %s (tid %d)", t->nice, c->nice, t->name, t->tid);
        else
            LOG("gagal mengubah %s (tid %d)", t->name, t->tid);
        return;
    }
}

static int by_delta(const void *a, const void *b) {
    unsigned long long x = ((const Thread *)a)->delta, y = ((const Thread *)b)->delta;
    return (x < y) - (x > y);
}

static void report(const Config *c, Thread *t, int n) {
    double full = (double)sysconf(_SC_CLK_TCK) * c->interval;
    qsort(t, (size_t)n, sizeof *t, by_delta);
    LOG("--- %d thread, 12 tersibuk ---", n);
    for (int i = 0; i < n && i < 12; i++)
        LOG("%-15s cpu=%5.1f%% nice=%d", t[i].name, 100.0 * (double)t[i].delta / full, t[i].nice);
}

static void *worker(void *arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "ChunkSched");
    static Thread buf[2][MAX_T];
    Config c;
    load_config(&c);
    LOG("mulai: mode=%s interval=%ds nice=%d pola=%d",
        c.apply ? "apply" : "log", c.interval, c.nice, c.n);
    int k = 0, count = scan(NULL, 0, buf[0]);
    while (atomic_load(&running)) {
        sleep((unsigned)c.interval);
        int next = k ^ 1, m = scan(buf[k], count, buf[next]);
        for (int i = 0; i < m; i++) apply_one(&c, &buf[next][i]);
        if (!c.apply) report(&c, buf[next], m);
        k = next;
        count = m;
    }
    return NULL;
}

static void start(void) {
    Dl_info info;
    if (!dladdr((void *)&running, &info) || !info.dli_fname) return;
    const char *slash = strrchr(info.dli_fname, '/');
    snprintf(cfg_path, sizeof cfg_path, "%.*s/config/chunksched.conf",
             slash ? (int)(slash - info.dli_fname) : 1, slash ? info.dli_fname : ".");
    atomic_store(&running, true);
    pthread_t th;
    if (pthread_create(&th, NULL, worker, NULL) == 0) pthread_detach(th);
}

/* Nama ekspor mengikuti libCatalyst.so. Argumen dari loader diabaikan. */
bool PLMod_Load(void) { return true; }
bool PLMod_Enable(void) { pthread_once(&once, start); return true; }
bool PLMod_Disable(void) { atomic_store(&running, false); return true; }
bool PLMod_Unload(void) { return true; }
