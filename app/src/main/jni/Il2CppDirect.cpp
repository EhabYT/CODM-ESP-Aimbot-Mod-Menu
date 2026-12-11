#include "Il2CppDirect.h"

#include <cstdio>
#include <cstring>
#include <cinttypes>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <elf.h>
#include <android/log.h>
#include <algorithm>
#include <vector>
#include <chrono>
#include <mutex>
#include <set>
#include <atomic>
#include <cerrno>

#define DIR_TAG "Chitoge-Il2CppDirect"
#define DLOGI(...) __android_log_print(ANDROID_LOG_INFO, DIR_TAG, __VA_ARGS__)
#define DLOGE(...) __android_log_print(ANDROID_LOG_ERROR, DIR_TAG, __VA_ARGS__)

thread_local sigjmp_buf Il2CppDirect::s_guardBuf;
thread_local volatile sig_atomic_t Il2CppDirect::s_guardActive;

namespace {

// ---------------------------------------------------------------------------------------------- //
// One-shot messages. The resolve loop repeats every five seconds; the reason a
// lookup failed has to stay visible in the log without flooding it.
// ---------------------------------------------------------------------------------------------- //
std::mutex g_onceMu;
std::set<std::string> g_once;

bool Once(const std::string &key) {
    std::lock_guard<std::mutex> lk(g_onceMu);
    return g_once.insert(key).second;
}

// ---------------------------------------------------------------------------------------------- //
// Readable ranges of this process: no pointer is dereferenced before it was
// proven to be mapped.
// ---------------------------------------------------------------------------------------------- //
struct MapRange {
    uintptr_t start, end;
    bool exec;
    bool write;
    // Backing file of the range (empty for anonymous memory): only used by
    // the diagnostics of the class scan.
    char path[192];
};

std::vector<MapRange> g_ranges;

// Mapping bounds that have faulted on a CPU read: /proc/self/maps says
// "rw" for GPU buffers and some shared memory, but reading them from the CPU
// raises SIGSEGV all the same. A guarded scan that touches such a mapping
// faults once per pass - and every one of those faults has to travel through
// whatever signal handler happens to be installed (the game's crash SDK
// swallows signals and re-executes the faulting instruction forever). The
// range is therefore poisoned after its FIRST fault and every later scan
// skips it: faults during scans drop to once per mapping per process.
//
// The table is lock free on purpose. It is read for every range of every
// scan and written from the fault branches, and the pthread mutex traffic of
// the old guard is exactly what the houdini translation layer wedged on: the
// observed fault storm sits in the unlock of this check (libnino
// std::mutex::unlock -> pthread_mutex_unlock, reported forever at the
// instruction after the call) and never returns, which kills the resolve
// thread at stage 8. A fixed table with an atomic count publishes entries
// with a release store and takes no pthread lock at all, so the scan loop
// and the fault branches contain no mutex operations to storm on.
struct SkipEntry {
    uintptr_t start, end;
};
constexpr int kMaxSkipRanges = 64;
SkipEntry g_skipRanges[kMaxSkipRanges];
std::atomic<int> g_skipCount{0};

void RefreshMaps() {
    g_ranges.clear();
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        uintptr_t start = 0, end = 0;
        char perms[8] = {0};
        char path[192] = {0};
        if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s %*s %*s %*s %191s", &start, &end, perms, path) < 3)
            continue;
        if (perms[0] != 'r') continue;
        g_ranges.push_back({start, end, perms[2] == 'x', perms[1] == 'w', ""});
        strncpy(g_ranges.back().path, path, sizeof(g_ranges.back().path) - 1);
    }
    fclose(f);
    // Sorted + merged: the lookup below is a binary search, the scan does
    // millions of lookups. Only ranges with the same permissions are merged:
    // a readable range that touches a writable one must not become writable,
    // and a data range must not become executable.
    std::sort(g_ranges.begin(), g_ranges.end(), [](const MapRange &a, const MapRange &b) {
        return a.start < b.start;
    });
    std::vector<MapRange> merged;
    for (const MapRange &r : g_ranges) {
        if (!merged.empty() && r.start <= merged.back().end &&
            r.exec == merged.back().exec && r.write == merged.back().write) {
            if (r.end > merged.back().end) {
                merged.back().end = r.end;
                if (!merged.back().path[0]) memcpy(merged.back().path, r.path, sizeof(r.path));
            }
            continue;
        }
        merged.push_back(r);
    }
    g_ranges.swap(merged);

    // Forget poisoned ranges that no longer exist: the identity of a mapping
    // is its exact bounds, so memory that is reused later (a grown or moved
    // heap region) becomes scannable again while the GPU mapping that really
    // faulted stays poisoned for the life of the process.
    // Compact the poisoned table: entries whose exact bounds no longer exist
    // in the maps are dropped in place (same single-writer context as every
    // other modification - the resolve thread).
    {
        int n = g_skipCount.load(std::memory_order_acquire);
        int w = 0;
        for (int i = 0; i < n; i++) {
            bool exists = false;
            for (const MapRange &r : g_ranges)
                if (r.start == g_skipRanges[i].start && r.end == g_skipRanges[i].end) {
                    exists = true;
                    break;
                }
            if (exists) g_skipRanges[w++] = g_skipRanges[i];
        }
        if (w != n) g_skipCount.store(w, std::memory_order_release);
    }
}

// Index of the range that contains the address, or -1.
inline int RangeIndex(uintptr_t a) {
    int lo = 0, hi = (int) g_ranges.size() - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        const MapRange &r = g_ranges[mid];
        if (a < r.start)
            hi = mid - 1;
        else if (a >= r.end)
            lo = mid + 1;
        else
            return mid;
    }
    return -1;
}

// Whether the whole range has already faulted on a read (see g_skipRanges).
// Acquire load against the release store of SkipRangeAt: no lock.
bool RangeSkipped(const MapRange &r) {
    int n = g_skipCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (g_skipRanges[i].start == r.start && g_skipRanges[i].end == r.end)
            return true;
    return false;
}

// Poisons the range that contains the faulting address. Runs in the
// sigsetjmp fault branches; with the lock-free table it takes no pthread
// mutex, so it is safe from that context no matter what the translation
// layer is doing.
void SkipRangeAt(uintptr_t faultAt) {
    int i = RangeIndex(faultAt);
    if (i < 0) return;
    const MapRange &r = g_ranges[i];
    int n = g_skipCount.load(std::memory_order_acquire);
    for (int j = 0; j < n; j++)
        if (g_skipRanges[j].start == r.start) return;
    if (n >= kMaxSkipRanges) return;
    // Single writer in practice (every caller runs on the resolve thread);
    // even a hypothetical race only costs one duplicated or lost entry.
    g_skipRanges[n].start = r.start;
    g_skipRanges[n].end = r.end;
    g_skipCount.store(n + 1, std::memory_order_release);
    DLOGE("read-fault at %p: range %p..%p (%s) is unreadable - skipped from now on",
          (void *) faultAt, (void *) r.start, (void *) r.end,
          r.path[0] ? r.path : "anon");
}

inline bool IsReadable(const void *p, size_t len = 1) {
    uintptr_t a = (uintptr_t) p;
    if (!a) return false;
    int i = RangeIndex(a);
    if (i < 0) return false;
    return a + len <= g_ranges[i].end;
}

// Kernel truth about our own address space. Everything the scans read goes
// through this file descriptor, because of how a fault behaves under the
// houdini translation layer: a SIGSEGV that the guard recovers with
// siglongjmp leaves the thread's translated state broken - observed twice as
// an infinite retry of one instruction (first the return of a mutex unlock,
// later the call of a page probe), the resolve thread dead at stage 8, the
// game's own threads unaffected. A page another thread unmapped between a
// probe and the real load makes exactly that fault happen (the allocator
// frees large chunks while the scan walks them), so probing first is not
// enough: a copy through /proc/self/mem either succeeds or returns EFAULT
// to the syscall, and no signal is ever raised in this thread.
int g_probeFd = -2;   // -2 not tried yet, -1 unavailable
bool g_vmReadOk = false;   // process_vm_readv works (checked once)

