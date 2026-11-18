#include "Il2CppDirect.h"

#include <cstdio>
#include <cstring>
#include <cinttypes>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <elf.h>
#include <android/log.h>
#include <algorithm>
#include <vector>
#include <chrono>

#define DIR_TAG "Chitoge-Il2CppDirect"
#define DLOGI(...) __android_log_print(ANDROID_LOG_INFO, DIR_TAG, __VA_ARGS__)
#define DLOGE(...) __android_log_print(ANDROID_LOG_ERROR, DIR_TAG, __VA_ARGS__)

thread_local sigjmp_buf Il2CppDirect::s_guardBuf;
thread_local volatile sig_atomic_t Il2CppDirect::s_guardActive;

namespace {

// ---------------------------------------------------------------------------------------------- //
// Readable ranges of this process: no pointer is dereferenced before it was
// proven to be mapped.
// ---------------------------------------------------------------------------------------------- //
struct MapRange {
    uintptr_t start, end;
    bool exec;
    bool write;
};

std::vector<MapRange> g_ranges;

void RefreshMaps() {
    g_ranges.clear();
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        uintptr_t start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s", &start, &end, perms) < 3) continue;
        if (perms[0] != 'r') continue;
        g_ranges.push_back({start, end, perms[2] == 'x', perms[1] == 'w'});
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
            if (r.end > merged.back().end) merged.back().end = r.end;
            continue;
        }
        merged.push_back(r);
    }
    g_ranges.swap(merged);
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

