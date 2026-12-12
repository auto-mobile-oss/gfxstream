// Preloaded into the server: counts what its libraries ask libc for, by call site, while vkbench
// runs a workload (COUNT_DIR/ctl and /ack: perf record's --control protocol). "disable" writes
// COUNT_DIR/sites, a line per site: function, calls, bytes, return address within the library, its
// path. Calls that libc makes to itself, and calls the compiler turned into inline code, don't show.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define SITE __builtin_return_address(0)

void* __libc_malloc(size_t);
void* __libc_calloc(size_t, size_t);
void* __libc_realloc(void*, size_t);

enum { MALLOC, CALLOC, REALLOC, MEMCPY, MEMMOVE, MEMSET, YIELD, MMAP, MUNMAP, KINDS };
static const char* const names[KINDS] = {"malloc", "calloc", "realloc", "memcpy", "memmove",
                                         "memset", "sched_yield", "mmap", "munmap"};

enum { SITES = 1 << 14 };
static struct {
    _Atomic uintptr_t key;  // return address * KINDS + function
    _Atomic uint64_t calls, bytes;
} sites[SITES];
static atomic_bool counting;
static _Atomic uint64_t dropped;

static void record(int kind, void* site, size_t bytes) {
    if (!atomic_load_explicit(&counting, memory_order_relaxed)) return;
    uintptr_t key = (uintptr_t)site * KINDS + (uintptr_t)kind;
    size_t slot = (size_t)((key * 0x9e3779b97f4a7c15u) >> 50);
    for (int probe = 0; probe < 64; probe++, slot = (slot + 1) % SITES) {
        uintptr_t found = atomic_load_explicit(&sites[slot].key, memory_order_relaxed);
        if (!found && atomic_compare_exchange_strong(&sites[slot].key, &found, key)) found = key;
        if (found != key) continue;
        atomic_fetch_add_explicit(&sites[slot].calls, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&sites[slot].bytes, bytes, memory_order_relaxed);
        return;
    }
    atomic_fetch_add_explicit(&dropped, 1, memory_order_relaxed);
}

static void* (*real_memcpy)(void*, const void*, size_t);
static void* (*real_memmove)(void*, const void*, size_t);
static void* (*real_memset)(void*, int, size_t);
static int (*real_yield)(void);
static void* (*real_mmap)(void*, size_t, int, int, int, off_t);
static int (*real_munmap)(void*, size_t);

static void resolve(void) {
    *(void**)&real_yield = dlsym(RTLD_NEXT, "sched_yield");
    *(void**)&real_mmap = dlsym(RTLD_NEXT, "mmap");
    *(void**)&real_munmap = dlsym(RTLD_NEXT, "munmap");
    *(void**)&real_memmove = dlsym(RTLD_NEXT, "memmove");
    *(void**)&real_memset = dlsym(RTLD_NEXT, "memset");
    *(void**)&real_memcpy = dlsym(RTLD_NEXT, "memcpy");
}

// For calls before the constructor has run; volatile, or the compiler makes the loop a memcpy call.
static void* copy(void* to, const void* from, size_t size) {
    if (real_memmove) return real_memmove(to, from, size);
    volatile unsigned char* t = to;
    const volatile unsigned char* f = from;
    if ((uintptr_t)t < (uintptr_t)f) {
        for (size_t i = 0; i < size; i++) t[i] = f[i];
    } else {
        for (size_t i = size; i-- > 0;) t[i] = f[i];
    }
    return to;
}

static void* fill(void* to, int value, size_t size) {
    if (real_memset) return real_memset(to, value, size);
    volatile unsigned char* t = to;
    for (size_t i = 0; i < size; i++) t[i] = (unsigned char)value;
    return to;
}

