/* Uses the replay window from C, through nothing but its header.
 *
 *     host FILE.trace [N]    does what a trace says and prints what came back, a line for each. With N,
 *                            packets that come one after another go in up to N to a call
 *     host                   does what no program should, and prints the statuses
 *
 * The lines for a trace are the ones `trace.calx` gives, so a trace can be done here and in Calx and
 * the two texts compared.
 */
#define _CRT_SECURE_NO_WARNINGS /* `fopen` and `sscanf` are standard C */
#ifndef _WIN32
#define _DEFAULT_SOURCE 1 /* MAP_ANON, which plain C has not */
#endif
#include "replay.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#define MOST_SAVES 100000
#define MOST_BYTES (1 << 20)
#define MOST_ITEMS 256

static uint64_t saves[MOST_SAVES];
static size_t save_count;
static uint8_t bytes[MOST_BYTES];

/* Packets that wait for the call that adds them, with their bytes in the first `used` of `bytes`. */
static replay_item items[MOST_ITEMS];
static uint32_t item_count, batch = 1;
static size_t used;

static void on_panic(void* ctx, const calx_panic* p) {
    (void)ctx;
    printf("panic: %s at %s\n", p->message, p->location);
}

/* Writes the bytes of a packet, which follow from its number, as far as there's room. Gives how many. */
static size_t fill(const replay_packet* p, uint8_t* to, size_t room) {
    size_t i;
    for (i = 0; i < p->size && i < room; i++) to[i] = (uint8_t)(p->id * 31 + (uint64_t)i * 7);
    return i;
}

/* FNV-1a, to know bytes by. */
static uint32_t mark(uint32_t size) {
    uint32_t h = 2166136261u, i;
    for (i = 0; i < size; i++) h = (h ^ bytes[i]) * 16777619u;
    return h;
}

/* The number of the save that was opened before `n` others. */
static uint64_t number(int64_t n) {
    return n >= 0 && (uint64_t)n < save_count ? saves[save_count - 1 - (size_t)n] : (uint64_t)n;
}

/* Adds the packets that wait: one with a call of its own, or all of them with one call. */
static void push_waiting(uint64_t window) {
    int32_t statuses[MOST_ITEMS], status, first = 0;
    uint32_t i;
    if (!item_count) return;
    if (batch == 1) {
        status = statuses[0] = replay_push(window, &items[0].packet, items[0].bytes, items[0].size);
    } else {
        status = replay_push_all(window, items, item_count, statuses);
    }
    for (i = 0; i < item_count; i++) {
        printf("push %d\n", statuses[i]);
        if (!first) first = statuses[i];
    }
    if (status != first) printf("the call gave %d\n", status);
    item_count = 0;
    used = 0;
}

static int trace(const char* path) {
    char row[512], name[16];
    int64_t n[8];
    uint64_t window = 0;
    uint32_t tracks = 0, t;
    int status;
    replay_counts c;
    FILE* f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "can't read %s\n", path);
        return 2;
    }
    while (fgets(row, sizeof row, f)) {
        memset(n, 0, sizeof n);
        if (sscanf(row, "%15s %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64 " %" SCNd64, name, &n[0],
                   &n[1], &n[2], &n[3], &n[4], &n[5], &n[6]) < 1) {
            continue;
        }
        if (strcmp(name, "push") && name[0] != '#') push_waiting(window);
        if (!strcmp(name, "window")) {
            replay_config config;
            memset(&config, 0, sizeof config);
            config.struct_size = sizeof config;
            config.packets = (uint64_t)n[0];
            config.bytes = (uint64_t)n[1];
            config.keep = n[2];
            config.tolerance = n[3];
            config.tracks = tracks = (uint32_t)n[4];
            config.saves = (uint32_t)n[5];
            status = replay_window_new(&config, &window);
            if (status) {
                printf("window %d\n", status);
                fclose(f);
                return 1;
            }
        } else if (!strcmp(name, "push")) {
            replay_packet p;
            replay_item* item;
            memset(&p, 0, sizeof p);
            p.id = (uint64_t)n[0];
            p.pts = n[1];
            p.dts = n[2];
            p.duration = n[3];
            p.size = (uint32_t)n[4];
            p.track = (uint8_t)n[5];
            p.flags = (uint8_t)n[6];
            if (p.size > sizeof bytes - used) push_waiting(window);
            item = &items[item_count++];
            item->packet = p;
            item->bytes = bytes + used;
            item->size = fill(&p, bytes + used, sizeof bytes - used);
            used += item->size;
            if (item_count == batch) push_waiting(window);
        } else if (!strcmp(name, "cut")) {
            status = replay_cut(window);
            if (status) printf("cut %d\n", status);
            else printf("cut\n");
        } else if (!strcmp(name, "stop")) {
            status = replay_stop(window);
            if (status) printf("stop %d\n", status);
            else printf("stop\n");
        } else if (!strcmp(name, "open")) {
            replay_selection s;
            uint64_t save = 0;
            status = replay_save_open(window, n[0], &save, &s);
            if (status) {
                printf("open %d\n", status);
                continue;
            }
            if (save_count < MOST_SAVES) saves[save_count++] = save;
            printf("open 0 %" PRIu64 " %" PRId64 " %" PRId64 " %" PRId64 " %" PRIu32 " %" PRIu64 " %" PRIu32 " %" PRIu32, save,
                   s.start, s.from, s.end, s.packets, s.bytes, s.epoch, s.flags);
            for (t = 0; t < tracks; t++) {
                printf(" %" PRIu32 " %" PRIu32 " %" PRId64, s.tracks[t].packets, s.tracks[t].gaps, s.tracks[t].missing);
            }
            printf("\n");
        } else if (!strcmp(name, "read")) {
            replay_packet p;
            memset(bytes, 0xee, sizeof bytes);
            status = replay_save_read(window, number(n[0]), &p, bytes, sizeof bytes);
            if (status) {
                printf("read %d\n", status);
                continue;
            }
            printf("read 0 %" PRIu64 " %" PRId64 " %" PRId64 " %" PRId64 " %" PRIu32 " %u %u %" PRIu32 "\n", p.id, p.pts, p.dts,
                   p.duration, p.size, p.track, p.flags, mark(p.size));
        } else if (!strcmp(name, "close")) {
            printf("close %d\n", replay_save_close(window, number(n[0])));
        }
    }
    fclose(f);
    push_waiting(window);
    status = replay_window_counts(window, &c);
    printf("counts %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", c.kept, c.let_go, c.full, c.undecodable,
           c.refused);
    return status || replay_window_free(window);
}