inline bool IsReadable(const void *p, size_t len = 1) {
    uintptr_t a = (uintptr_t) p;
    if (!a) return false;
    int i = RangeIndex(a);
    if (i < 0) return false;
    return a + len <= g_ranges[i].end;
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

bool ReadableString(const void *p) {
    if (!IsReadable(p, 2)) return false;
    const char *s = (const char *) p;
    for (int i = 0; i < 96; i++) {
        if (!IsReadable(s + i, 1)) return false;
        unsigned char c = (unsigned char) s[i];
        if (c == 0) return i > 0;
        if (c < 0x20 || c > 0x7e) return false;
    }
    return false;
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

// Milliseconds since the epoch of a monotonic clock: the timestamps that
// throttle the metadata locate attempts and the class scans.
long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

// ---------------------------------------------------------------------------------------------- //
// Fault guard
// ---------------------------------------------------------------------------------------------- //
void Il2CppDirect::GuardHandler(int sig, siginfo_t *si, void *ctx) {
    if (s_guardActive) {
        s_guardActive = 0;
        siglongjmp(s_guardBuf, 1);
    }
    // Not ours: restore the previous disposition and let the signal happen again.
    struct sigaction prev;
    memset(&prev, 0, sizeof prev);
    prev.sa_sigaction = (void (*)(int, siginfo_t *, void *)) SIG_DFL;
    sigaction(sig, &prev, 0);
    raise(sig);
}

Il2CppDirect::GuardScope::GuardScope() {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = GuardHandler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &prevSegv);
    sigaction(SIGBUS, &sa, &prevBus);
}

Il2CppDirect::GuardScope::~GuardScope() {
    sigaction(SIGSEGV, &prevSegv, 0);
    sigaction(SIGBUS, &prevBus, 0);
}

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
            m_klasses.clear();
            m_meta = nullptr;
            m_metaStrOff = m_metaStrCnt = m_metaTdOff = m_metaTdCnt = 0;
            m_metaMs = 0;
            m_scanMs = 0;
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

    // (namespace|name) -> the exact name/namespace pointers that a class
    // object of this build carries at +16/+24.
    auto td = m_typedefs.find(key);
    if (td == m_typedefs.end()) {
        m_unknownClasses.insert(key);
        return nullptr;
    }
    const std::pair<const char *, const char *> pkey(td->second.first, td->second.second);
    auto kt = m_klasses.find(pkey);
    if (kt == m_klasses.end()) {
        // The runtime creates a class object on first use: a class the game
        // has not touched yet is not in memory. Scan again at most every five
        // seconds, so a later resolve round can pick it up. A miss here stays
        // retryable - caching it permanently would deadlock the resolve loop.
        if (NowMs() - m_scanMs >= 5000) ScanClasses();
        kt = m_klasses.find(pkey);
        if (kt == m_klasses.end()) return nullptr;
    }
    m_classes[key] = kt->second;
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
bool Il2CppDirect::LocateMetadata() {
    if (m_meta) return true;
    if (!m_typeDefCount) return false;
    const uint32_t kMagic = 0xFAB11BAFu;

    RefreshMaps();
    GuardScope scope;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        return false;
    }
    s_guardActive = 1;

    bool found = false;
    for (const MapRange &r : g_ranges) {
        if (r.exec) continue;
        // The file of this build is ~62 MB: a range that cannot hold it is
        // not worth scanning.
        if (r.end - r.start < 0x3000000ull) continue;
        uintptr_t last = r.end - 0x110;   // the header is read up to +0x108
        for (uintptr_t a = r.start; a < last; a += 4) {
            if (*(const uint32_t *) a != kMagic) continue;
            if (*(const int32_t *) (a + 4) != 23) continue;   // metadata version of this build
            int32_t strOff = *(const int32_t *) (a + 24);
            int32_t strCnt = *(const int32_t *) (a + 28);
            int32_t tdOff = *(const int32_t *) (a + 160);
            int32_t tdSz = *(const int32_t *) (a + 164);
            if (strOff <= 0 || strCnt <= 0 || tdOff <= strOff) continue;
            if (tdSz <= 0 || tdSz % 80 != 0) continue;
            // The fingerprint: this registration indexes exactly this many
            // type definitions.
            if ((uint32_t) (tdSz / 80) != m_typeDefCount) continue;
            if (!IsReadable((void *) (a + strOff), (size_t) strCnt)) continue;
            if (!IsReadable((void *) (a + tdOff), (size_t) tdSz)) continue;
            m_meta = (const char *) a;
            m_metaStrOff = (uint32_t) strOff;
            m_metaStrCnt = (uint32_t) strCnt;
            m_metaTdOff = (uint32_t) tdOff;
            m_metaTdCnt = (uint32_t) (tdSz / 80);
            found = true;
            break;
        }
        if (found) break;
    }
    s_guardActive = 0;

    if (found)
        DLOGI("global-metadata at %p (version 23, %u type definitions)", m_meta, m_metaTdCnt);
    else
        DLOGI("global-metadata not mapped yet - the class lookup retries later");
    return found;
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

    const char *str = m_meta + m_metaStrOff;
    const char *td = m_meta + m_metaTdOff;
    const uint32_t n = m_metaTdCnt;
    uint32_t indexed = 0;
    for (uint32_t i = 0; i < n; i++) {
        int32_t nameIdx, nsIdx;
        memcpy(&nameIdx, td + i * 80, 4);        // Il2CppTypeDefinition.nameIndex @0
        memcpy(&nsIdx, td + i * 80 + 4, 4);      // .namespaceIndex @4
        if (nameIdx < 0 || nameIdx >= (int32_t) m_metaStrCnt) continue;
        if (nsIdx < 0 || nsIdx >= (int32_t) m_metaStrCnt) continue;
        const char *np = str + nameIdx;
        const char *nsp = str + nsIdx;
        size_t ln = strnlen(np, (size_t) m_metaStrCnt - (size_t) nameIdx);
        size_t lns = strnlen(nsp, (size_t) m_metaStrCnt - (size_t) nsIdx);
        if (!ln) continue;                       // an empty name is no class
        std::string key(nsp, lns);
        key += '|';
        key.append(np, ln);
        if (m_typedefs.find(key) == m_typedefs.end())
            m_typedefs.emplace(std::move(key), std::make_pair(np, nsp));
        m_tdPairs.insert(std::make_pair(np, nsp));
        indexed++;
    }
    s_guardActive = 0;

    DLOGI("metadata index: %u of %u type definitions", indexed, n);
    return !m_typedefs.empty();
}

