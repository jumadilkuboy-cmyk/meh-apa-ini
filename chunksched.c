/* ChunkSched 0.3.0 (eksperimental): pengatur PRIORITAS THREAD untuk Bedrock Android.
 * Tidak meng-hook kode game dan tidak mengurutkan chunk. Membaca /proc/self/task,
 * dan hanya di mode=apply menaikkan nice thread yang cocok dengan pola Anda. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "ChunkSched", __VA_ARGS__)
#else
#define LOG(...) (printf(__VA_ARGS__), putchar('\n'), fflush(stdout))
#endif
#define EXPORT __attribute__((visibility("default")))
#define VERSION "0.3.0"

enum { MAX_THREADS = 1024, MAX_PATTERNS = 8, MAX_CHANGED = 24, NAME = 16, MIN_PATTERN = 3, TOP = 12 };

typedef struct {
    bool apply;
    int interval, nice, count;
    char pattern[MAX_PATTERNS][NAME];
} Config;

typedef struct {
    int tid, nice;
    unsigned long long start, ticks, delta;
    bool stable; /* terlihat dua kali berturut-turut dengan nama sama */
    char name[NAME];
} Thread;

typedef struct {
    int tid, old_nice, new_nice;
    unsigned long long start;
    bool restored;
} Changed;

/* life_lock menserialkan Enable/Disable/Unload; stop_lock melindungi stop_flag.
 * Data lain hanya disentuh thread pekerja. */
static pthread_mutex_t life_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t stop_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stop_cond;
static pthread_t worker_thread;
static bool worker_running, stop_flag;

static Thread snapshot[2][MAX_THREADS];
static Changed changed[MAX_CHANGED];
static int changed_count;
static char config_path[1024];

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = 0;
    return s;
}

static void parse_int(const char *key, const char *value, int lo, int hi, int *out) {
    char *end;
    errno = 0;
    long v = strtol(value, &end, 10);
    if (end == value || *end || errno) {
        LOG("config: %s=\"%s\" bukan angka, pakai %d", key, value, *out);
        return;
    }
    *out = v < lo ? lo : v > hi ? hi : (int)v;
}

static void load_config(Config *c) {
    *c = (Config){ .interval = 5, .nice = 4 };
    FILE *f = fopen(config_path, "re");
    if (!f) {
        LOG("config tidak terbaca (%s), tetap mode log", config_path);
        return;
    }
    char line[128];
    bool skipping = false, first = true;
    while (fgets(line, sizeof line, f)) {
        bool complete = strchr(line, '\n') != NULL || feof(f);
        if (skipping) { skipping = !complete; continue; }
        if (!complete) { skipping = true; first = false; LOG("config: baris terlalu panjang, diabaikan"); continue; }
        char *s = line;
        if (first && !strncmp(s, "\xEF\xBB\xBF", 3)) s += 3;
        first = false;
        s = trim(s);
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) { LOG("config: baris tanpa '=' diabaikan: %s", s); continue; }
        *eq = 0;
        char *key = trim(s), *value = trim(eq + 1);
        if (!strcmp(key, "mode")) {
            c->apply = !strcmp(value, "apply");
            if (!c->apply && strcmp(value, "log")) LOG("config: mode \"%s\" tidak dikenal, pakai log", value);
        } else if (!strcmp(key, "interval")) {
            parse_int(key, value, 2, 60, &c->interval);
        } else if (!strcmp(key, "nice")) {
            parse_int(key, value, 1, 10, &c->nice);
        } else if (!strcmp(key, "thread")) {
            if (strlen(value) < MIN_PATTERN) LOG("config: pola \"%s\" terlalu pendek (min %d)", value, MIN_PATTERN);
            else if (c->count == MAX_PATTERNS) LOG("config: maksimal %d pola", MAX_PATTERNS);
            else snprintf(c->pattern[c->count++], NAME, "%.15s", value);
        } else {
            LOG("config: key \"%s\" tidak dikenal", key);
        }
    }
    fclose(f);
}

static bool read_thread(int tid, Thread *t) {
    char path[48], buf[512];
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t len = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (len <= 0) return false;
    buf[len] = 0;
    char *a = strchr(buf, '('), *b = strrchr(buf, ')');
    if (!a || !b || b <= a || b[1] != ' ') return false;
    unsigned long long user, sys, start;
    int nice_now;
    if (sscanf(b + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %*d %*d %*d %d %*d %*d %llu",
               &user, &sys, &nice_now, &start) != 4) return false;
    *t = (Thread){ .tid = tid, .nice = nice_now, .start = start, .ticks = user + sys };
    snprintf(t->name, sizeof t->name, "%.*s", (int)(b - a - 1), a + 1);
    return true;
}