// Kernel copy through process_vm_readv: no file involved, works on self
// without any permission on /proc/self/mem. Issued as a raw syscall because
// the API-21 stub libraries this project links against do not export the
// libc wrapper (available since API 23; the game requires >= 24 anyway).
bool VmRead(uintptr_t addr, void *dst, size_t n) {
    struct iovec local = {dst, n};
    struct iovec remote = {(void *) addr, n};
    long r = syscall(__NR_process_vm_readv, getpid(),
                     &local, 1UL, &remote, 1UL, 0UL);
    return r == (long) n;
}

int SelfMemFd() {
    if (g_probeFd != -2) return g_probeFd;

    // The game marks itself non-dumpable (anti-debug): /proc/<pid>/mem is then
    // owned by root with mode 0600 and even the process's own open() fails with
    // EACCES. The descriptor only needs dumpable at open time - pread never
    // re-checks - so flip it on, open, and put the old value back within
    // microseconds.
    int saved = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
    if (saved != 1) prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
    g_probeFd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    int err = errno;
    if (saved != 1) prctl(PR_SET_DUMPABLE, saved, 0, 0, 0);

    if (g_probeFd >= 0) {
        if (saved != 1)
            DLOGI("mem fd opened with a dumpable window (game had %d)", saved);
        return g_probeFd;
    }

    // Window did not help: try the readv interface before giving up.
    uint64_t probe = 0;
    if (VmRead((uintptr_t) &g_probeFd, &probe, 8)) {
        g_vmReadOk = true;
        DLOGI("mem fd unavailable (%s) - using process_vm_readv", strerror(err));
        return -1;
    }

    // Last resort: stay dumpable so the open can succeed at all.
    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
    g_probeFd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    if (g_probeFd >= 0) {
        DLOGI("mem fd opened; the process stays dumpable (game had %d)", saved);
        return g_probeFd;
    }
    DLOGE("probe: /proc/self/mem unavailable (%s) - guarded reads only",
          strerror(errno));
    return -1;
}

// Copies n bytes at addr into dst. False means the kernel refused the read
// (unmapped or no-read page): the caller skips that memory instead of
// touching it.
bool MemRead(uintptr_t addr, void *dst, size_t n) {
    int fd = SelfMemFd();
    if (fd >= 0)
        return pread(fd, dst, n, (off_t) addr) == (ssize_t) n;
    if (g_vmReadOk)
        return VmRead(addr, dst, n);
    // Fail open when both interfaces are missing: the maps check plus the
    // caller's sigsetjmp guard is the behaviour of earlier builds.
    if (!IsReadable((void *) addr, n)) return false;
    memcpy(dst, (const void *) addr, n);
    return true;
}

bool MemWord(uintptr_t addr, uint64_t *out) { return MemRead(addr, out, 8); }

// Reads a NUL terminated string of at most cap-1 bytes, page by page, so a
// string near the end of a mapping never reads across into an unmapped one.
// buf is always terminated when true is returned.
bool ReadCString(uintptr_t addr, char *buf, size_t cap) {
    if (!addr || cap == 0) return false;
    size_t got = 0;
    while (got + 1 < cap) {
        uintptr_t cur = addr + got;
        size_t off = (size_t) (cur & 0xfff);
        size_t want = (cap - 1) - got;
        if (want > 0x1000 - off) want = 0x1000 - off;
        if (!MemRead(cur, buf + got, want)) {
            if (got == 0) return false;
            break;
        }
        bool nul = false;
        for (size_t i = 0; i < want; i++)
            if ((unsigned char) buf[got + i] == 0) { nul = true; break; }
        got += want;
        if (nul) return true;
    }
    if (got == 0) return false;
    buf[got] = 0;
    return true;
}

inline bool IsExecutable(const void *p) {
    uintptr_t a = (uintptr_t) p;
    if (!a) return false;
    int i = RangeIndex(a);
    if (i < 0) return false;
    return g_ranges[i].exec;
}

// Writable mapping: the static field storage of a class lives in the managed
// heap, every other pointer inside a class object points into read only data.
inline bool IsWritable(const void *p, size_t len = 1) {
    uintptr_t a = (uintptr_t) p;
    if (!a) return false;
    int i = RangeIndex(a);
    if (i < 0) return false;
    if (!g_ranges[i].write) return false;
    return a + len <= g_ranges[i].end;
}

// A proven printable string, read through the kernel (see ReadCString): the
// bytes are validated from this thread's own buffer, never from scanned
// memory that another thread can free under it.
bool ReadableStringCopy(const void *p, char *buf, size_t cap) {
    if (!p || !ReadCString((uintptr_t) p, buf, cap)) return false;
    for (size_t i = 0; i < cap; i++) {
        unsigned char c = (unsigned char) buf[i];
        if (c == 0) return i > 0;
        if (c < 0x20 || c > 0x7e) return false;
    }
    return false;
}

bool ReadableString(const void *p) {
    char b[96];
    return ReadableStringCopy(p, b, sizeof b);
}

// Class name for diagnostics: only a proven printable string is printed, a
// class object the scan misread must not turn the log into garbage.
std::string ClassNameOf(Il2CppClassHead *k) {
    if (!k || !IsReadable((char *) k + 16, 8)) return "?";
    const char *n = *(const char *const *) ((char *) k + 16);
    return (n && ReadableString(n)) ? std::string(n) : "?";
}

uintptr_t LibraryBase(const char *name) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uintptr_t base = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strstr(line, name)) continue;
        uintptr_t start = 0, end = 0;
        char perms[8] = {0}, path[256] = {0};
        if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s %*s %*s %*s %255s", &start, &end, perms, path) < 4) continue;
        if (!strstr(path, name)) continue;
        if (start < 0x1000) continue;
        base = start;
        break;
    }
    fclose(f);
    return base;
}

struct Range {
    uintptr_t start, end;
};

int WritableRanges(uintptr_t base, Range *out, int max) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *) base;
    if (!IsReadable(eh, sizeof(Elf64_Ehdr))) return 0;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) return 0;
    int n = 0;
    const Elf64_Phdr *ph = (const Elf64_Phdr *) (base + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum && n < max; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (!(ph[i].p_flags & PF_W)) continue;
        out[n].start = base + ph[i].p_vaddr;
        out[n].end = out[n].start + ph[i].p_memsz;
        n++;
    }
    return n;
}

bool LooksLikeName(const char *s) {
    if (!ReadableString(s)) return false;
    char c = s[0];
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '<';
}

// True when the 24 byte std::string living at `sa` holds exactly `key`.
// libc++ stores a short string inline (bit0 of byte 0 clear, size in bits 1..7)
// and a long one as {capacity, size, data pointer}. Every byte is taken from
// the kernel copy, so a container that reallocates while the scan runs cannot
// fault this thread.
bool StdStringIs(uintptr_t sa, const std::string &key) {
    unsigned char hdr[24];
    if (!MemRead(sa, hdr, sizeof hdr)) return false;
    if ((hdr[0] & 1) == 0) {
        size_t n = hdr[0] >> 1;
        if (n > 22 || n != key.size()) return false;
        return memcmp(hdr + 1, key.data(), n) == 0;
    }
    uint64_t sz = 0, dp = 0;
    memcpy(&sz, hdr + 8, 8);
    memcpy(&dp, hdr + 16, 8);
    if (sz != key.size() || sz > 96 || !dp) return false;
    char b[96];
    if (!MemRead((uintptr_t) dp, b, sz)) return false;
    return memcmp(b, key.data(), sz) == 0;
}

// The scan looks pairs up in m_pairKeys and m_typedefs, and both containers
// keep that same pair inside their own heap node: m_pairKeys stores the key
// string right behind the pair, m_typedefs right in front of it. Both nodes
// therefore match every lookup and would be reported as if they were class
// objects - which is what made the watch lines show nothing but this process's
// own bookkeeping while the real class objects stayed unwatched.
bool IsOwnPairNode(uintptr_t a2, const std::string &key) {
    return StdStringIs(a2 + 16, key) || StdStringIs(a2 - 24, key);
}

