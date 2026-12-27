// Read-only ext4 space scanner: reads the inode tables and directory blocks straight from the partition.
// Usage: extscan <partition> <mount point> [MB], see README.md
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define THREADS 32
#define GIB 1073741824.0
static unsigned long long BIG = 1ull << 30; // items below this are not listed one by one

typedef struct { uint64_t block; uint32_t count, ino; } Run;
typedef struct { uint32_t ino; uint8_t map[60]; int extents; } Dir;

static int fd;
static uint32_t bs, groups, perGroup, inodeSize, inodeCount, descSize;
static uint64_t blockCount;
static uint8_t *descs;
static uint64_t *bytes;   // allocated bytes per inode
static uint64_t *total;   // directories: everything below them
static uint32_t *parent;
static char **names;
static uint8_t *kind;     // 1 file, 2 directory, 3 deleted but still open
static Dir *dirs; static size_t dirCount, dirCap;
static Run *runs; static size_t runCount, runCap;
static size_t nextJob;
static uint64_t skipped;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct timespec t0;

static uint16_t r16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void die(const char *m) { perror(m); exit(1); }
static void *need(void *p) { if (!p) die("alloc"); return p; }
static double secs(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
}
static void readAt(void *buf, size_t len, uint64_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, (char *)buf + done, len - done, off + done);
        if (n <= 0) die("pread");
        done += n;
    }
}
static void skip(void) { __atomic_add_fetch(&skipped, 1, __ATOMIC_RELAXED); }

static void addDir(uint32_t ino, const uint8_t *map, int extents) {
    pthread_mutex_lock(&lock);
    if (dirCount == dirCap) { dirCap = dirCap ? dirCap * 2 : 65536; dirs = need(realloc(dirs, dirCap * sizeof *dirs)); }
    Dir *d = &dirs[dirCount++];
    d->ino = ino; d->extents = extents; memcpy(d->map, map, 60);
    pthread_mutex_unlock(&lock);
}
static void addRun(uint64_t block, uint32_t count, uint32_t ino) {
    if (!block || block + count > blockCount) { skip(); return; }
    pthread_mutex_lock(&lock);
    while (count) {
        uint32_t n = count > 256 ? 256 : count;
        if (runCount == runCap) { runCap = runCap ? runCap * 2 : 65536; runs = need(realloc(runs, runCap * sizeof *runs)); }
        runs[runCount++] = (Run){ block, n, ino };
        block += n; count -= n;
    }
    pthread_mutex_unlock(&lock);
}

static void *inodeWorker(void *arg) {
    (void)arg;
    uint8_t *buf = need(malloc((size_t)perGroup * inodeSize));
    for (;;) {
        size_t g = __atomic_fetch_add(&nextJob, 1, __ATOMIC_RELAXED);
        if (g >= groups) break;
        const uint8_t *d = descs + g * descSize;
        if (r16(d + 0x12) & 1) continue; // no inodes ever used in this group
        uint64_t table = r32(d + 8);
        uint32_t unused = r16(d + 0x1C);
        if (descSize >= 64) { table |= (uint64_t)r32(d + 0x28) << 32; unused |= (uint32_t)r16(d + 0x32) << 16; }
        if (unused >= perGroup) continue;
        uint32_t used = perGroup - unused;
        readAt(buf, (size_t)used * inodeSize, table * bs);
        for (uint32_t i = 0; i < used; i++) {
            uint32_t ino = g * perGroup + i + 1;
            const uint8_t *n = buf + (size_t)i * inodeSize;
            uint32_t mode = r16(n), links = r16(n + 0x1A), flags = r32(n + 0x20);
            if (!mode) continue;
            uint64_t blocks = r32(n + 0x1C) | ((uint64_t)r16(n + 0x74) << 32);
            uint64_t size = blocks * ((flags & 0x40000) ? bs : 512);
            if (!links && !blocks) continue;
            bytes[ino] = size;
            kind[ino] = links ? 1 : 3;
            if (links && (mode & 0xF000) == 0x4000) {
                kind[ino] = 2;
                if (flags & 0x10000000) skip(); // directory stored inside its inode
                else addDir(ino, n + 0x28, (flags & 0x80000) != 0);
            }
        }
    }
    free(buf);
    return NULL;
}