static int scan(const Thread *prev, int prev_count, Thread *out) {
    DIR *dir = opendir("/proc/self/task");
    if (!dir) return 0;
    int n = 0;
    struct dirent *e;
    while (n < MAX_THREADS && (e = readdir(dir))) {
        int tid = atoi(e->d_name);
        if (tid <= 0 || !read_thread(tid, &out[n])) continue;
        for (int i = 0; i < prev_count; i++) {
            if (prev[i].tid != tid || prev[i].start != out[n].start) continue;
            out[n].delta = out[n].ticks >= prev[i].ticks ? out[n].ticks - prev[i].ticks : 0;
            out[n].stable = !strcmp(prev[i].name, out[n].name);
            break;
        }
        n++;
    }
    closedir(dir);
    return n;
}

/* Thread utama, render, audio, IPC, driver GPU, dan runtime tidak pernah disentuh. */
static bool is_protected(const Thread *t) {
    static const char *const keep[] = {
        "render", "main", "audio", "fmod", "opensl", "sound", "binder", "hwui", "glthread",
        "mali", "kgsl", "gpu", "vulkan", "vsync", "swap", "surface", "input", "choreo",
        "signal catch", "finalizer", "reference", "heaptask", "jit ", "chunksched",
    };
    if (t->tid == getpid() || t->tid == gettid()) return true;
    for (size_t i = 0; i < sizeof keep / sizeof *keep; i++)
        if (strcasestr(t->name, keep[i])) return true;
    return false;
}

static bool eligible(const Config *c, const Thread *t) {
    /* nice negatif = sengaja diprioritaskan game/sistem, jangan diutak-atik */
    if (!t->stable || t->nice < 0 || t->nice >= c->nice || is_protected(t)) return false;
    for (int i = 0; i < c->count; i++)
        if (strstr(t->name, c->pattern[i])) return true;
    return false;
}

static Changed *find_changed(const Thread *t) {
    for (int i = 0; i < changed_count; i++)
        if (changed[i].tid == t->tid && changed[i].start == t->start) return &changed[i];
    return NULL;
}

/* Kembalikan hanya jika thread-nya masih sama dan nice-nya masih nilai dari kita. */
static void restore_one(Changed *ch) {
    if (ch->restored) return;
    ch->restored = true;
    Thread t;
    if (!read_thread(ch->tid, &t) || t.start != ch->start || t.nice != ch->new_nice) return;
    if (setpriority(PRIO_PROCESS, (id_t)ch->tid, ch->old_nice) == 0)
        LOG("dikembalikan: %s (tid %d) nice %d", t.name, ch->tid, ch->old_nice);
    else
        LOG("gagal mengembalikan %s (tid %d): %s. Restart game.", t.name, ch->tid, strerror(errno));
}

static void apply_changes(const Config *c, const Thread *list, int n) {
    if (n <= 0) return;
    int kept = 0; /* buang catatan thread yang sudah mati */
    for (int i = 0; i < changed_count; i++)
        for (int j = 0; j < n; j++)
            if (list[j].tid == changed[i].tid && list[j].start == changed[i].start) {
                changed[kept++] = changed[i];
                break;
            }
    changed_count = kept;

    for (int j = 0; j < n; j++) {
        const Thread *t = &list[j];
        Changed *ch = find_changed(t);
        if (ch) { /* sekali per thread; kembalikan jika kini bernama terlindungi */
            if (is_protected(t)) restore_one(ch);
            continue;
        }
        if (changed_count == MAX_CHANGED || !eligible(c, t)) continue;
        if (setpriority(PRIO_PROCESS, (id_t)t->tid, c->nice) != 0) {
            LOG("gagal mengubah %s (tid %d): %s", t->name, t->tid, strerror(errno));
            continue;
        }
        changed[changed_count++] = (Changed){
            .tid = t->tid, .start = t->start, .old_nice = t->nice, .new_nice = c->nice };
        LOG("nice %d -> %d: %s (tid %d)", t->nice, c->nice, t->name, t->tid);
        if (changed_count == MAX_CHANGED) LOG("batas %d thread tercapai, pola terlalu umum?", MAX_CHANGED);
    }
}

static int by_delta(const void *a, const void *b) {
    unsigned long long x = ((const Thread *)a)->delta, y = ((const Thread *)b)->delta;
    return (x > y) - (x < y);
}