// An assembly name as Il2CppImage carries it at +0 (or +8): a printable,
// file-name-like word with a dot in it - "Assembly-CSharp.dll",
// "UnityEngine.CoreModule.dll". A pointer read as a string (what the address
// of a container node of this process looks like) never satisfies this, which
// is what keeps the class scan away from its own memory.
bool AssemblyNameOk(const char *s, char *copy, size_t cap) {
    if (copy && cap) copy[0] = 0;
    if (!s) return false;
    // The pointer comes from a candidate image struct, which for a fake
    // candidate is an arbitrary heap word: the bytes are read through the
    // kernel into this thread's own buffer and validated from there. The
    // old version read them a second time directly from the candidate
    // string, which could fault if the chunk was freed in between - that
    // was the one remaining guarded fault of the page-buffer scan.
    char b[96];
    if (!ReadCString((uintptr_t) s, b, sizeof b)) return false;
    if (copy && cap) {
        strncpy(copy, b, cap - 1);
        copy[cap - 1] = 0;
    }
    char c0 = b[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) return false;
    int n = 0;
    bool dot = false;
    for (; n < 96 && b[n]; n++) {
        char c = b[n];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' || c == '+';
        if (!ok) return false;
        if (c == '.') dot = true;
    }
    return n >= 4 && dot;
}

// Milliseconds since the epoch of a monotonic clock: the timestamps that
// throttle the metadata locate attempts and the class scans.
long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

// ---------------------------------------------------------------------------------------------- //
// Discovery of the metadata registration
// ---------------------------------------------------------------------------------------------- //
bool Il2CppDirect::Init(const char *libraryName) {
    m_base = (void *) LibraryBase(libraryName);
    if (!m_base) {
        m_error = "library not mapped";
        return false;
    }

    RefreshMaps();

    Range ranges[8];
    int n = WritableRanges((uintptr_t) m_base, ranges, 8);
    if (!n) {
        m_error = "no writable segment";
        return false;
    }

    GuardScope scope;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        m_error = "scan faulted (runtime not ready)";
        return false;
    }
    s_guardActive = 1;

    const auto scanStart = std::chrono::steady_clock::now();
    bool foundReg = false;
    for (int r = 0; r < n && !foundReg; r++) {
        // The registration lives in the read only part of the data segment;
        // the writable heap part holds no table of counts. A segment that is
        // larger than the whole library is not a data segment at all.
        if (ranges[r].end - ranges[r].start > 0x10000000ull)
            continue;
        for (uintptr_t p = ranges[r].start; p + 128 <= ranges[r].end; p += 8) {
            if (!IsReadable((void *) p, 128)) continue;
            uint32_t typesCount = *(uint32_t *) (p + 48);
            uint32_t methodSpecs = *(uint32_t *) (p + 64);
            uint32_t fieldOffsets = *(uint32_t *) (p + 80);
            uint32_t typeDefSizes = *(uint32_t *) (p + 96);
            if (typesCount < 1024 || typesCount > 4000000) continue;
            if (methodSpecs > 4000000 || fieldOffsets > 4000000 || typeDefSizes > 4000000) continue;
            // A game build always has at least a thousand type definitions.
            if (typeDefSizes < 1024) continue;
            // fieldOffsets and typeDefinitionsSizes are both indexed by the
            // type definition index, so their counts are equal. A candidate
            // that starts 16 bytes too early reads the neighbouring pairs
            // here and fails this check.
            if (fieldOffsets != typeDefSizes) continue;
            if (typesCount < typeDefSizes) continue;
            void **types = *(void ***) (p + 56);
            if (!IsReadable(types, 8)) continue;

            uintptr_t tp = (uintptr_t) types;
            if (tp < (uintptr_t) m_base || tp > (uintptr_t) m_base + 0x20000000ull) continue;

            // Both tables indexed by the type definition index must be mapped
            // arrays inside the library as well.
            void *fieldOffsetsArray = *(void **) (p + 88);
            void *typeDefSizesArray = *(void **) (p + 104);
            if (!IsReadable(fieldOffsetsArray, 8) || !IsReadable(typeDefSizesArray, 8)) continue;
            uintptr_t fo = (uintptr_t) fieldOffsetsArray, tds = (uintptr_t) typeDefSizesArray;
            if (fo < (uintptr_t) m_base || fo > (uintptr_t) m_base + 0x20000000ull) continue;
            if (tds < (uintptr_t) m_base || tds > (uintptr_t) m_base + 0x20000000ull) continue;

            // Validate the first entries the way the runtime reads them. The
            // data word of a class type (CLASS/VALUETYPE/OBJECT) is a sign
            // extended typeDefinitionIndex - the runtime's own type hash at
            // 0x32debc4 loads it with ldrsw - and NOT an Il2CppClass pointer.
            // Every other type carries a small index or a pointer to a mapped
            // record (a generic instance lives in the data segment).
            bool ok = true;
            for (int i = 0; i < 4 && ok; i++) {
                if (!IsReadable(&types[i], 8)) { ok = false; break; }
                Il2CppTypeRaw *t = (Il2CppTypeRaw *) types[i];
                if (!IsReadable(t, sizeof(Il2CppTypeRaw))) { ok = false; break; }
                uint32_t typeEnum = (t->bits >> 16) & 0xFF;   // Il2CppTypeEnum
                if (typeEnum < 1 || typeEnum > 0x45) { ok = false; break; }
                uint64_t raw = (uint64_t) (uintptr_t) t->data;
                int64_t idx = (raw >= 0x80000000ull) ? (int64_t) (raw - 0x100000000ull)
                                                     : (int64_t) raw;
                if (typeEnum == 0x11 || typeEnum == 0x12 || typeEnum == 0x1C) {
                    if (idx < 0 || idx >= (int64_t) typeDefSizes) { ok = false; break; }
                } else if (idx < 0 || idx >= 0x1000000) {
                    if (!IsReadable(t->data, 1)) { ok = false; break; }
                }
            }
            if (!ok) continue;

            s_guardActive = 0;
            m_types = types;
            m_typesCount = (int32_t) typesCount;
            m_typeDefCount = typeDefSizes;
            DLOGI("metadata registration at %p (types=%d methodSpecs=%d fieldOffsets=%d typeDefSizes=%d) after %lld ms",
                  (void *) p, typesCount, methodSpecs, fieldOffsets, typeDefSizes,
                  (long long) std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - scanStart).count());

            // The table is complete now, so every cached result of an earlier
            // attempt is dropped.
            m_classes.clear();
            m_layouts.clear();
            m_typedefs.clear();
            m_unknownClasses.clear();
            m_tdPairs.clear();
            m_pairKeys.clear();
            m_copies.clear();
            m_klasses.clear();
            m_meta = nullptr;
            m_metaStrOff = m_metaStrCnt = m_metaTdOff = m_metaTdCnt = 0;
            m_metaMs = 0;
            m_scanMs = 0;
            m_scanFrom = 0;
            foundReg = true;
            break;
        }
    }
    s_guardActive = 0;

    if (!foundReg) {
        m_error = "metadata registration not found";
        const auto scanEnd = std::chrono::steady_clock::now();
        DLOGE("metadata registration not found after %lld ms (%d writable segments)",
              (long long) std::chrono::duration_cast<std::chrono::milliseconds>(scanEnd - scanStart).count(), n);
        return false;
    }

    // Locate and index the mapped global-metadata.dat: the class lookup is
    // metadata driven and needs it. Best effort - while the file is not
    // mapped yet, FindClass retries the locate at most every five seconds.
    m_metaMs = NowMs();
    if (LocateMetadata()) BuildTypedefs();
    return true;
}

