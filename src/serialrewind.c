/* serialrewind.c -- ARM64 Android, libc (bionic).
 *
 * Rewinds bionic property "generation" serials to their clean cold-boot values
 * so a soft-rebooted device reads as a fresh boot. On a cold boot each tracked
 * property is written once, which leaves its count at 0:
 *
 *     init.svc.zygote          clean 0   (act if count > 0)
 *     init.svc.surfaceflinger  clean 0   (act if count > 0)
 *     sys.boot_completed       clean 0   (act if count > 0)
 *     init.svc.statsd          clean 0   (act if count > 0)
 *     init.svc.tombstoned      clean 0   (act if count > 0)
 *     dev.bootcomplete         clean 0   (act if count > 0)
 *
 * A property already at/below its target is left untouched. Absent properties
 * are skipped. Only the 4-byte serial is written (the value is preserved), via
 * an atomic in-place compare-and-swap through a writable MAP_SHARED mapping --
 * no write()/msync, so the file mtime is not disturbed. Each property is located
 * BY NAME via bionic, then its backing /dev/__properties__ file is resolved via
 * /proc/self/maps.
 *
 * Modes:
 *   serialrewind            one-shot: rewind + print report, exit (0 ok / 1 fail)
 *   serialrewind --card     same as one-shot, and also updates the KSU card
 *   serialrewind --watch    daemon: rewind each time sys.boot_completed is set to
 *                           1 (and at start if it already is), and when statsd
 *                           or tombstoned restarts by itself; never rewinds
 *                           while Android is still booting. Updates the KSU card
 *                           via `ksud module config set --temp override.description`.
 *
 *                           Exits as soon as the module is disabled or marked
 *                           for removal, so neither needs a reboot to take effect.
 *
 * Serials live in volatile tmpfs: a reboot restores everything.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/inotify.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/system_properties.h>

typedef struct {
    const char *name;        /* full property name, looked up via bionic   */
    const char *shortname;   /* label shown on the module card             */
    unsigned    target;      /* clean count; rewind only when count exceeds it */
} target_t;

static const target_t TARGETS[] = {
    { "init.svc.zygote",         "zygote", 0 },
    { "init.svc.surfaceflinger", "sf",     0 },
    { "sys.boot_completed",      "boot",   0 },
    { "init.svc.statsd",         "statsd", 0 },
    { "init.svc.tombstoned",     "tomb",   0 },
    { "dev.bootcomplete",        "devbc",  0 },
};
#define NTARGETS (sizeof(TARGETS) / sizeof(TARGETS[0]))

/* positions in TARGETS */
#define BOOT_IDX    2
#define STATSD_IDX  3
#define TOMB_IDX    4
#define DEVBC_IDX   5

#define CAS_TRIES   16   /* re-reads before giving up on a contended serial */
#define SETTLE_SECS 1    /* let waiters observe a change before we undo it  */

enum { RES_ABSENT = -1, RES_FAIL = 0, RES_OK = 1 };

typedef struct {
    int      state;             /* RES_ABSENT / RES_FAIL / RES_OK           */
    unsigned old_count;         /* generation count before the rewind       */
    unsigned new_count;         /* generation count after the rewind        */
    unsigned target;            /* clean count copied from the target entry */
    uint32_t serial_before;     /* raw serial read at the start of the pass */
    uint32_t serial_after;      /* raw serial read at the end of the pass    */
    char     file[300];         /* backing /dev/__properties__ file          */
    long     file_off;          /* byte offset of the serial within that file */
    int      located;           /* backing file resolved?                    */
    const char *fail_msg;
    int      err;               /* errno saved at the point of failure       */
} result_t;

/* bionic's __system_property_serial() is exported by libc but NOT declared in
 * the public NDK header, so read the serial via the public read-callback API. */
struct serial_cookie { uint32_t serial; };
static void serial_cb(void *cookie, const char *name, const char *value, uint32_t serial) {
    (void)name; (void)value;
    ((struct serial_cookie *)cookie)->serial = serial;
}
static uint32_t read_serial(const prop_info *pi) {
    struct serial_cookie c = { 0 };
    __system_property_read_callback(pi, serial_cb, &c);
    return c.serial;
}

/* The low serial bit is set while init is writing the property; swapping then
 * would mark a half-written value as finished. Wait until the write is done. */