EXPORT void* memcpy(void* to, const void* from, size_t size) {
    record(MEMCPY, SITE, size);
    return real_memcpy ? real_memcpy(to, from, size) : copy(to, from, size);
}
EXPORT void* __memcpy_chk(void* to, const void* from, size_t size, size_t room) {
    if (size > room) abort();
    record(MEMCPY, SITE, size);
    return real_memcpy ? real_memcpy(to, from, size) : copy(to, from, size);
}
EXPORT void* memmove(void* to, const void* from, size_t size) {
    record(MEMMOVE, SITE, size);
    return copy(to, from, size);
}
EXPORT void* __memmove_chk(void* to, const void* from, size_t size, size_t room) {
    if (size > room) abort();
    record(MEMMOVE, SITE, size);
    return copy(to, from, size);
}
EXPORT void* memset(void* to, int value, size_t size) {
    record(MEMSET, SITE, size);
    return fill(to, value, size);
}
EXPORT void* __memset_chk(void* to, int value, size_t size, size_t room) {
    if (size > room) abort();
    record(MEMSET, SITE, size);
    return fill(to, value, size);
}

EXPORT void* malloc(size_t size) {
    record(MALLOC, SITE, size);
    return __libc_malloc(size);
}
EXPORT void* calloc(size_t count, size_t size) {
    record(CALLOC, SITE, count * size);
    return __libc_calloc(count, size);
}
EXPORT void* realloc(void* old, size_t size) {
    record(REALLOC, SITE, size);
    return __libc_realloc(old, size);
}
// operator new and new[]: libstdc++ would be the caller of malloc otherwise.
static void* new_at(void* site, size_t size) {
    record(MALLOC, site, size);
    void* memory = __libc_malloc(size ? size : 1);
    if (!memory) abort();
    return memory;
}
EXPORT void* _Znwm(size_t size) { return new_at(SITE, size); }
EXPORT void* _Znam(size_t size) { return new_at(SITE, size); }

EXPORT int sched_yield(void) {
    record(YIELD, SITE, 0);
    if (!real_yield) resolve();
    return real_yield();
}
EXPORT void* mmap(void* at, size_t size, int protection, int flags, int fd, off_t offset) {
    record(MMAP, SITE, size);
    if (!real_mmap) resolve();
    return real_mmap(at, size, protection, flags, fd, offset);
}
EXPORT void* mmap64(void* at, size_t size, int protection, int flags, int fd, off_t offset) {
    record(MMAP, SITE, size);
    if (!real_mmap) resolve();
    return real_mmap(at, size, protection, flags, fd, offset);
}
EXPORT int munmap(void* at, size_t size) {
    record(MUNMAP, SITE, size);
    if (!real_munmap) resolve();
    return real_munmap(at, size);
}

static const char* dir;

static void write_sites(void) {
    char path[4096];
    snprintf(path, sizeof path, "%s/sites", dir);
    FILE* out = fopen(path, "w");
    if (!out) return;
    for (size_t i = 0; i < SITES; i++) {
        uintptr_t key = atomic_load(&sites[i].key);
        if (!key) continue;
        void* address = (void*)(key / KINDS);
        Dl_info info = {0};
        int known = dladdr(address, &info) && info.dli_fname;
        fprintf(out, "%s %llu %llu %llx %s\n", names[key % KINDS],
                (unsigned long long)atomic_load(&sites[i].calls),
                (unsigned long long)atomic_load(&sites[i].bytes),
                (unsigned long long)((uintptr_t)address - (known ? (uintptr_t)info.dli_fbase : 0)),
                known ? info.dli_fname : "?");
    }
    if (atomic_load(&dropped)) fprintf(out, "dropped %llu 0 0 ?\n", (unsigned long long)dropped);
    fclose(out);
}

static void* serve(void* unused) {
    (void)unused;
    char path[4096], command[64];
    snprintf(path, sizeof path, "%s/ctl", dir);
    int control = open(path, O_RDWR | O_CLOEXEC);
    snprintf(path, sizeof path, "%s/ack", dir);
    int ack = open(path, O_RDWR | O_CLOEXEC);
    ssize_t size;
    while (control >= 0 && ack >= 0 && (size = read(control, command, sizeof command)) > 0) {
        if (command[0] == 'e') {
            atomic_store(&counting, 1);
        } else {
            atomic_store(&counting, 0);
            write_sites();
        }
        if (write(ack, "ack\n", 4) != 4) break;
    }
    return NULL;
}

__attribute__((constructor)) static void start(void) {
    resolve();
    dir = getenv("COUNT_DIR");
    // taskset, which starts the server, has this preloaded too.
    if (!dir || strcmp(program_invocation_short_name, "kumquat")) return;
    pthread_t thread;
    if (pthread_create(&thread, NULL, serve, NULL)) abort();
}