Il2CppClassHead *Il2CppDirect::FindClass(const char *namespaze, const char *name) {
    if (!Ready() || !name) return nullptr;

    const std::string key = std::string(namespaze ? namespaze : "") + "|" + name;
    auto cached = m_classes.find(key);
    if (cached != m_classes.end()) return cached->second;
    // Not a type definition of this metadata file: repeating the lookup can
    // never change that.
    if (m_unknownClasses.find(key) != m_unknownClasses.end()) return nullptr;

    // The lookup needs the mapped metadata file: locate and index it once,
    // and while it is not mapped yet retry at most every five seconds (the
    // resolve loop asks again every five seconds).
    if (m_typedefs.empty()) {
        long long now = NowMs();
        if (now - m_metaMs < 5000) return nullptr;
        m_metaMs = now;
        if (!LocateMetadata() || !BuildTypedefs()) return nullptr;
    }

    // The type key is the content of the two strings, so the lookup never
    // depends on which copy of the metadata file the runtime mapped.
    auto td = m_typedefs.find(key);
    if (td == m_typedefs.end()) {
        m_unknownClasses.insert(key);
        if (Once("td|" + key))
            DLOGE("findclass %s: not a typedef of this metadata (%u typedefs)",
                  key.c_str(), m_typeDefCount);
        return nullptr;
    }
    auto kt = m_klasses.find(key);
    if (kt == m_klasses.end()) {
        // The runtime creates a class object on first use: a class the game
        // has not touched yet is not in memory. Scan again at most every five
        // seconds, so a later resolve round can pick it up. A miss here stays
        // retryable - caching it permanently would deadlock the resolve loop.
        if (NowMs() - m_scanMs >= 5000) ScanClasses();
        kt = m_klasses.find(key);
        if (kt == m_klasses.end()) {
            if (Once("cls|" + key))
                DLOGE("findclass %s: typedef known, class object not in memory "
                      "(scanned %d classes)", key.c_str(), (int) m_klasses.size());
            // Where does the runtime keep the name of this type, if not in a
            // class object the pair scan can see? At most three times.
            HuntClass(key, td->second.first, td->second.second);
            return nullptr;
        }
    }
    m_classes[key] = kt->second;
    if (Once("ok|" + key)) {
        // The scan only accepts a candidate whose image carries an assembly
        // name - that name is logged here so a live run shows which image the
        // class really came from.
        void *img = kt->second->image;
        const char *imgName = nullptr;
        if (img && IsReadable(img, 8)) {
            const char *s = *(const char *const *) img;
            if (s && ReadableString(s)) imgName = s;
        }
        DLOGI("findclass %s: class at %p image=%p%s%s (scanned %d)", key.c_str(),
              (void *) kt->second, img, imgName ? " name=" : "",
              imgName ? imgName : "", (int) m_klasses.size());
    }
    return kt->second;
}

// ---------------------------------------------------------------------------------------------- //
// Metadata index and class scan
// ---------------------------------------------------------------------------------------------- //
// Finds the mapped global-metadata.dat: the magic and version of the file
// header, the two header pairs the lookup reads (string at +24,
// typeDefinitions at +160) and the type definition count that ties the file
// to the registration found by Init(). The file may be mapped anywhere, so
// every readable range large enough to hold it is searched for the magic.
//
// Every mapping that carries the file is recorded: the runtime is free to map
// it more than once, and the class objects point at one of the copies. The
// class scan therefore matches against the string heap of all of them.
bool Il2CppDirect::LocateMetadata() {
    if (m_meta) return true;
    if (!m_typeDefCount) return false;
    const uint32_t kMagic = 0xFAB11BAFu;
    // The file is ~62 MB: a candidate inside an already found copy is the
    // same file again, not a second one.
    const uintptr_t kSpan = 0x4000000ull;

    RefreshMaps();
    GuardScope scope;
    volatile uintptr_t faultAt = 0;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        SkipRangeAt(faultAt);
        return false;
    }
    s_guardActive = 1;

    for (const MapRange &r : g_ranges) {
        if (r.exec) continue;
        if (RangeSkipped(r)) continue;
        // The file of this build is ~62 MB: a range that cannot hold it is
        // not worth scanning.
        if (r.end - r.start < 0x3000000ull) continue;
        char pageBuf[4096];
        uintptr_t p = r.start & ~(uintptr_t) 0xfff;
        for (; p < r.end; p += 0x1000) {
            size_t want = (size_t) (r.end - p);
            if (want > 0x1000) want = 0x1000;
            faultAt = p;
            // One kernel copy per page; the magic is searched in the copy, so
            // this loop never loads from the scanned mapping itself (see
            // MemRead - a fault here would be recovered by a longjmp that
            // wedges the thread under houdini).
            if (!MemRead(p, pageBuf, want)) continue;
            for (size_t off = 0; off + 4 <= want; off += 4) {
                uint32_t mag;
                memcpy(&mag, pageBuf + off, 4);
                if (mag != kMagic) continue;
                uintptr_t a = p + off;
                // The header runs to a + 0x108 and can cross into the next
                // page: read the window through the kernel in one go.
                char hdr[0x110];
                if (!MemRead(a, hdr, sizeof hdr)) continue;
                int32_t ver, strOff, strCnt, tdOff, tdSz;
                memcpy(&ver, hdr + 4, 4);        // metadata version of this build
                if (ver != 23) continue;
                memcpy(&strOff, hdr + 24, 4);
                memcpy(&strCnt, hdr + 28, 4);
                memcpy(&tdOff, hdr + 160, 4);
                memcpy(&tdSz, hdr + 164, 4);
                if (strOff <= 0 || strCnt <= 0 || tdOff <= strOff) continue;
                if (tdSz <= 0 || tdSz % 80 != 0) continue;
                // The fingerprint: this registration indexes exactly this many
                // type definitions.
                if ((uint32_t) (tdSz / 80) != m_typeDefCount) continue;
                if (!IsReadable((void *) (a + strOff), (size_t) strCnt)) continue;
                if (!IsReadable((void *) (a + tdOff), (size_t) tdSz)) continue;
                bool inside = false;
                for (const MetaCopy &mc : m_copies)
                    if (a >= (uintptr_t) mc.base && a < (uintptr_t) mc.base + kSpan) { inside = true; break; }
                if (inside) continue;
                if (m_copies.size() >= 8) continue;
                m_copies.push_back({(const char *) a, (uint32_t) strOff, (uint32_t) strCnt});
                if (!m_meta) {
                    m_meta = (const char *) a;
                    m_metaStrOff = (uint32_t) strOff;
                    m_metaStrCnt = (uint32_t) strCnt;
                    m_metaTdOff = (uint32_t) tdOff;
                    m_metaTdCnt = (uint32_t) (tdSz / 80);
                }
                DLOGI("global-metadata copy %d at %p (version 23, %u type definitions, strings %p..%p)",
                      (int) m_copies.size(), (void *) a, (uint32_t) (tdSz / 80),
                      (void *) (a + strOff), (void *) (a + strOff + strCnt));
            }
        }
    }
    s_guardActive = 0;

    if (m_meta)
        DLOGI("global-metadata at %p (%d mapping(s), %u type definitions)",
              m_meta, (int) m_copies.size(), m_metaTdCnt);
    else
        DLOGI("global-metadata not mapped yet - the class lookup retries later");
    return m_meta != nullptr;
}