/* A config as a program built for a newer library has it, with a field this one doesn't know. */
typedef struct {
    replay_config known;
    uint64_t newer;
} newer_config;

/* Says one status at a time, since C may call the arguments of one `printf` in any order. */
static void say(const char* what, int status) {
    printf("%s: %d\n", what, status);
}

/* Where memory ends: what comes before can be used, and a program that reads on crashes. */
static uint8_t* end_of_memory(void) {
    uint8_t* two;
    size_t page;
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    page = info.dwPageSize;
    two = (uint8_t*)VirtualAlloc(NULL, 2 * page, MEM_RESERVE, PAGE_NOACCESS);
    if (!two || !VirtualAlloc(two, page, MEM_COMMIT, PAGE_READWRITE)) exit(4);
#else
    page = (size_t)sysconf(_SC_PAGESIZE);
    two = (uint8_t*)mmap(NULL, 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (two == (uint8_t*)MAP_FAILED || mprotect(two, page, PROT_READ | PROT_WRITE)) exit(4);
#endif
    return two + page;
}

static void say_all(const char* what, int status, const int32_t* statuses, uint32_t count) {
    uint32_t i;
    printf("%s: %d, each", what, status);
    for (i = 0; i < count; i++) printf(" %d", statuses[i]);
    printf("\n");
}

/* What `replay_push_all` says of packets that are right and packets that aren't. */
static void batches(const replay_config* one_track, uint8_t* end) {
    static const uint8_t tracks[8] = {0, 1, 1, 0, 0, 0, 1, 0};
    static const uint8_t flags[8] = {1, 1, 1, 0, 0, 0, 1, 1};
    static const int64_t times[8] = {0, 0, 0, 1, 2, 3, 1, 4};
    replay_config config = *one_track;
    replay_item all[8];
    replay_counts c;
    int32_t statuses[8];
    uint64_t window = 0;
    int i, status;
    config.tracks = 2;
    config.packets = 8;
    say("a window for batches", replay_window_new(&config, &window));
    memset(all, 0, sizeof all);
    for (i = 0; i < 8; i++) {
        all[i].packet.id = (uint64_t)i;
        all[i].packet.pts = all[i].packet.dts = times[i];
        all[i].packet.duration = 1;
        all[i].packet.size = 4;
        all[i].packet.track = tracks[i];
        all[i].packet.flags = flags[i];
        all[i].bytes = bytes;
        all[i].size = 4;
    }
    /* The third is sound that's late, which nothing needs. Of the fifth, a frame, only 3 bytes came, so
     * the sixth can't be decoded, and the sound and the keyframe after it are as good as ever. */
    all[4].bytes = end - 3;
    all[4].size = 3;
    status = replay_push_all(window, all, 8, statuses);
    say_all("two of eight are wrong", status, statuses, 8);
    say("counts", replay_window_counts(window, &c));
    printf("kept %d, refused %d, undecodable %d\n", (int)c.kept, (int)c.refused, (int)c.undecodable);

    for (i = 0; i < 2; i++) all[i].packet.pts = all[i].packet.dts = 5 + i;
    all[0].packet.track = all[1].packet.track = 1;
    all[0].bytes = NULL;
    status = replay_push_all(window, all, 2, statuses);
    say_all("no bytes, then right", status, statuses, 2);
    all[0].packet.pts = all[0].packet.dts = 7;
    all[0].bytes = bytes;
    status = replay_push_all(window, all, 1, statuses);
    say_all("one that's right", status, statuses, 1);
    status = replay_push_all(window, NULL, 2, statuses);
    say_all("no packets", status, statuses, 2);
    say("no place for the statuses", replay_push_all(window, all, 2, NULL));
    say("none at all", replay_push_all(window, NULL, 0, NULL));
    say("free it", replay_window_free(window));
    status = replay_push_all(window, all, 2, statuses);
    say_all("to one that was freed", status, statuses, 2);
}

static void misuse(void) {
    replay_config config;
    newer_config newer;
    replay_packet p, out;
    replay_selection s;
    replay_counts c;
    uint64_t window = 0, other = 0, save = 0, i;
    uint8_t* end = end_of_memory();
    memset(&config, 0, sizeof config);
    memset(&p, 0, sizeof p);
    config.struct_size = sizeof config;
    config.packets = 4;
    config.bytes = 64;
    config.keep = 100;
    config.tracks = 1;
    config.saves = 1;
    p.duration = 1;
    p.size = 8;
    p.flags = 1;

    say("not started", replay_window_new(&config, &window));
    say("another version", replay_start(2));
    say("start", replay_start(1));
    say("start again", replay_start(1));
    say("no config", replay_window_new(NULL, &window));
    say("no place for the number", replay_window_new(&config, NULL));
    config.struct_size = 8;
    say("struct too small", replay_window_new(&config, &window));
    config.struct_size = offsetof(replay_config, reserved);
    say("struct without its last field", replay_window_new(&config, &window));
    config.struct_size = sizeof config;
    config.packets = 0;
    say("no packets", replay_window_new(&config, &window));
    config.packets = UINT64_MAX;
    say("too many packets", replay_window_new(&config, &window));
    config.packets = 4;
    memset(&newer, 0, sizeof newer);
    newer.known = config;
    newer.known.struct_size = sizeof newer;
    newer.newer = 5;
    say("newer struct", replay_window_new(&newer.known, &other));
    say("free", replay_window_free(other));
    say("free again", replay_window_free(other));
    say("free what never was", replay_window_free(12345));

    /* What comes after a struct isn't its own, so a library that knows more fields doesn't look there. */
    newer.known.struct_size = sizeof config;
    newer.newer = UINT64_MAX;
    say("something else after the struct", replay_window_new(&newer.known, &other));
    replay_window_free(other);
    memcpy(end - sizeof config, &config, sizeof config);
    say("nothing after the struct", replay_window_new((replay_config*)(void*)(end - sizeof config), &other));
    replay_window_free(other);

    say("new", replay_window_new(&config, &window));
    say("has the old number", window == other);
    say("open while empty", replay_save_open(window, 10, &save, &s));
    say("push nothing", replay_push(window, NULL, bytes, 8));
    say("push without bytes", replay_push(window, &p, NULL, 8));
    say("push 3 of its 8 bytes", replay_push(window, &p, end - 3, 3));
    say("push 9 of its 8 bytes", replay_push(window, &p, bytes, 9));
    say("push", replay_push(window, &p, bytes, 8));
    say("open without a number", replay_save_open(window, 10, NULL, &s));
    say("open without a selection", replay_save_open(window, 10, &save, NULL));
    say("open", replay_save_open(window, 10, &save, &s));
    say("open another", replay_save_open(window, 10, &other, &s));
    memset(&out, 0, sizeof out);
    memset(bytes, 0xee, 16);
    say("read into 7 bytes", replay_save_read(window, save, &out, bytes, 7));
    say("bytes it needs", (int)out.size);
    say("bytes it wrote", bytes[0] != 0xee || bytes[6] != 0xee);
    say("read into 8", replay_save_read(window, save, &out, bytes, 8));
    say("wrote past them", bytes[8] != 0xee);
    say("read after the last", replay_save_read(window, save, &out, bytes, 8));
    say("close", replay_save_close(window, save));
    say("close again", replay_save_close(window, save));
    say("close what never was", replay_save_close(window, 99));
    say("counts to nowhere", replay_window_counts(window, NULL));
    say("counts", replay_window_counts(window, &c));

    /* A frame whose bytes are missing is as lost as one that's cut short. */
    p.flags = 0;
    p.pts = p.dts = 1;
    say("push a frame without bytes", replay_push(window, &p, NULL, 8));
    p.pts = p.dts = 2;
    say("push the next one", replay_push(window, &p, bytes, 8));
    p.flags = 1;
    say("push a keyframe", replay_push(window, &p, bytes, 8));

    batches(&config, end);

    /* All the windows there can be, then all of them given back at once. */
    for (i = 0; replay_window_new(&config, &other) == 0; i++) {
    }
    say("more windows", (int)i);
    say("one too many", replay_window_new(&config, &other));
    say("end", replay_end());
    say("push after the end", replay_push(window, &p, bytes, 8));
}

int main(int argc, char** argv) {
    int status = 0;
    calx_on_panic(on_panic, NULL);
    calx_init();
    if (argc > 1) {
        if (argc > 2) batch = (uint32_t)strtoul(argv[2], NULL, 10);
        if (batch < 1 || batch > MOST_ITEMS || replay_start(1)) return 3;
        status = trace(argv[1]);
        replay_end();
    } else {
        misuse();
    }
    return calx_shutdown() || status;
}