#define SERIAL_WRITING(s) ((s) & 1u)
static uint32_t read_stable_serial(const prop_info *pi) {
    uint32_t s = read_serial(pi);
    for (int i = 0; SERIAL_WRITING(s) && i < 100; i++) {
        usleep(1000);
        s = read_serial(pi);
    }
    return s;
}

/* the count lives in the serial's low 24 bits, above the dirty bit */
static unsigned count_of(uint32_t serial) {
    return (serial >> 1) & 0x7fffu;
}

/* record a syscall failure; call before anything else can clobber errno */
static void record_fail(result_t *r, const char *msg) {
    r->err = errno;
    r->state = RES_FAIL;
    r->fail_msg = msg;
}

/* Find the /dev/__properties__ file + in-file offset backing address `addr`. */
static int find_backing_file(const void *addr, char *path_out, size_t path_cap, long *off_out) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[512];
    unsigned long a = (unsigned long)(uintptr_t)addr;
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long start, end, map_off;
        char perms[8], path[300];
        path[0] = 0;
        int n = sscanf(line, "%lx-%lx %7s %lx %*x:%*x %*lu %299[^\n]",
                       &start, &end, perms, &map_off, path);
        if (n < 5) continue;
        char *p = path; while (*p == ' ') p++;
        if (a >= start && a < end && strncmp(p, "/dev/__properties__/", 20) == 0) {
            strncpy(path_out, p, path_cap - 1);
            path_out[path_cap - 1] = 0;
            *off_out = (long)(a - start) + (long)map_off;
            found = 1;
            break;
        }
    }
    fclose(f);
    return found ? 0 : -1;
}

/* Rewind one property's serial to its clean count, recording the outcome. */
static void rewind_property(const target_t *t, result_t *r) {
    memset(r, 0, sizeof(*r));
    r->target = t->target;
    const prop_info *pi = __system_property_find(t->name);
    if (!pi) { r->state = RES_ABSENT; return; }

    uint32_t serial = read_stable_serial(pi);
    r->serial_before = serial;
    r->old_count = count_of(serial);
    r->located = (find_backing_file(pi, r->file, sizeof(r->file), &r->file_off) == 0);

    if (r->old_count <= t->target) {
        r->state = RES_OK; r->new_count = r->old_count; r->serial_after = serial; return;
    }
    if (!r->located) { r->state = RES_FAIL; r->fail_msg = "property file not found"; return; }

    int fd = open(r->file, O_RDWR);
    if (fd < 0) { record_fail(r, "cannot open property file"); return; }
    struct stat st;
    if (fstat(fd, &st) != 0) { record_fail(r, "cannot read property file"); close(fd); return; }
    size_t sz = (size_t)st.st_size; if (sz == 0) sz = 1u << 20;
    void *map = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { record_fail(r, "cannot map property file"); close(fd); return; }

    volatile uint32_t *slot = (volatile uint32_t *)((char *)map + r->file_off);
    /* Swap only if the serial is still the one we read. If init updated the
     * property meanwhile, re-read and retry: the top byte is the value length,
     * so storing a stale one would corrupt the property. */
    int swapped = 0;
    for (int i = 0; i < CAS_TRIES && !SERIAL_WRITING(serial); i++) {
        uint32_t want = (serial & 0xff000000u) | ((t->target << 1) & 0x00ffffffu);
        if (__sync_bool_compare_and_swap(slot, serial, want)) { swapped = 1; break; }
        serial = read_stable_serial(pi);
        r->serial_before = serial;
        r->old_count = count_of(serial);
        if (r->old_count <= t->target) { swapped = 1; break; }
    }
    munmap(map, sz);
    close(fd);

    r->serial_after = read_stable_serial(pi);
    r->new_count = count_of(r->serial_after);
    r->state = (swapped && r->new_count <= t->target) ? RES_OK : RES_FAIL;
    if (r->state == RES_FAIL) r->fail_msg = swapped ? "verification failed" : "property busy";
}

/* Rewind every tracked property, filling one result per entry. */
static void rewind_all(result_t res[]) {
    for (size_t i = 0; i < NTARGETS; i++) rewind_property(&TARGETS[i], &res[i]);
}

static void tally(result_t res[], int *ok, int *present, int *fail) {
    *ok = *present = *fail = 0;
    for (size_t i = 0; i < NTARGETS; i++) {
        if (res[i].state == RES_ABSENT) continue;
        (*present)++;
        if (res[i].state == RES_OK) (*ok)++; else (*fail)++;
    }
}