// Indexes every type definition of the metadata file as
// (namespace|name) -> {name pointer, namespace pointer} inside the string
// heap. Class objects of the runtime point at exactly these two pointers,
// which is what the class scan matches on.
bool Il2CppDirect::BuildTypedefs() {
    if (!m_meta) return false;
    if (!m_typedefs.empty()) return true;

    GuardScope scope;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        return false;
    }
    s_guardActive = 1;

    const uint32_t n = m_metaTdCnt;
    uint32_t indexed = 0;
    // Every located copy of the file is indexed: the class objects point at
    // one of them, and which one that is depends on how the runtime mapped
    // the file. The type key is the content of the two strings, so all copies
    // produce the same keys; only the pointer pairs differ.
    for (size_t ci = 0; ci < m_copies.size(); ci++) {
        const MetaCopy &mc = m_copies[ci];
        const char *str = mc.base + mc.strOff;
        const char *td = m_meta + m_metaTdOff;   // same file, same section offsets
        for (uint32_t i = 0; i < n; i++) {
            int32_t nameIdx, nsIdx;
            memcpy(&nameIdx, td + i * 80, 4);        // Il2CppTypeDefinition.nameIndex @0
            memcpy(&nsIdx, td + i * 80 + 4, 4);      // .namespaceIndex @4
            if (nameIdx < 0 || nameIdx >= (int32_t) mc.strCnt) continue;
            if (nsIdx < 0 || nsIdx >= (int32_t) mc.strCnt) continue;
            const char *np = str + nameIdx;
            const char *nsp = str + nsIdx;
            size_t ln = strnlen(np, (size_t) mc.strCnt - (size_t) nameIdx);
            size_t lns = strnlen(nsp, (size_t) mc.strCnt - (size_t) nsIdx);
            if (!ln) continue;                       // an empty name is no class
            std::string key(nsp, lns);
            key += '|';
            key.append(np, ln);
            // The pair of this copy maps back to the type key: this is the
            // only bridge between a pair found in memory and the type.
            m_pairKeys.emplace(std::make_pair(np, nsp), key);
            if (m_typedefs.find(key) == m_typedefs.end())
                m_typedefs.emplace(key, std::make_pair(np, nsp));
            m_tdPairs.insert(std::make_pair(np, nsp));
            if (ci == 0) indexed++;
        }
    }
    s_guardActive = 0;

    DLOGI("metadata index: %u of %u type definitions (%d copy/copies, %d pointer pairs)",
          indexed, n, (int) m_copies.size(), (int) m_pairKeys.size());
    return !m_typedefs.empty();
}

// Scans the writable memory for class objects. A class object carries the
// name and the namespace of its type definition as two adjacent pointers
// into a mapped copy of the metadata file, so a matching word pair identifies
// the type - the pair is mapped back to the type key with m_pairKeys, which
// is built for every located copy of the file.
//
// The pair alone is not enough: this process owns plenty of memory that holds
// exactly such pairs - the index built above stores the two pointers side by
// side in the nodes of its own sets and maps, and the scan used to pick those
// up as classes, which is why no method or field ever resolved. A candidate is
// therefore only accepted when its image pointer leads to an assembly name,
// which no node of this process can fake. Both possible object starts are
// tried: image and gc descriptor in front of the names, or the names first
// and the image after them.
//
// The scan is repeated - throttled to once per five seconds by FindClass -
// because the runtime creates class objects on first use. A pass that faults
// resumes behind the faulting page, so one bad page never hides the rest of
// the memory.
void Il2CppDirect::ScanClasses() {
    if (m_copies.empty() || m_pairKeys.empty()) return;

    auto inHeap = [this](const char *p) {
        for (const MetaCopy &mc : m_copies)
            if (p >= mc.base + mc.strOff && p < mc.base + mc.strOff + mc.strCnt) return true;
        return false;
    };

    RefreshMaps();
    GuardScope scope;
    volatile uintptr_t faultAt = 0;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        uintptr_t page = faultAt & ~(uintptr_t) 0xfff;
        if ((m_scanFrom & ~(uintptr_t) 0xfff) == page) {
            int idx = RangeIndex(faultAt);
            m_scanFrom = idx >= 0 ? g_ranges[idx].end : page + 0x1000;
        } else {
            m_scanFrom = page + 0x1000;
        }
        m_scanMs = NowMs();
        DLOGE("class scan faulted at %p - next pass resumes at %p",
              (void *) faultAt, (void *) m_scanFrom);
        SkipRangeAt(faultAt);
        return;
    }
    s_guardActive = 1;

    int added = 0, rejected = 0;
    for (const MapRange &r : g_ranges) {
        if (!r.write) continue;
        // Class objects are heap memory. File backed ranges (libraries, the
        // metadata file, graphics buffers) are skipped: they cost time and
        // hold no class objects.
        if (r.path[0] == '/') continue;
        // A mapping that faulted on a read before (GPU buffers, see
        // g_skipRanges) is skipped for the rest of its life.
        if (RangeSkipped(r)) continue;
        uintptr_t a = r.start;
        if (m_scanFrom) {
            if (r.end <= m_scanFrom) continue;
            if (a < m_scanFrom) a = m_scanFrom;
        }
        if (a & 7) a += 8 - (a & 7);
        uintptr_t pageStart = a & ~(uintptr_t) 0xfff;
        char pageBuf[4096];
        for (uintptr_t p = pageStart; p < r.end; p += 0x1000) {
            size_t want = (size_t) (r.end - p);
            if (want > 0x1000) want = 0x1000;
            if (p + 16 > r.end) break;
            faultAt = p;
            // One kernel copy per page: every word below is read from the
            // buffer, never from the scanned memory itself. A raw load here
            // could fault if the allocator frees the chunk mid-scan (the
            // probe-then-load version did, twice per run), and the guarded
            // longjmp that recovers such a fault is what wedges the thread
            // under houdini (see MemRead).
            if (!MemRead(p, pageBuf, want)) continue;
            for (size_t off = 0; off + 16 <= want; off += 8) {
                uint64_t w0, w1;
                memcpy(&w0, pageBuf + off, 8);
                memcpy(&w1, pageBuf + off + 8, 8);
                const char *np = (const char *) (uintptr_t) w0;
                const char *nsp = (const char *) (uintptr_t) w1;
                if (!inHeap(np)) continue;
                if (!inHeap(nsp)) continue;
                uintptr_t a2 = p + off;
                auto pk = m_pairKeys.find(std::make_pair(np, nsp));
                if (pk == m_pairKeys.end()) continue;
                if (m_klasses.find(pk->second) != m_klasses.end()) continue;
                if (!LooksLikeName(np)) continue;
                // The mod's own map nodes hold the same pair; skip them so the
                // watch lines and the reject budget go to real candidates.
                if (IsOwnPairNode(a2, pk->second)) continue;

                // The two possible object starts (see above).
                Il2CppClassHead *k = nullptr;
                void *img = nullptr;
                char imgNameBuf[96] = {0};
                for (int variant = 0; variant < 2 && !k; variant++) {
                    uintptr_t c = variant == 0 ? a2 - 16 : a2;
                    if (!IsReadable((void *) c, sizeof(Il2CppClassHead))) continue;
                    uintptr_t la = c + (variant == 0 ? 0 : 16);
                    uint64_t imw = 0;
                    if (la >= p && la + 8 <= p + want)
                        memcpy(&imw, pageBuf + (la - p), 8);   // same page, already copied
                    else if (!MemWord(la, &imw)) continue;     // page boundary, one kernel read
                    void *im = (void *) (uintptr_t) imw;
                    if (!im || !IsReadable(im, 8)) continue;
                    uint64_t n0w = 0, n1w = 0;
                    if (!MemWord((uintptr_t) im, &n0w)) continue;
                    const char *n0 = (const char *) (uintptr_t) n0w;
                    const char *n1 = MemWord((uintptr_t) im + 8, &n1w)
                                        ? (const char *) (uintptr_t) n1w : nullptr;
                    if (!AssemblyNameOk(n0, imgNameBuf, sizeof imgNameBuf) &&
                        !AssemblyNameOk(n1, imgNameBuf, sizeof imgNameBuf))
                        continue;
                    k = (Il2CppClassHead *) c;
                    img = im;
                }
                if (!k) {
                    if (++rejected <= 6)
                        DLOGE("class scan: pair %s|%s at %p is not a class (range %s)",
                              nsp, np, (void *) a2, r.path[0] ? r.path : "?");
                    // Forensic dump for the classes the resolver needs: the raw
                    // object window and what each layout interpretation reads
                    // out of it. A wrong layout assumption shows up here as an
                    // image pointer that is not a pointer (or a name that is not
                    // an assembly name), instead of staying invisible behind a
                    // silent reject.
                    static const char *const kWatch[] = {
                        "GameEngine|GamePlay", "GameEngine|BaseWorld", "GameBase|BaseGame",
                        "UnityEngine|Transform", "UnityEngine|GameObject", "UnityEngine|Component",
                        "GameBase|Pawn", "UnityEngine|Screen",
                    };
                    static int watchShown[sizeof kWatch / sizeof kWatch[0]] = {0};
                    for (size_t wi = 0; wi < sizeof kWatch / sizeof kWatch[0]; wi++) {
                        if (pk->second != kWatch[wi] || watchShown[wi] >= 2) continue;
                        watchShown[wi]++;
                        char line[320];
                        int pos = snprintf(line, sizeof line, "watch %s at %p (%s):",
                                           pk->second.c_str(), (void *) a2,
                                           r.path[0] ? r.path : "anon");
                        for (int d = -32; d <= 32 && pos > 0 && pos < (int) sizeof line - 24; d += 8) {
                            uint64_t w = 0;
                            uintptr_t wa = a2 + (uintptr_t) d;
                            if (wa >= p && wa + 8 <= p + want)
                                memcpy(&w, pageBuf + (wa - p), 8);
                            else if (!MemWord(wa, &w))
                                w = ~(uint64_t) 0;
                            pos += snprintf(line + pos, sizeof line - pos, " %+d=%" PRIx64, d, w);
                        }
                        DLOGE("%s", line);
                        for (int variant = 0; variant < 2; variant++) {
                            uintptr_t la = variant == 0 ? a2 - 16 : a2 + 16;
                            uint64_t imw = 0;
                            if (!MemWord(la, &imw)) {
                                DLOGE("  v%d im@%p unreadable", variant, (void *) la);
                                continue;
                            }
                            uint64_t n0w = 0, n1w = 0;
                            bool r0 = imw != 0 && MemWord(imw, &n0w);
                            bool r1 = imw != 0 && MemWord(imw + 8, &n1w);
                            char s0[48] = {0}, s1[48] = {0};
                            if (r0) ReadCString(n0w, s0, sizeof s0);
                            if (r1) ReadCString(n1w, s1, sizeof s1);
                            DLOGE("  v%d im@%p=%" PRIx64 " n0=%" PRIx64 "(\"%.40s\") n1=%" PRIx64 "(\"%.40s\")",
                                  variant, (void *) la, imw, n0w, s0, n1w, s1);
                        }
                    }
                    continue;
                }
                m_klasses[pk->second] = k;
                added++;
                if (added <= 12)
                    DLOGI("class scan: %s -> %p (image %p = %s, range %s)",
                          pk->second.c_str(), (void *) k, img, imgNameBuf,
                          r.path[0] ? r.path : "?");
            }
        }
    }
    s_guardActive = 0;
    m_scanMs = NowMs();
    m_scanFrom = 0;

    DLOGI("class scan: %d new classes (total %d, %d pair(s) rejected)",
          added, (int) m_klasses.size(), rejected);
}

