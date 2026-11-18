#pragma once

#include <stdint.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <utility>
#include <setjmp.h>
#include <signal.h>

// ---------------------------------------------------------------------------------------------- //
// Runtime structures of the il2cpp runtime of this game build (global-metadata
// version 23, magic 0xFAB11BAF - verified against the game files). The exact
// offsets inside Il2CppClass differ between versions, so they are not
// hardcoded: they are discovered from the runtime itself (see Discover*).
// ---------------------------------------------------------------------------------------------- //
// The head of an Il2CppClass: image, gc desc, name and namespace. Those four
// fields sit at the same place in every il2cpp version, the rest is discovered
// at runtime.
struct Il2CppClassHead {
    void *image;
    void *gc_desc;
    const char *name;
    const char *namespaze;
};

struct Il2CppTypeRaw {
    void *data;
    unsigned int bits;
};

// Runtime FieldInfo of this build - 32 bytes, proven from its builder in
// libunity.so (0x323f610-0x323f69c): allocator `mov w1, #32` (0x323f618),
// cursor stride `add x25, x25, #32` (0x323f698), one store per field:
//   name@0   = GetStringFromIndex(fieldDef+0)
//   type@8   = TypeFromIndex(fieldDef+4, i32)
//   parent@16= the class itself (`str x19, [x25]`)
//   offset@24= registration.fieldOffsets[typeDefIdx][localFieldIdx]
//              (leaf getter 0x3220eb8: `ldr x8,[x8,#88]` -> outer array by
//               typeDefIdx*8 -> inner int32 by fieldIdx*4; registration+88
//               is the fieldOffsets pointer validated by the offline verifier)
//   u16@28   = u16 copied from fieldDef+8 (rest of the u32 stays zero)
// The builder counts with field_count at class+184 and starts at
// typeDef.fieldStart@32 - both values the verifier derives offline.
struct Il2CppFieldInfoRaw {
    const char *name;
    const Il2CppTypeRaw *type;
    void *parent;
    int32_t offset;
    uint16_t token;
    uint16_t reserved;
};
static_assert(sizeof(void *) != 8 || sizeof(Il2CppFieldInfoRaw) == 32,
              "FieldInfo must be 32 bytes (proven allocator size, arm64)");
static_assert(sizeof(void *) != 4 || sizeof(Il2CppFieldInfoRaw) == 20,
              "FieldInfo must be 20 bytes on 32-bit (same field order)");

// The runtime MethodInfo of this build - 88 bytes. Every offset below is
// proven from the writer the runtime itself uses to create a MethodInfo in
// libunity.so (0x323f1a4-0x323f350, duplicate at 0x32402ac):
//   * the allocator is called with `mov w1, #88` (0x323f22c), and
//   * each store below names the metadata record field (def+N) it copies.
// The old 80-byte layout in earlier revisions was wrong: token..bitflags
// sit 8 bytes higher, and ptr@64/u16@72 were missing entirely.
// (Proven against the arm64 libunity.so. The 32-bit ABI derives the same
// field order with 4-byte pointers - asserted below, not yet cross-checked
// against a 32-bit game binary.)
struct Il2CppMethodInfoRaw {
    void *methodPointer;              // +0  def+4  -> method-pointer table lookup
    void *invoker_method;             // +8  def+26 -> invoker table lookup (signed halfword)
    const char *name;                 // +16 def+0  -> metadata string heap
    void *declaring_type;             // +24 = the class itself (str x20,[x21,#24])
    const Il2CppTypeRaw *return_type; // +32 def+8
    const void *parameters;           // +40 ParameterInfo records, stride 24
    const void *methodDefinition;     // +48 the metadata method definition record
    const void *genericMethod;        // +56 never written by this writer (stays 0)
    const void *auxRef;               // +64 def+24 (u16) -> 12-byte aux table entry;
                                      //      null when the index is 0xFFFF; presence
                                      //      sets bitflags bit0 (semantics unverified)
    uint16_t auxFlags;                // +72 def+22 (u16, semantics unverified)
    uint16_t reserved;                // +74 never written
    uint32_t token;                   // +76 def+16
    uint16_t flags;                   // +80 def+34
    uint16_t iflags;                  // +82 def+36
    uint16_t slot;                    // +84 def+38
    uint8_t parameters_count;         // +86 def+40
    uint8_t bitflags;                 // +87 bit0 = auxRef != null
};
static_assert(sizeof(void *) != 4 || sizeof(Il2CppMethodInfoRaw) == 52,
              "MethodInfo must be 52 bytes on 32-bit (same field order, 4-byte pointers)");
static_assert(sizeof(void *) != 8 || sizeof(Il2CppMethodInfoRaw) == 88,
              "MethodInfo must be 88 bytes (proven allocator size, arm64)");

// ---------------------------------------------------------------------------------------------- //
// Resolver
// ---------------------------------------------------------------------------------------------- //
class Il2CppDirect {
public:
    // Finds libunity.so and the metadata registration inside it.
    bool Init(const char *libraryName = "libunity.so");