static void print_report(result_t res[]) {
    for (size_t i = 0; i < NTARGETS; i++) {
        const char *nm = TARGETS[i].name;
        result_t *r = &res[i];
        if (r->state == RES_ABSENT) {
            printf("\u26a0\ufe0f %s: not available\n", nm);
        } else if (r->state == RES_FAIL) {
            printf("\u274c %s: %u (expected %u)\n   %s", nm,
                   r->serial_after ? r->new_count : r->old_count,
                   r->target, r->fail_msg ? r->fail_msg : "unknown error");
            if (r->err) printf(": %s", strerror(r->err));
            printf("\n");
        } else if (r->serial_before != r->serial_after) {
            printf("\u2705 %s: %u -> %u\n", nm, r->old_count, r->new_count);
        } else {
            printf("\u2705 %s: %u\n", nm, r->new_count);
        }
    }
    int ok, present, fail; tally(res, &ok, &present, &fail);
    if (!present)  printf("\n\u26a0\ufe0f No supported properties\n");
    else if (fail) printf("\n\u274c Failed: %d of %d\n", fail, present);
    else           printf("\n\u2705 Completed\n");
}

/* append formatted text; output is truncated, never overrun */
__attribute__((format(printf, 4, 5)))
static void append_fmt(char *buf, size_t cap, size_t *n, const char *fmt, ...) {
    if (*n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(buf + *n, cap - *n, fmt, ap);
    va_end(ap);
    if (w > 0) *n += (size_t)w;
    if (*n >= cap) *n = cap;
}

static int boot_completed(void) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("sys.boot_completed", v);
    return strcmp(v, "1") == 0;
}

/* Module card:
 *   <status>
 *   <short count . short count ...>
 *   <first error>                     (only on failure)
 * sys.boot_completed is written late in boot, so a clean pass before that is
 * reported as pending, not as active. */
static void build_card(result_t res[], char *buf, size_t cap) {
    int ok, present, fail; tally(res, &ok, &present, &fail);
    size_t n = 0;
    buf[0] = 0;

    if (!present)
        append_fmt(buf, cap, &n, "\u26a0\ufe0f No supported properties");
    else if (fail)
        append_fmt(buf, cap, &n, "\u274c Failed: %d of %d\n", fail, present);
    else if (!boot_completed())
        append_fmt(buf, cap, &n, "\u26a0\ufe0f Pending boot completion\n");
    else
        append_fmt(buf, cap, &n, "\u2705 Active\n");

    const char *sep = "";
    for (size_t i = 0; i < NTARGETS; i++) {
        if (res[i].state == RES_ABSENT) continue;
        unsigned shown = (res[i].state == RES_FAIL && res[i].serial_after == 0)
                             ? res[i].old_count : res[i].new_count;
        append_fmt(buf, cap, &n, "%s%s %u", sep, TARGETS[i].shortname, shown);
        sep = " \u00b7 ";
    }

    for (size_t i = 0; i < NTARGETS; i++) {
        if (res[i].state != RES_FAIL) continue;
        append_fmt(buf, cap, &n, "\n%s: %s", TARGETS[i].shortname,
                   res[i].fail_msg ? res[i].fail_msg : "unknown error");
        if (res[i].err) append_fmt(buf, cap, &n, ": %s", strerror(res[i].err));
        break;
    }
}

/* best-effort: push the text to the KSU module card. --temp: cleared on
 * every boot and soft reboot, so an old status is never shown as current. */