// ---------------------------------------------------------------------------------------------- //
// Layout discovery
// ---------------------------------------------------------------------------------------------- //
void *Il2CppDirect::WordAt(Il2CppClassHead *klass, int offset) {
    if (!klass || offset < 0) return nullptr;
    if (!IsReadable((char *) klass + offset, 8)) return nullptr;
    return *(void **) ((char *) klass + offset);
}

bool Il2CppDirect::IsCodeAddress(const void *p) const {
    if (!p) return false;
    if (!IsExecutable(p)) return false;
    // The entry points live in the game library.
    uintptr_t a = (uintptr_t) p;
    uintptr_t b = (uintptr_t) m_base;
    return a > b && a < b + 0x20000000ull;
}

// ---------------------------------------------------------------------------------------------- //
// Diagnostics
// ---------------------------------------------------------------------------------------------- //
// Raw dump of a class object: the first words of the object, each with the
// string it points at when it points at one. It answers two questions at once
// on a live run - whether the class pointer sits on the real object (image at
// +0, name at +16, namespace at +24) or on a shifted window, and which words
// the layout discovery has to work with. Printed once per class.
void Il2CppDirect::DumpClass(Il2CppClassHead *klass, const char *reason) {
    if (!klass) return;
    if (!Once("dump|" + std::to_string((uintptr_t) klass))) return;
    DLOGE("class dump (%s):", reason ? reason : "?");
    for (int off = 0; off <= 80; off += 8) {
        char extra[192] = {0};
        if (!IsReadable((char *) klass + off, 8)) {
            snprintf(extra, sizeof extra, " (slot unreadable)");
            DLOGE("  +%02d%s", off, extra);
            continue;
        }
        void *w = *(void **) ((char *) klass + off);
        if (!w) {
            DLOGE("  +%02d (null)", off);
            continue;
        }
        if (IsReadable(w, 8)) {
            const char *s = *(const char *const *) w;
            if (s && ReadableString(s))
                snprintf(extra, sizeof extra, " -> \"%s\"", s);
            else
                snprintf(extra, sizeof extra, " -> %p", s);
        } else {
            snprintf(extra, sizeof extra, " -> %p (unreadable)", w);
        }
        DLOGE("  +%02d %p%s", off, w, extra);
    }
    const char *nm = IsReadable((char *) klass + 16, 8) ? *(const char *const *) ((char *) klass + 16) : nullptr;
    const char *ns = IsReadable((char *) klass + 24, 8) ? *(const char *const *) ((char *) klass + 24) : nullptr;
    const char *nm0 = IsReadable((char *) klass + 0, 8) ? *(const char *const *) ((char *) klass + 0) : nullptr;
    const char *ns0 = IsReadable((char *) klass + 8, 8) ? *(const char *const *) ((char *) klass + 8) : nullptr;
    DLOGE("  name@16=%s ns@24=%s | +0=%s +8=%s",
          (nm && ReadableString(nm)) ? nm : "?",
          (ns && ReadableString(ns)) ? ns : "?",
          (nm0 && ReadableString(nm0)) ? nm0 : "?",
          (ns0 && ReadableString(ns0)) ? ns0 : "?");
}