// Scans the writable memory for class objects. A class object carries the
// name and the namespace of its type definition as two adjacent pointers
// into the metadata string heap (at +16 and +24), so a matching word pair
// identifies the class and the class starts 16 bytes before it. The scan is
// repeated - throttled to once per five seconds by FindClass - because the
// runtime creates class objects on first use.
void Il2CppDirect::ScanClasses() {
    if (!m_meta || m_tdPairs.empty()) return;
    const char *strStart = m_meta + m_metaStrOff;
    const char *strEnd = strStart + m_metaStrCnt;

    RefreshMaps();
    GuardScope scope;
    if (sigsetjmp(s_guardBuf, 1) != 0) {
        s_guardActive = 0;
        return;
    }
    s_guardActive = 1;

    int added = 0;
    for (const MapRange &r : g_ranges) {
        if (!r.write) continue;
        uintptr_t a = r.start;
        if (a & 7) a += 8 - (a & 7);
        for (; a + 16 <= r.end; a += 8) {
            const char *np = *(const char *const *) a;
            if (np < strStart || np >= strEnd) continue;
            const char *nsp = *(const char *const *) (a + 8);
            if (nsp < strStart || nsp >= strEnd) continue;
            const std::pair<const char *, const char *> pkey(np, nsp);
            if (m_tdPairs.find(pkey) == m_tdPairs.end()) continue;
            if (m_klasses.find(pkey) != m_klasses.end()) continue;
            Il2CppClassHead *k = (Il2CppClassHead *) (a - 16);
            if (!IsReadable(k, sizeof(Il2CppClassHead))) continue;
            // Every class belongs to an image: a candidate without a readable
            // image pointer is not a class object (a field record whose name
            // string matches would look the same otherwise).
            if (!k->image || !IsReadable(k->image, 8)) continue;
            m_klasses[pkey] = k;
            added++;
        }
    }
    s_guardActive = 0;
    m_scanMs = NowMs();

    DLOGI("class scan: %d new classes (total %d)", added, (int) m_klasses.size());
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

int Il2CppDirect::DiscoverFieldsOffset(Il2CppClassHead *klass, const char *probeField, int *mode) {
    for (int off = 0; off < 256; off += 8) {
        void *p = WordAt(klass, off);
        if (!p || !IsReadable(p, 8)) continue;

        // Mode 0: array of FieldInfo pointers.
        {
            Il2CppFieldInfoRaw **arr = (Il2CppFieldInfoRaw **) p;
            bool bad = false;
            for (int i = 0; i < 32 && !bad; i++) {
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

        // Mode 1: contiguous FieldInfo records.
        {
            Il2CppFieldInfoRaw *f = (Il2CppFieldInfoRaw *) p;
            if (IsReadable(f, sizeof(Il2CppFieldInfoRaw)) && LooksLikeName(f->name) &&
                (!probeField || strcmp(f->name, probeField) == 0)) {
                *mode = 1;
                return off;
            }
        }
    }
    return -1;
}

int Il2CppDirect::DiscoverMethodsOffset(Il2CppClassHead *klass, const char *probeMethod, int *mode) {
    for (int off = 0; off < 256; off += 8) {
        void *p = WordAt(klass, off);
        if (!p || !IsReadable(p, 8)) continue;

        // Mode 0: array of MethodInfo pointers.
        {
            Il2CppMethodInfoRaw **arr = (Il2CppMethodInfoRaw **) p;
            bool bad = false;
            for (int i = 0; i < 32 && !bad; i++) {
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
            Il2CppMethodInfoRaw *m = (Il2CppMethodInfoRaw *) p;
            if (IsReadable(m, sizeof(Il2CppMethodInfoRaw)) && ReadableString(m->name) &&
                (!probeMethod || strcmp(m->name, probeMethod) == 0)) {
                *mode = 1;
                return off;
            }
        }
    }
    return -1;
}

int32_t Il2CppDirect::FieldOffset(Il2CppClassHead *klass, const char *fieldName, const char *probeField) {
    if (!klass) return -1;
    auto it = m_layouts.find((uintptr_t) klass);
    if (it == m_layouts.end()) {
        Layout l;
        it = m_layouts.emplace((uintptr_t) klass, l).first;
    }
    Layout &l = it->second;
    // The layout is discovered lazily and per part: asking for the fields
    // first must not stop the methods from being discovered later.
    if (l.fieldsOff < 0)
        l.fieldsOff = DiscoverFieldsOffset(klass, probeField ? probeField : fieldName, &l.fieldsMode);
    if (l.fieldsOff < 0) return -1;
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
    return -1;
}

void *Il2CppDirect::MethodPointer(Il2CppClassHead *klass, const char *methodName, int argCount,
                                   const char *probeMethod) {
    if (!klass) return nullptr;
    auto it = m_layouts.find((uintptr_t) klass);
    if (it == m_layouts.end()) {
        Layout l;
        it = m_layouts.emplace((uintptr_t) klass, l).first;
    }
    Layout &l = it->second;
    // The method array is discovered on its own: a class whose fields were
    // looked at first still has to resolve its methods.
    if (l.methodsOff < 0)
        l.methodsOff = DiscoverMethodsOffset(klass, probeMethod ? probeMethod : methodName, &l.methodsMode);
    if (l.methodsOff < 0) return nullptr;
    void *p = WordAt(klass, l.methodsOff);
    if (!p) return nullptr;

    if (l.methodsMode == 0) {
        Il2CppMethodInfoRaw **arr = (Il2CppMethodInfoRaw **) p;
        for (int i = 0; i < 1024; i++) {
            if (!IsReadable(&arr[i], 8)) break;
            Il2CppMethodInfoRaw *m = arr[i];
            if (!m) break;
            if (!IsReadable(m, sizeof(Il2CppMethodInfoRaw))) break;
            if (!ReadableString(m->name)) break;
            if (strcmp(m->name, methodName) != 0) continue;
            if (argCount >= 0 && (int) m->parameters_count != argCount) continue;
            if (!IsCodeAddress(m->methodPointer)) continue;
            return m->methodPointer;
        }
    } else {
        size_t stride = sizeof(Il2CppMethodInfoRaw);
        for (int i = 0; i < 1024; i++) {
            Il2CppMethodInfoRaw *cur = (Il2CppMethodInfoRaw *) ((char *) p + i * stride);
            if (!IsReadable(cur, sizeof(Il2CppMethodInfoRaw))) break;
            if (!ReadableString(cur->name)) break;
            if (strcmp(cur->name, methodName) != 0) continue;
            if (argCount >= 0 && (int) cur->parameters_count != argCount) continue;
            if (!IsCodeAddress(cur->methodPointer)) continue;
            return cur->methodPointer;
        }
    }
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
    for (int off = 0; off < 256; off += 8) {
        void *p = WordAt(k, off);
        if (!p) continue;
        if (ReadableString(*(void **) p)) {
            DLOGI("  +%3d -> string %s", off, *(const char **) p);
            continue;
        }
        if (!IsReadable(p, 16)) continue;
        void **arr = (void **) p;
        void *first = arr[0];
        if (first && IsReadable(first, 16) && ReadableString(*(void **) first)) {
            DLOGI("  +%3d -> records, first name %s", off, *(const char **) first);
        } else if (first && IsReadable(first, 8) && IsReadable(*(void **) first, 16) &&
                   ReadableString(*(void **) *(void **) first)) {
            DLOGI("  +%3d -> pointers, first name %s", off, *(const char **) *(void **) first);
        }
    }
}