static void extentNode(const uint8_t *node, uint32_t room, uint32_t ino, int level) {
    uint32_t entries = r16(node + 2), depth = r16(node + 6);
    if (r16(node) != 0xF30A || level > 5 || 12 + entries * 12 > room) { skip(); return; }
    for (uint32_t i = 0; i < entries; i++) {
        const uint8_t *e = node + 12 + i * 12;
        if (!depth) {
            uint32_t len = r16(e + 4);
            if (len > 32768) len -= 32768;
            addRun(r32(e + 8) | ((uint64_t)r16(e + 6) << 32), len, ino);
        } else {
            uint64_t child = r32(e + 4) | ((uint64_t)r16(e + 8) << 32);
            if (child >= blockCount) { skip(); continue; }
            uint8_t *buf = need(malloc(bs));
            readAt(buf, bs, child * bs);
            extentNode(buf, bs, ino, level + 1);
            free(buf);
        }
    }
}
static void *mapWorker(void *arg) {
    (void)arg;
    for (;;) {
        size_t i = __atomic_fetch_add(&nextJob, 1, __ATOMIC_RELAXED);
        if (i >= dirCount) return NULL;
        if (dirs[i].extents) { extentNode(dirs[i].map, 60, dirs[i].ino, 0); continue; }
        for (int b = 0; b < 12; b++) if (r32(dirs[i].map + b * 4)) addRun(r32(dirs[i].map + b * 4), 1, dirs[i].ino);
        if (r32(dirs[i].map + 48)) skip();
    }
}