// Looks for every word in memory that holds the name pointer of one type and
// prints the words around it. The class scan only accepts the pair
// (name, namespace) adjacent and in that order; when the runtime stores the
// two somewhere else, or not adjacent at all, the scan sees nothing - and
// this hunt shows the real layout instead. At most three hunts run per
// process: the scan of the readable memory takes seconds.
void Il2CppDirect::HuntClass(const std::string &key, const char *np, const char *nsp) {
    if (!np || !Once("hunt|" + key)) return;
    static int s_hunts = 0;
    if (s_hunts >= 3) return;
    s_hunts++;

    RefreshMaps();
    GuardScope scope;
    volatile uintptr_t faultAt = 0;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        DLOGE("hunt %s: faulted at %p", key.c_str(), (void *) faultAt);
        SkipRangeAt(faultAt);
        return;
    }
    s_guardActive = 1;

    int hits = 0, shown = 0, faults = 0;
    const uint64_t npw = (uint64_t) (uintptr_t) np;
    char pageBuf[4096];
    for (const MapRange &r : g_ranges) {
        if (r.exec) continue;
        // Same policy as the class scan: a class object lives in writable
        // anonymous memory. The old code walked every readable mapping and
        // faulted on special kernel mappings that /proc/self/maps calls
        // readable - /dev/binderfs/hwbinder was poisoned exactly that way in
        // this build - and every such fault costs a guarded longjmp, which
        // under houdini wedges the thread for good (see MemRead). Only
        // memory a class can really live in is read.
        if (!r.write) continue;
        if (r.path[0] == '/') continue;
        if (RangeSkipped(r)) continue;
        uintptr_t p = r.start & ~(uintptr_t) 0xfff;
        for (; p < r.end; p += 0x1000) {
            size_t want = (size_t) (r.end - p);
            if (want > 0x1000) want = 0x1000;
            if (p + 8 > r.end) break;
            faultAt = p;
            // The page is copied first (see MemRead): the words below are
            // compared out of the buffer, so a chunk freed by the allocator
            // mid-hunt cannot fault this thread.
            if (!MemRead(p, pageBuf, want)) continue;
            for (size_t off = 0; off + 8 <= want; off += 8) {
                uint64_t w;
                memcpy(&w, pageBuf + off, 8);
                if (w != npw) continue;
                uintptr_t a = p + off;
                hits++;
                if (shown >= 5) continue;
                shown++;
                DLOGE("hunt %s: name pointer at %p (range %p..%p %s)", key.c_str(), (void *) a,
                      (void *) r.start, (void *) r.end, r.path[0] ? r.path : "anon");
                // The dump window around the hit: one kernel copy, printed
                // from this thread's own buffer.
                uintptr_t from = (a - 32) & ~(uintptr_t) 0x7;
                if (from < r.start) from = r.start;
                uintptr_t to = a + 40;
                if (to > r.end) to = r.end;
                char win[80];
                size_t wl = to - from;
                if (wl > sizeof win) wl = sizeof win;
                if (!MemRead(from, win, wl)) continue;
                for (int d = -32; d <= 32; d += 8) {
                    uintptr_t waddr = a + (uintptr_t) d;
                    if (waddr < from || waddr + 8 > from + wl) continue;
                    uint64_t v64;
                    memcpy(&v64, win + (waddr - from), 8);
                    void *v = (void *) (uintptr_t) v64;
                    char tag[176] = {0};
                    if (d == 0)
                        snprintf(tag, sizeof tag, " (the name pointer itself)");
                    else if (v == (void *) np)
                        snprintf(tag, sizeof tag, " (name)");
                    else if (v == (void *) nsp)
                        snprintf(tag, sizeof tag, " (namespace)");
                    else if (v && IsReadable(v, 8)) {
                        uint64_t sw = 0;
                        if (MemWord((uintptr_t) v, &sw)) {
                            const char *s = (const char *) (uintptr_t) sw;
                            char sb[96];
                            if (ReadableStringCopy(s, sb, sizeof sb))
                                snprintf(tag, sizeof tag, " -> \"%.80s\"", sb);
                            else
                                snprintf(tag, sizeof tag, " -> %p", s);
                        }
                    }
                    DLOGE("    %+3d %p%s", d, v, tag);
                }
            }
        }
    }
    s_guardActive = 0;
    (void) faults;
    DLOGE("hunt %s: %d word(s) in readable memory hold the name pointer (%d shown)",
          key.c_str(), hits, shown);
}

int Il2CppDirect::DiscoverFieldsOffset(Il2CppClassHead *klass, const char *probeField, int *mode) {
    // The window is 512 bytes: the field array of this build is announced at
    // class+184, but the pointer itself may sit further down, and the probe
    // field may be any entry of the array - not only the first one.
    for (int off = 0; off < 512; off += 8) {
        void *p = WordAt(klass, off);
        if (!p || !IsReadable(p, 8)) continue;

        // Mode 0: array of FieldInfo pointers.
        {
            Il2CppFieldInfoRaw **arr = (Il2CppFieldInfoRaw **) p;
            bool bad = false;
            for (int i = 0; i < 1024 && !bad; i++) {
                if (!IsReadable(&arr[i], 8)) { bad = true; break; }
                Il2CppFieldInfoRaw *f = arr[i];
                if (!f) break;
                if (!IsReadable(f, sizeof(Il2CppFieldInfoRaw))) { bad = true; break; }
                if (!LooksLikeName(f->name)) { bad = true; break; }
                if (probeField && strcmp(f->name, probeField) == 0) {
                    *mode = 0;
                    return off;
                }
            }
        }

        // Mode 1: contiguous FieldInfo records - the probe may be any record,
        // not only the first one.
        {
            size_t stride = sizeof(Il2CppFieldInfoRaw);
            for (int i = 0; i < 128; i++) {
                Il2CppFieldInfoRaw *f = (Il2CppFieldInfoRaw *) ((char *) p + i * stride);
                if (!IsReadable(f, sizeof(Il2CppFieldInfoRaw))) break;
                if (!LooksLikeName(f->name)) break;
                if (!probeField || strcmp(f->name, probeField) == 0) {
                    *mode = 1;
                    return off;
                }
            }
        }
    }
    return -1;
}

int Il2CppDirect::DiscoverMethodsOffset(Il2CppClassHead *klass, const char *probeMethod, int *mode) {
    // Same window and same rule as the fields: the probe is only a witness
    // that this offset is really the method array.
    for (int off = 0; off < 512; off += 8) {
        void *p = WordAt(klass, off);
        if (!p || !IsReadable(p, 8)) continue;

        // Mode 0: array of MethodInfo pointers.
        {
            Il2CppMethodInfoRaw **arr = (Il2CppMethodInfoRaw **) p;
            bool bad = false;
            for (int i = 0; i < 1024 && !bad; i++) {
                if (!IsReadable(&arr[i], 8)) { bad = true; break; }
                Il2CppMethodInfoRaw *m = arr[i];
                if (!m) break;
                if (!IsReadable(m, sizeof(Il2CppMethodInfoRaw))) { bad = true; break; }
                if (!ReadableString(m->name)) { bad = true; break; }
                if (probeMethod && strcmp(m->name, probeMethod) == 0) {
                    *mode = 0;
                    return off;
                }
            }
        }

        // Mode 1: contiguous MethodInfo records.
        {
            size_t stride = sizeof(Il2CppMethodInfoRaw);
            for (int i = 0; i < 128; i++) {
                Il2CppMethodInfoRaw *m = (Il2CppMethodInfoRaw *) ((char *) p + i * stride);
                if (!IsReadable(m, sizeof(Il2CppMethodInfoRaw))) break;
                if (!ReadableString(m->name)) break;
                if (!probeMethod || strcmp(m->name, probeMethod) == 0) {
                    *mode = 1;
                    return off;
                }
            }
        }
    }
    return -1;
}

int32_t Il2CppDirect::FieldOffset(Il2CppClassHead *klass, const char *fieldName, const char *probeField) {
    if (!klass) return -1;
    const std::string fkey = ClassNameOf(klass) + "::" + fieldName;
    auto it = m_layouts.find((uintptr_t) klass);
    if (it == m_layouts.end()) {
        Layout l;
        it = m_layouts.emplace((uintptr_t) klass, l).first;
    }
    Layout &l = it->second;
    // The layout is discovered lazily and per part: asking for the fields
    // first must not stop the methods from being discovered later.
    if (l.fieldsOff < 0) {
        l.fieldsOff = DiscoverFieldsOffset(klass, probeField ? probeField : fieldName, &l.fieldsMode);
        if (l.fieldsOff < 0) {
            DumpClass(klass, (std::string("fields ") + fkey + " probe '" +
                              (probeField ? probeField : fieldName) +
                              "': layout not discovered").c_str());
            return -1;
        }
        if (Once("fld|" + fkey))
            DLOGI("fields %s: layout at +%d mode=%d", fkey.c_str(), l.fieldsOff, l.fieldsMode);
    }
    void *p = WordAt(klass, l.fieldsOff);
    if (!p) return -1;

    if (l.fieldsMode == 0) {
        Il2CppFieldInfoRaw **arr = (Il2CppFieldInfoRaw **) p;
        for (int i = 0; i < 512; i++) {
            if (!IsReadable(&arr[i], 8)) break;
            Il2CppFieldInfoRaw *f = arr[i];
            if (!f) break;
            if (!IsReadable(f, sizeof(Il2CppFieldInfoRaw))) break;
            if (!LooksLikeName(f->name)) break;
            if (strcmp(f->name, fieldName) == 0)
                return f->offset;
        }
    } else {
        size_t stride = sizeof(Il2CppFieldInfoRaw);
        for (int i = 0; i < 512; i++) {
            Il2CppFieldInfoRaw *cur = (Il2CppFieldInfoRaw *) ((char *) p + i * stride);
            if (!IsReadable(cur, sizeof(Il2CppFieldInfoRaw))) break;
            if (!LooksLikeName(cur->name)) break;
            if (strcmp(cur->name, fieldName) == 0)
                return cur->offset;
        }
    }
    if (Once("fmiss|" + fkey))
        DLOGE("fields %s: '%s' absent from the list (off=%d mode=%d)",
              fkey.c_str(), fieldName, l.fieldsOff, l.fieldsMode);
    return -1;
}