    // True once the type table is reachable.
    bool Ready() const { return m_types != nullptr && m_typesCount > 0; }

    // Class lookup by namespace + name (both may be empty).
    Il2CppClassHead *FindClass(const char *namespaze, const char *name);

    // Read-only counters for the menu's diagnostics page (no lookups).
    int32_t TypeCount() const { return m_typesCount; }
    int CachedClassCount() const { return (int) m_classes.size(); }
    int CachedLayoutCount() const { return (int) m_layouts.size(); }

    // Field offset inside the object. -1 when the field was not found; 0 is a
    // valid offset and must not be confused with a miss. The probe name is a
    // field the class is known to have; it makes the discovery unambiguous.
    int32_t FieldOffset(Il2CppClassHead *klass, const char *fieldName, const char *probeField = nullptr);

    // Native entry point of a method (nullptr when not found).
    void *MethodPointer(Il2CppClassHead *klass, const char *methodName, int argCount = -1,
                        const char *probeMethod = nullptr);

    // Address of the storage of a static field (read the pointer from it).
    // Returns the address of the slot itself (the static storage block plus
    // the field offset), so the caller reads the value with one dereference.
    void *StaticFieldValue(Il2CppClassHead *klass, const char *fieldName, const char *expectedClassName);

    // Logs the raw layout of a class so it can be verified on a live runtime.
    void Probe(const char *namespaze, const char *name);

    // Runs fn with a fault guard: a managed call that faults disables the
    // feature instead of taking the game down.
    template <typename F>
    bool Guarded(F fn) {
        GuardScope scope;
        if (sigsetjmp(s_guardBuf, 1) != 0) {
            s_guardActive = 0;
            return false;
        }
        s_guardActive = 1;
        fn();
        s_guardActive = 0;
        return true;
    }

    const char *LastError() const { return m_error; }

private:
    struct Layout {
        int fieldsOff = -1;        // offset of the fields array inside the class
        int methodsOff = -1;       // offset of the methods array inside the class
        int fieldsMode = -1;       // 0 = array of pointers, 1 = contiguous records
        int methodsMode = -1;
    };

    // Fault guard (per thread).
    static thread_local sigjmp_buf s_guardBuf;
    static thread_local volatile sig_atomic_t s_guardActive;
    static void GuardHandler(int sig, siginfo_t *si, void *ctx);
    struct GuardScope {
        struct sigaction prevSegv, prevBus;
        GuardScope();
        ~GuardScope();
    };

    static void *WordAt(Il2CppClassHead *klass, int offset);
    int DiscoverFieldsOffset(Il2CppClassHead *klass, const char *probeField, int *mode);
    int DiscoverMethodsOffset(Il2CppClassHead *klass, const char *probeMethod, int *mode);
    bool IsCodeAddress(const void *p) const;

    // Metadata driven class lookup (all three steps are guarded against
    // faults and can be repeated while the runtime is still starting up):
    //   1. LocateMetadata()  - find the mapped global-metadata.dat by its
    //      magic/version header and verify the header pairs the lookup reads.
    //   2. BuildTypedefs()   - index every type definition as
    //      (namespace|name) -> {name pointer, namespace pointer} of the
    //      metadata string heap.
    //   3. ScanClasses()     - scan the writable memory for class objects:
    //      a class carries exactly those two pointers at +16/+24, so the
    //      class starts 16 bytes before the matching word pair.
    bool LocateMetadata();
    bool BuildTypedefs();
    void ScanClasses();

    void *m_base = nullptr;
    void **m_types = nullptr;
    int32_t m_typesCount = 0;
    // typeDefinitionsSizesCount of the registration: the fingerprint that
    // ties the located metadata file to this registration.
    uint32_t m_typeDefCount = 0;
    // Mapped global-metadata.dat and the header pairs the lookup reads
    // (string @+24, typeDefinitions @+160).
    const char *m_meta = nullptr;
    uint32_t m_metaStrOff = 0, m_metaStrCnt = 0;
    uint32_t m_metaTdOff = 0, m_metaTdCnt = 0;
    const char *m_error = "";
    std::map<uintptr_t, Layout> m_layouts;
    std::map<std::string, Il2CppClassHead *> m_classes;
    // (namespace|name) -> name/namespace pointer pair of the string heap.
    std::map<std::string, std::pair<const char *, const char *>> m_typedefs;
    // Classes that are not type definitions of this metadata file: a miss
    // that repeating lookups can never change.
    std::set<std::string> m_unknownClasses;
    // Every (name, namespace) pointer pair of the type definitions: the class
    // scan only accepts a candidate whose pair is one of these.
    std::set<std::pair<const char *, const char *>> m_tdPairs;
    // (name, namespace) pointer pair -> class object.
    std::map<std::pair<const char *, const char *>, Il2CppClassHead *> m_klasses;
    // Milliseconds timestamps that throttle the retries: the resolve loop
    // asks again every five seconds, so a failed metadata locate or a class
    // the runtime has not created yet must not trigger a full scan per call.
    long long m_metaMs = 0;
    long long m_scanMs = 0;
};