static int push_card(const char *text) {
    pid_t p = fork();
    if (p == 0) {
        execlp("ksud", "ksud", "module", "config", "set", "--temp",
               "override.description", text, (char *)NULL);
        _exit(127);
    } else if (p > 0) {
        int st;
        if (waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0;
    }
    return -1;
}

/* held during a pass and card update, so the watcher never exits halfway */
static pthread_mutex_t pass_lock = PTHREAD_MUTEX_INITIALIZER;

/* KernelSU marks a module by creating these files in its directory (our cwd) */
static void exit_if_stopped(void) {
    const char *msg = NULL;
    if (access("remove", F_OK) == 0)
        msg = "\u26a0\ufe0f Inactive: pending removal";
    else if (access("disable", F_OK) == 0)
        msg = "\u26a0\ufe0f Inactive: disabled";
    if (!msg) return;
    pthread_mutex_lock(&pass_lock);
    push_card(msg);
    _exit(0);
}

/* Watches the module directory and exits the process once it is disabled,
 * removed, or replaced by a newer version. */
static void *removal_watch_thread(void *arg) {
    (void)arg;
    int fd = inotify_init1(IN_CLOEXEC);
    if (fd < 0) return NULL;
    if (inotify_add_watch(fd, ".", IN_CREATE | IN_MOVED_TO | IN_MOVE_SELF | IN_DELETE_SELF) < 0) {
        close(fd);
        return NULL;
    }
    exit_if_stopped();                        /* marked before the watch was set */

    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t len = read(fd, buf, sizeof(buf));
        if (len < 0 && errno == EINTR) continue;
        if (len <= 0) break;
        for (char *p = buf; p < buf + len; ) {
            const struct inotify_event *e = (const struct inotify_event *)p;
            if (e->mask & (IN_MOVE_SELF | IN_DELETE_SELF)) {
                /* replaced by a new version: it has its own watcher and card */
                pthread_mutex_lock(&pass_lock);
                _exit(0);
            }
            p += sizeof(*e) + e->len;
        }
        exit_if_stopped();
    }
    close(fd);
    return NULL;
}

/* Run one full rewind pass and refresh the card. Returns the serial of the
 * property at `idx` as the pass left it, so the caller can wait for the next
 * genuine change rather than waking on its own rewind. */
static uint32_t rewind_and_report(size_t idx) {
    result_t res[NTARGETS];
    char card[512];
    pthread_mutex_lock(&pass_lock);
    rewind_all(res);
    build_card(res, card, sizeof(card));
    push_card(card);
    pthread_mutex_unlock(&pass_lock);
    return res[idx].serial_after;
}

/* Rewind everything after each change of one property, once Android is up. */
__attribute__((noreturn))
static void watch_property(size_t idx, const prop_info *pi) {
    for (;;) {
        uint32_t last = read_serial(pi);
        if (boot_completed()) last = rewind_and_report(idx);
        __system_property_wait(pi, last, &last, NULL);
        /* other processes waiting on this property were woken with us: let them
         * see the new serial before it is rewound to the old one */
        sleep(SETTLE_SECS);
    }
}

/* Properties watched on their own thread: statsd and tombstoned can restart
 * without a framework restart, and dev.bootcomplete is written at boot
 * completion independently of sys.boot_completed. */
static void *prop_watch_thread(void *arg) {
    size_t idx = (size_t)(uintptr_t)arg;
    for (int i = 0; i < 60; i++) {
        const prop_info *pi = __system_property_find(TARGETS[idx].name);
        if (pi) watch_property(idx, pi);
        sleep(1);
    }
    return NULL;                              /* not present on this device */
}

int main(int argc, char **argv) {
    int watch = (argc >= 2 && strcmp(argv[1], "--watch") == 0);
    int card_mode = (argc >= 2 && strcmp(argv[1], "--card") == 0);
    result_t res[NTARGETS];
    char card[512];

    if (!watch) {
        rewind_all(res);
        print_report(res);
        if (card_mode) {
            fflush(stdout);
            build_card(res, card, sizeof(card));
            if (push_card(card) != 0) printf("\u26a0\ufe0f Module card update failed\n");
        }
        int ok, present, fail; tally(res, &ok, &present, &fail);
        return fail ? 1 : 0;
    }

    /* --watch: sys.boot_completed is the last tracked property written after a
     * boot, soft reboot or framework crash, so one pass at that point covers all
     * of them. statsd and tombstoned are watched on their own threads, for
     * restarts not tied to a soft reboot, and dev.bootcomplete is watched for its
     * own write at boot completion. The pass never runs while Android is
     * still booting: rewinding then could hide the change from a process still
     * waiting on sys.boot_completed. */
    pthread_t th;
    if (pthread_create(&th, NULL, removal_watch_thread, NULL) == 0) pthread_detach(th);

    static const size_t watched[] = { STATSD_IDX, TOMB_IDX, DEVBC_IDX };
    for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); i++)
        if (pthread_create(&th, NULL, prop_watch_thread, (void *)(uintptr_t)watched[i]) == 0)
            pthread_detach(th);

    const prop_info *bpi;
    while (!(bpi = __system_property_find(TARGETS[BOOT_IDX].name))) sleep(1);
    watch_property(BOOT_IDX, bpi);
}