void *Il2CppDirect::MethodPointer(Il2CppClassHead *klass, const char *methodName, int argCount,
                                   const char *probeMethod) {
    if (!klass) return nullptr;
    const std::string mkey = ClassNameOf(klass) + "::" + methodName;
    auto it = m_layouts.find((uintptr_t) klass);
    if (it == m_layouts.end()) {
        Layout l;
        it = m_layouts.emplace((uintptr_t) klass, l).first;
    }
    Layout &l = it->second;
    // The method array is discovered on its own: a class whose fields were
    // looked at first still has to resolve its methods.
    if (l.methodsOff < 0) {
        l.methodsOff = DiscoverMethodsOffset(klass, probeMethod ? probeMethod : methodName, &l.methodsMode);
        if (l.methodsOff < 0) {
            DumpClass(klass, (std::string("methods ") + mkey + " probe '" +
                              (probeMethod ? probeMethod : methodName) +
                              "': layout not discovered").c_str());
            return nullptr;
        }
        if (Once("mth|" + mkey))
            DLOGI("methods %s: layout at +%d mode=%d", mkey.c_str(), l.methodsOff, l.methodsMode);
    }
    void *p = WordAt(klass, l.methodsOff);
    if (!p) return nullptr;

    // Why the lookup below did not return a pointer - for the one-shot log.
    bool sawName = false, badArgs = false, badCode = false;
    void *codePtr = nullptr;

    if (l.methodsMode == 0) {
        Il2CppMethodInfoRaw **arr = (Il2CppMethodInfoRaw **) p;
        for (int i = 0; i < 1024; i++) {
            if (!IsReadable(&arr[i], 8)) break;
            Il2CppMethodInfoRaw *m = arr[i];
            if (!m) break;
            if (!IsReadable(m, sizeof(Il2CppMethodInfoRaw))) break;
            if (!ReadableString(m->name)) break;
            if (strcmp(m->name, methodName) != 0) continue;
            sawName = true;
            if (argCount >= 0 && (int) m->parameters_count != argCount) { badArgs = true; continue; }
            if (!IsCodeAddress(m->methodPointer)) { badCode = true; codePtr = m->methodPointer; continue; }
            return m->methodPointer;
        }
    } else {
        size_t stride = sizeof(Il2CppMethodInfoRaw);
        for (int i = 0; i < 1024; i++) {
            Il2CppMethodInfoRaw *cur = (Il2CppMethodInfoRaw *) ((char *) p + i * stride);
            if (!IsReadable(cur, sizeof(Il2CppMethodInfoRaw))) break;
            if (!ReadableString(cur->name)) break;
            if (strcmp(cur->name, methodName) != 0) continue;
            sawName = true;
            if (argCount >= 0 && (int) cur->parameters_count != argCount) { badArgs = true; continue; }
            if (!IsCodeAddress(cur->methodPointer)) { badCode = true; codePtr = cur->methodPointer; continue; }
            return cur->methodPointer;
        }
    }
    if (!sawName && Once("mabs|" + mkey))
        DLOGE("methods %s: '%s' absent from the list (off=%d mode=%d)",
              mkey.c_str(), methodName, l.methodsOff, l.methodsMode);
    if (badArgs && Once("margs|" + mkey))
        DLOGE("methods %s: arg count mismatch (asked %d)", mkey.c_str(), argCount);
    if (badCode && Once("mcode|" + mkey))
        DLOGE("methods %s: entry point %p is not code (executable=%d, lib base=%p)",
              mkey.c_str(), codePtr, IsExecutable(codePtr) ? 1 : 0, m_base);
    return nullptr;
}

void *Il2CppDirect::StaticFieldValue(Il2CppClassHead *klass, const char *fieldName,
                                      const char *expectedClassName) {
    if (!klass) return nullptr;
    int32_t off = FieldOffset(klass, fieldName);
    if (off < 0) return nullptr;

    // A static field lives in the static storage block of its class: the block
    // pointer plus the offset of the field inside that block. The block is the
    // one writable pointer inside the class object - every other pointer of
    // the class object points into read only data.
    //
    // The address that is returned is the slot itself, not the block: the
    // caller reads the value with a single dereference of it. Returning the
    // block instead would read the first static field of the class, which is
    // a different field than the one that was asked for.
    void *fallback = nullptr;
    for (int o = 0; o < 256; o += 8) {
        void *p = WordAt(klass, o);
        if (!p || !IsWritable(p)) continue;
        void **slot = (void **) ((char *) p + off);
        if (!IsReadable(slot, 8)) continue;
        void *value = *slot;
        if (!value) {
            // The field is not set yet - the world does not exist before the
            // first match. The slot is still the right one, so it is kept as
            // the fallback instead of dropping the field completely.
            if (!fallback) fallback = slot;
            continue;
        }
        if (!IsReadable(value, 8)) continue;
        // A static reference holds an object: its first word is a class pointer.
        void *cls = *(void **) value;
        if (!IsReadable(cls, 32)) continue;
        const char *cname = ((Il2CppClassHead *) cls)->name;
        if (!ReadableString(cname)) continue;
        if (expectedClassName && *expectedClassName && strcmp(cname, expectedClassName) != 0) continue;
        return slot;
    }
    return fallback;
}

void Il2CppDirect::Probe(const char *namespaze, const char *name) {
    Il2CppClassHead *k = FindClass(namespaze, name);
    if (!k) {
        DLOGE("probe: class %s.%s not found", namespaze ? namespaze : "", name);
        return;
    }
    DLOGI("probe %s.%s at %p", namespaze ? namespaze : "", name, k);
    GuardScope scope;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        return;
    }
    s_guardActive = 1;
    for (int off = 0; off < 256; off += 8) {
        void *p = WordAt(k, off);
        // WordAt only proves that the SLOT is readable: the value stored in it
        // may be an arbitrary non-pointer word, and dereferencing it before a
        // check faults (observed SIGSEGV at libnino 0x511f0,
        // "ldr x4, [x8]", from Probe("GameBase", "Pawn") in Init_Thread).
        // Every load of the value now goes through the kernel (see MemRead):
        // a fault inside this guard would wedge the thread under houdini.
        if (!p || !IsReadable(p, 8)) continue;
        uint64_t w0w = 0;
        if (!MemWord((uintptr_t) p, &w0w)) continue;
        void *w0 = (void *) (uintptr_t) w0w;
        void *first = w0;                    // arr[0] is the same word
        char sb[96];
        if (ReadableStringCopy(w0, sb, sizeof sb)) {
            DLOGI("  +%3d -> string %s", off, sb);
            continue;
        }
        if (!IsReadable(p, 16)) continue;
        uint64_t s1w = 0;
        if (first && IsReadable(first, 16) && MemWord((uintptr_t) first, &s1w) &&
            ReadableStringCopy((void *) (uintptr_t) s1w, sb, sizeof sb)) {
            DLOGI("  +%3d -> records, first name %s", off, sb);
            continue;
        }
        uint64_t innerw = 0;
        if (first && IsReadable(first, 8) && MemWord((uintptr_t) first, &innerw)) {
            void *inner = (void *) (uintptr_t) innerw;
            uint64_t s2w = 0;
            if (inner && IsReadable(inner, 16) && MemWord((uintptr_t) inner, &s2w) &&
                ReadableStringCopy((void *) (uintptr_t) s2w, sb, sizeof sb)) {
                DLOGI("  +%3d -> pointers, first name %s", off, sb);
            }
        }
    }
    s_guardActive = 0;
}