static void report(const Config *c, Thread *list, int n, double seconds) {
    double one_core = seconds * (double)sysconf(_SC_CLK_TCK);
    if (n <= 0 || one_core <= 0) return;
    unsigned long long total = 0;
    for (int i = 0; i < n; i++) total += list[i].delta;
    qsort(list, (size_t)n, sizeof *list, by_delta);
    LOG("--- ChunkSched %s: %d thread, total CPU %.0f%% (100%% = 1 core) ---", VERSION, n, 100.0 * (double)total / one_core);
    for (int i = 0; i < n && i < TOP && list[i].delta > 0; i++)
        LOG("%5.1f%% nice=%-3d tid=%-6d %-15s %s", 100.0 * (double)list[i].delta / one_core,
            list[i].nice, list[i].tid, list[i].name,
            is_protected(&list[i]) ? "[dilindungi]" : eligible(c, &list[i]) ? "[akan diubah]" : "");
}

static bool wait_for_stop(int seconds) {
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += seconds;
    pthread_mutex_lock(&stop_lock);
    while (!stop_flag)
        if (pthread_cond_timedwait(&stop_cond, &stop_lock, &deadline) != 0) break;
    bool stop = stop_flag;
    pthread_mutex_unlock(&stop_lock);
    return stop;
}

static void *worker(void *arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "ChunkSched");
    setpriority(PRIO_PROCESS, 0, 10); /* jangan bersaing dengan thread game */
    Config c;
    load_config(&c);
    LOG("mulai v" VERSION ": mode=%s interval=%ds nice=%d pola=%d",
        c.apply ? "apply" : "log", c.interval, c.nice, c.count);

    changed_count = 0;
    int current = 0, count = scan(NULL, 0, snapshot[0]);
    struct timespec last, now;
    clock_gettime(CLOCK_MONOTONIC, &last);
    while (!wait_for_stop(c.interval)) {
        int next = current ^ 1;
        int n = scan(snapshot[current], count, snapshot[next]);
        clock_gettime(CLOCK_MONOTONIC, &now);
        double seconds = (double)(now.tv_sec - last.tv_sec) + (double)(now.tv_nsec - last.tv_nsec) / 1e9;
        last = now;
        if (c.apply) apply_changes(&c, snapshot[next], n);
        else report(&c, snapshot[next], n, seconds);
        current = next;
        count = n;
    }
    for (int i = 0; i < changed_count; i++) restore_one(&changed[i]);
    changed_count = 0;
    LOG("berhenti");
    return NULL;
}

static void find_config_path(void) {
    Dl_info info;
    if (!dladdr((void *)&worker_running, &info) || !info.dli_fname) return;
    const char *slash = strrchr(info.dli_fname, '/');
    snprintf(config_path, sizeof config_path, "%.*s/config/chunksched.conf",
             slash ? (int)(slash - info.dli_fname) : 1, slash ? info.dli_fname : ".");
}

static void start_worker(void) {
    pthread_mutex_lock(&life_lock);
    if (!worker_running) {
        find_config_path();
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&stop_cond, &attr);
        pthread_condattr_destroy(&attr);
        stop_flag = false;
        int err = pthread_create(&worker_thread, NULL, worker, NULL);
        if (err) {
            LOG("gagal membuat thread: %s", strerror(err));
            pthread_cond_destroy(&stop_cond);
        } else {
            worker_running = true;
        }
    }
    pthread_mutex_unlock(&life_lock);
}

static void stop_worker(void) {
    pthread_mutex_lock(&life_lock);
    if (worker_running) {
        pthread_mutex_lock(&stop_lock);
        stop_flag = true;
        pthread_cond_signal(&stop_cond);
        pthread_mutex_unlock(&stop_lock);
        pthread_join(worker_thread, NULL);
        pthread_cond_destroy(&stop_cond);
        worker_running = false;
    }
    pthread_mutex_unlock(&life_lock);
}

__attribute__((constructor)) static void on_library_load(void) { LOG("library v" VERSION " dimuat"); }
__attribute__((destructor)) static void on_library_unload(void) { stop_worker(); }

/* Nama ekspor mengikuti libCatalyst.so. Argumen dari loader diabaikan. */
EXPORT bool PLMod_Load(void) { return true; }
EXPORT bool PLMod_Enable(void) { start_worker(); return true; }
EXPORT bool PLMod_Disable(void) { stop_worker(); return true; }
EXPORT bool PLMod_Unload(void) { stop_worker(); return true; }