static void *entryWorker(void *arg) {
    (void)arg;
    uint8_t *buf = need(malloc((size_t)256 * bs));
    for (;;) {
        size_t i = __atomic_fetch_add(&nextJob, 1, __ATOMIC_RELAXED);
        if (i >= runCount) break;
        Run r = runs[i];
        readAt(buf, (size_t)r.count * bs, r.block * bs);
        for (uint32_t b = 0; b < r.count; b++) {
            const uint8_t *p = buf + (size_t)b * bs;
            for (uint32_t at = 0; at + 8 <= bs;) {
                uint32_t ino = r32(p + at), rec = r16(p + at + 4), len = p[at + 6];
                if (rec < 8 || at + rec > bs) break;
                const char *s = (const char *)p + at + 8;
                int dot = (len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.');
                if (ino && ino <= inodeCount && len && 8 + len <= rec && !dot) {
                    uint32_t none = 0; // a hard-linked file is counted once, under the first name found
                    if (__atomic_compare_exchange_n(&parent[ino], &none, r.ino, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)
                        && (kind[ino] == 2 || bytes[ino] >= BIG)) names[ino] = need(strndup(s, len));
                }
                at += rec;
            }
        }
    }
    free(buf);
    return NULL;
}

static void parallel(void *(*fn)(void *)) {
    pthread_t t[THREADS];
    nextJob = 0;
    for (int i = 0; i < THREADS; i++) if (pthread_create(&t[i], NULL, fn, NULL)) die("pthread_create");
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
}
static int byBlock(const void *a, const void *b) {
    uint64_t x = ((const Run *)a)->block, y = ((const Run *)b)->block;
    return x < y ? -1 : x > y;
}
static uint64_t weight(uint32_t ino) { return kind[ino] == 2 ? total[ino] : bytes[ino]; }
static int byWeight(const void *a, const void *b) {
    uint64_t x = weight(*(const uint32_t *)a), y = weight(*(const uint32_t *)b);
    return x > y ? -1 : x < y;
}
static uint32_t *big; static size_t bigCount;
static void tree(uint32_t ino, int depth) {
    printf("%8.1fG  %*s%s%s\n", weight(ino) / GIB, depth * 3, "", names[ino] ? names[ino] : "?", kind[ino] == 2 && ino != 2 ? "/" : "");
    if (kind[ino] != 2 || depth >= 6) return;
    for (size_t i = 0; i < bigCount; i++) if (parent[big[i]] == ino && big[i] != ino) tree(big[i], depth + 1);
}

// [name, bytes] for a file, [name, bytes, [children]] for a folder, biggest first
static void json(uint32_t ino) {
    printf("[\"");
    for (const uint8_t *s = (const uint8_t *)(names[ino] ? names[ino] : "?"); *s; s++) {
        if (*s == '"' || *s == '\\') printf("\\%c", *s);
        else if (*s < 32) printf("\\u%04x", *s);
        else putchar(*s);
    }
    printf("\",%llu", (unsigned long long)weight(ino));
    if (kind[ino] == 2) {
        int first = 1;
        printf(",[");
        for (size_t i = 0; i < bigCount; i++) if (parent[big[i]] == ino && big[i] != ino) {
            if (!first) putchar(',');
            first = 0;
            json(big[i]);
        }
        putchar(']');
    }
    putchar(']');
}

int main(int argc, char **argv) {
    if (argc < 3 || argc > 5) { fprintf(stderr, "usage: extscan <partition> <mount point> [MB: print JSON of everything at least this big] [file to write the JSON to]\n"); return 1; }
    if (argc >= 4) {
        BIG = strtoull(argv[3], NULL, 10) << 20;
        if (!BIG) { fprintf(stderr, "bad size\n"); return 1; }
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    fd = open(argv[1], O_RDONLY);
    if (fd < 0) die(argv[1]);
    uint8_t sb[1024];
    readAt(sb, 1024, 1024);
    if (r16(sb + 0x38) != 0xEF53) { fprintf(stderr, "not ext4\n"); return 1; }
    uint32_t incompat = r32(sb + 0x60);
    if (incompat & 0x10) { fprintf(stderr, "meta_bg layout not supported\n"); return 1; }
    inodeCount = r32(sb); perGroup = r32(sb + 0x28); inodeSize = r16(sb + 0x58);
    bs = 1024u << r32(sb + 0x18);
    blockCount = r32(sb + 4) | ((incompat & 0x80) ? (uint64_t)r32(sb + 0x150) << 32 : 0);
    descSize = (incompat & 0x80) ? r16(sb + 0xFE) : 32;
    groups = (inodeCount + perGroup - 1) / perGroup;
    descs = need(malloc((size_t)groups * descSize));
    readAt(descs, (size_t)groups * descSize, (uint64_t)(r32(sb + 0x14) + 1) * bs);
    size_t n = (size_t)inodeCount + 1;
    bytes = need(calloc(n, 8)); total = need(calloc(n, 8)); parent = need(calloc(n, 4));
    names = need(calloc(n, sizeof *names)); kind = need(calloc(n, 1));

    parallel(inodeWorker);
    fprintf(stderr, "inode tables read: %.1fs, %zu folders\n", secs(), dirCount);
    parallel(mapWorker);
    qsort(runs, runCount, sizeof *runs, byBlock);
    parallel(entryWorker);
    fprintf(stderr, "folder contents read: %.1fs\n", secs());

    uint64_t all = 0, open_ = 0, lost = 0, system_ = 0, count = 0;
    for (uint32_t i = 1; i <= inodeCount; i++) {
        if (!kind[i]) continue;
        count++; all += bytes[i];
        if (kind[i] == 3) { open_ += bytes[i]; continue; }
        if (i < 11 && i != 2) { system_ += bytes[i]; continue; }
        uint32_t at = kind[i] == 2 ? i : parent[i];
        int hops = 0;
        while (at && at != 2 && hops++ < 4096) { total[at] += bytes[i]; at = parent[at]; }
        if (at == 2) total[2] += bytes[i]; else lost += bytes[i];
    }
    free(names[2]); names[2] = need(strdup(argv[2]));
    for (uint32_t i = 1; i <= inodeCount; i++) if ((kind[i] == 1 || kind[i] == 2) && weight(i) >= BIG) bigCount++;
    big = need(malloc((bigCount + 1) * sizeof *big));
    size_t k = 0;
    for (uint32_t i = 1; i <= inodeCount; i++) if ((kind[i] == 1 || kind[i] == 2) && weight(i) >= BIG) big[k++] = i;
    qsort(big, bigCount, sizeof *big, byWeight);
    fprintf(stderr, "%s: %.1fG in %lu inodes | deleted but still open %.1fG | journal/system %.1fG | no path found %.1fG | %lu odd structures skipped | %.1fs\n",
        argv[1], all / GIB, (unsigned long)count, open_ / GIB, system_ / GIB, lost / GIB, (unsigned long)skipped, secs());
    if (argc < 5) {
        if (argc == 4) json(2); else tree(2, 0);
        return 0;
    }
    // Written beside the file and then renamed, so that the page never reads half a scan.
    char *part;
    if (asprintf(&part, "%s.part", argv[4]) < 0) die("alloc");
    if (!freopen(part, "w", stdout)) die(part);
    json(2);
    if (ferror(stdout) || fclose(stdout)) die(part);
    if (rename(part, argv[4])) die(argv[4]);
    fprintf(stderr, "written: %s\n", argv[4]);
    return 0;
}
