#include "Il2Cpp.h"

#include "Includes.h"
#include "fake_dlfcn.h"

// The log tag of this translation unit comes from Includes.h; the four macros
// below write under their own tag so the resolver lines can be filtered on
// their own.
#define IL2CPP_LOGI(...) __android_log_print(ANDROID_LOG_INFO,"Chitoge-Il2Cpp",__VA_ARGS__)
#define IL2CPP_LOGD(...) __android_log_print(ANDROID_LOG_DEBUG,"Chitoge-Il2Cpp",__VA_ARGS__)
#define IL2CPP_LOGW(...) __android_log_print(ANDROID_LOG_WARN,"Chitoge-Il2Cpp",__VA_ARGS__)
#define IL2CPP_LOGE(...) __android_log_print(ANDROID_LOG_ERROR,"Chitoge-Il2Cpp",__VA_ARGS__)
// =========================================================================== //
namespace {
    const void *(*il2cpp_assembly_get_image)(const void *assembly);
    void *(*il2cpp_domain_get)();
    void **(*il2cpp_domain_get_assemblies)(const void *domain, size_t *size);
    const char *(*il2cpp_image_get_name)(void *image);
    void *(*il2cpp_class_from_name)(const void *image, const char *namespaze, const char *name);
    void *(*il2cpp_class_get_field_from_name)(void *klass, const char *name);
    void *(*il2cpp_class_get_method_from_name)(void *klass, const char *name, int argsCount);
    size_t (*il2cpp_field_get_offset)(void *field);
    void (*il2cpp_field_static_get_value)(void *field, void *value);
    void (*il2cpp_field_static_set_value)(void *field, void *value);
    void *(*il2cpp_array_new)(void *elementTypeInfo, size_t length);
    uint16_t *(*il2cpp_string_chars)(void *str);
    Il2CppString *(*il2cpp_string_new)(const char *str);
    Il2CppString *(*il2cpp_string_new_utf16)(const wchar_t *str, int32_t length);
    char *(*il2cpp_type_get_name)(void *type);
    void* (*il2cpp_method_get_param)(void *method, uint32_t index);
    void* (*il2cpp_class_get_methods)(void *klass, void* *iter);
    const char* (*il2cpp_method_get_name)(void *method);
    void *(*il2cpp_object_new)(void *klass);
    void *(*il2cpp_thread_attach)(void *domain);
    void (*il2cpp_thread_detach)(void *thread);
    void *(*il2cpp_thread_current)();

    bool g_apiReady = false;
    char g_libUsed[96] = {0};
}
// =========================================================================== //
// Every symbol the ESP/aim path needs. A library that lacks one of them is
// not the il2cpp host and is skipped.
static bool il2cppResolveFrom(void *handle) {
    il2cpp_assembly_get_image = (const void *(*)(const void *)) dlsym_ex(handle, "il2cpp_assembly_get_image");
    il2cpp_domain_get = (void *(*)()) dlsym_ex(handle, "il2cpp_domain_get");
    il2cpp_domain_get_assemblies = (void **(*)(const void* , size_t*)) dlsym_ex(handle, "il2cpp_domain_get_assemblies");
    il2cpp_image_get_name = (const char *(*)(void *)) dlsym_ex(handle, "il2cpp_image_get_name");
    il2cpp_class_from_name = (void* (*)(const void*, const char*, const char *)) dlsym_ex(handle, "il2cpp_class_from_name");
    il2cpp_class_get_field_from_name = (void* (*)(void*, const char *)) dlsym_ex(handle, "il2cpp_class_get_field_from_name");
    il2cpp_class_get_method_from_name = (void* (*)(void *, const char*, int)) dlsym_ex(handle, "il2cpp_class_get_method_from_name");
    il2cpp_field_get_offset = (size_t (*)(void *)) dlsym_ex(handle, "il2cpp_field_get_offset");
    il2cpp_field_static_get_value = (void (*)(void*, void *)) dlsym_ex(handle, "il2cpp_field_static_get_value");
    il2cpp_field_static_set_value = (void (*)(void*, void *)) dlsym_ex(handle, "il2cpp_field_static_set_value");
    il2cpp_array_new = (void *(*)(void *, size_t)) dlsym_ex(handle, "il2cpp_array_new");
    il2cpp_string_chars = (uint16_t *(*)(void*)) dlsym_ex(handle, "il2cpp_string_chars");
    il2cpp_string_new = (Il2CppString *(*)(const char *)) dlsym_ex(handle, "il2cpp_string_new");
    il2cpp_string_new_utf16 = (Il2CppString *(*)(const wchar_t *, int32_t)) dlsym_ex(handle, "il2cpp_string_new_utf16");
    il2cpp_type_get_name = (char *(*)(void *)) dlsym_ex(handle, "il2cpp_type_get_name");
    il2cpp_method_get_param = (void *(*)(void *, uint32_t)) dlsym_ex(handle, "il2cpp_method_get_param");
    il2cpp_class_get_methods = (void *(*)(void *, void **)) dlsym_ex(handle, "il2cpp_class_get_methods");
    il2cpp_method_get_name = (const char *(*)(void *)) dlsym_ex(handle, "il2cpp_method_get_name");
    il2cpp_object_new = (void *(*)(void *)) dlsym_ex(handle, "il2cpp_object_new");

    // Optional, but without them the runtime cannot be used from a thread it
    // does not know yet (the overlay draw thread and the aim worker).
    il2cpp_thread_attach = (void *(*)(void *)) dlsym_ex(handle, "il2cpp_thread_attach");
    il2cpp_thread_detach = (void (*)(void *)) dlsym_ex(handle, "il2cpp_thread_detach");
    il2cpp_thread_current = (void *(*)()) dlsym_ex(handle, "il2cpp_thread_current");

    return il2cpp_assembly_get_image && il2cpp_domain_get && il2cpp_domain_get_assemblies &&
           il2cpp_image_get_name && il2cpp_class_from_name && il2cpp_class_get_field_from_name &&
           il2cpp_class_get_method_from_name && il2cpp_field_get_offset &&
           il2cpp_field_static_get_value;
}
// =========================================================================== //
bool Il2CppAttach(const char *name)
{
    // Stage/sub updates (see Diag.h) mark where this call is: 0 = first
    // dlopen attempt, 1..N = waiting between retries, 1000+N = a retry in
    // flight, 100 = dlsym resolution in progress.
    g_diagStage = 6;
    g_diagSub = 0;
    void *handle = dlopen_ex(name, 0);
    if (handle) {
        g_diagSub = 100;
        if (il2cppResolveFrom(handle)) {
            snprintf(g_libUsed, sizeof g_libUsed, "%s", name);
            g_apiReady = true;
            IL2CPP_LOGI("attach: %s provides the il2cpp API (thread_attach=%p)", name,
                        (void *) il2cpp_thread_attach);
            dlclose_ex(handle);
            return true;
        }
        IL2CPP_LOGD("attach: %s loaded but the file has no il2cpp exports", name);
        dlclose_ex(handle);
    } else {
        IL2CPP_LOGD("attach: %s not loadable yet", name);
    }

    // Second try with the system loader. The game ships a protector that can
    // rebuild the in-memory symbol table, so a symbol that is missing from
    // the file on disk can still be resolvable through the real linker.
    void *sys = ::dlopen(name, RTLD_NOW);
    if (sys) {
        void *probe = ::dlsym(sys, "il2cpp_domain_get");
        IL2CPP_LOGD("attach: system loader %s -> il2cpp_domain_get=%p", name, probe);
        if (probe) {
            il2cpp_assembly_get_image = (const void *(*)(const void *)) ::dlsym(sys, "il2cpp_assembly_get_image");
            il2cpp_domain_get = (void *(*)()) ::dlsym(sys, "il2cpp_domain_get");
            il2cpp_domain_get_assemblies = (void **(*)(const void*, size_t*)) ::dlsym(sys, "il2cpp_domain_get_assemblies");
            il2cpp_image_get_name = (const char *(*)(void *)) ::dlsym(sys, "il2cpp_image_get_name");
            il2cpp_class_from_name = (void* (*)(const void*, const char*, const char *)) ::dlsym(sys, "il2cpp_class_from_name");
            il2cpp_class_get_field_from_name = (void* (*)(void*, const char *)) ::dlsym(sys, "il2cpp_class_get_field_from_name");
            il2cpp_class_get_method_from_name = (void* (*)(void*, const char*, int)) ::dlsym(sys, "il2cpp_class_get_method_from_name");
            il2cpp_field_get_offset = (size_t (*)(void *)) ::dlsym(sys, "il2cpp_field_get_offset");
            il2cpp_field_static_get_value = (void (*)(void*, void *)) ::dlsym(sys, "il2cpp_field_static_get_value");
            il2cpp_field_static_set_value = (void (*)(void*, void *)) ::dlsym(sys, "il2cpp_field_static_set_value");
            il2cpp_array_new = (void *(*)(void *, size_t)) ::dlsym(sys, "il2cpp_array_new");
            il2cpp_string_chars = (uint16_t *(*)(void*)) ::dlsym(sys, "il2cpp_string_chars");
            il2cpp_string_new = (Il2CppString *(*)(const char *)) ::dlsym(sys, "il2cpp_string_new");
            il2cpp_string_new_utf16 = (Il2CppString *(*)(const wchar_t *, int32_t)) ::dlsym(sys, "il2cpp_string_new_utf16");
            il2cpp_type_get_name = (char *(*)(void *)) ::dlsym(sys, "il2cpp_type_get_name");
            il2cpp_method_get_param = (void *(*)(void *, uint32_t)) ::dlsym(sys, "il2cpp_method_get_param");
            il2cpp_class_get_methods = (void *(*)(void *, void **)) ::dlsym(sys, "il2cpp_class_get_methods");
            il2cpp_method_get_name = (const char *(*)(void *)) ::dlsym(sys, "il2cpp_method_get_name");
            il2cpp_object_new = (void *(*)(void *)) ::dlsym(sys, "il2cpp_object_new");
            il2cpp_thread_attach = (void *(*)(void *)) ::dlsym(sys, "il2cpp_thread_attach");
            il2cpp_thread_detach = (void (*)(void *)) ::dlsym(sys, "il2cpp_thread_detach");
            if (il2cpp_domain_get && il2cpp_domain_get_assemblies && il2cpp_class_from_name) {
                snprintf(g_libUsed, sizeof g_libUsed, "%s(system)", name);
                g_apiReady = true;
                IL2CPP_LOGI("attach: %s provides the il2cpp API through the system loader", name);
                return true;
            }
        }
    }
    return false;
}
// =========================================================================== //
bool Il2CppAttachAny(const char *const *candidates, int count) {
    if (g_apiReady)
        return true;
    for (int i = 0; i < count; i++) {
        if (Il2CppAttach(candidates[i]))
            return true;
    }
    return false;
}
// =========================================================================== //
bool Il2CppReady() { return g_apiReady; }
// =========================================================================== //
const char *Il2CppLibraryName() { return g_libUsed[0] ? g_libUsed : "none"; }
// =========================================================================== //
void Il2CppSetLibraryName(const char *name) { snprintf(g_libUsed, sizeof g_libUsed, "%s", name); }
// =========================================================================== //
void Il2CppEnsureAttached() {
    // One attach per thread: the JNI draw callback runs on the service UI
    // thread and the aimbot on its own worker, and neither is known to the
    // il2cpp runtime.
    static thread_local bool attached = false;
    if (attached || !il2cpp_thread_attach)
        return;
    void *t = il2cpp_thread_attach(0);
    attached = (t != 0);
    if (attached)
        IL2CPP_LOGD("thread attached to the il2cpp domain");
}
// =========================================================================== //
typedef unsigned short UTF16;
typedef wchar_t UTF32;
typedef char UTF8;

int is_surrogate(UTF16 uc) {
    return (uc - 0xd800u) < 2048u;
}

int is_high_surrogate(UTF16 uc) {
    return (uc & 0xfffffc00) == 0xd800;
}

int is_low_surrogate(UTF16 uc) {
    return (uc & 0xfffffc00) == 0xdc00;
}

UTF32 surrogate_to_utf32(UTF16 high, UTF16 low) {
    return (high << 10) + low - 0x35fdc00;
}

const char* utf16_to_utf8(const UTF16* source, size_t len) {
    // Returning .c_str() of the temporary from to_bytes() was a dangling pointer;
    // keep the result in a thread_local buffer that outlives the call.
    static thread_local std::string output;
    std::u16string s(source, source + len);
    std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t> convert;
    output = convert.to_bytes(s);
    return output.c_str();
}

const wchar_t* utf16_to_utf32(const UTF16* source, size_t len) {
    // Old version leaked a new[] per call and checked the surrogate pair against
    // source[i] instead of source[i+1]. Build into a reusable buffer instead.
    static thread_local std::wstring output;
    output.clear();
    output.reserve(len + 1);

    for (size_t i = 0; i < len; i++) {
        const UTF16 uc = source[i];
        if (!is_surrogate(uc)) {
            output.push_back((wchar_t) uc);
        }
        else {
            if (is_high_surrogate(uc) && i + 1 < len && is_low_surrogate(source[i + 1])) {
                output.push_back((wchar_t) surrogate_to_utf32(uc, source[i + 1]));
                i++;
            }
            else {
                output.push_back(L'?');
            }
        }
    }

    // std::wstring::c_str() is already null-terminated
    return output.c_str();
}// =========================================================================== //
const char* Il2CppString::CString() {
    return utf16_to_utf8(&this->start_char, this->length);
}

const wchar_t* Il2CppString::WCString() {
    return utf16_to_utf32(&this->start_char, this->length);
}

Il2CppString *Il2CppString::Create(const char *s)
{
    return il2cpp_string_new(s);
}

Il2CppString *Il2CppString::Create(const wchar_t *s, int len)
{
    return il2cpp_string_new_utf16(s, len);
}
// =========================================================================== //
void *Il2CppGetImageByName(const char *image) {
    // The assembly list is scanned on every lookup; this helper is called from the
    // per-frame draw path, so a resolved image pointer is memoized for the process
    // lifetime (images are never unloaded once il2cpp has published them).
    static std::map<std::string, void *> cache;

    auto it = cache.find(image);
    if (it != cache.end())
        return it->second;

    size_t size;
    void **assemblies = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &size);
    for (size_t i = 0; i < size; ++i)
    {
        void *img = (void *)il2cpp_assembly_get_image(assemblies[i]);

        const char *img_name = il2cpp_image_get_name(img);

        if(strcmp(img_name, image) == 0)
        {
            cache[image] = img;
            return img;
        }
    }
    return 0;
}
// ================================================================================================================ //
void *  Il2CppGetClassType(const char *image, const char *namespaze, const char *clazz) {
    static std::map<std::string, void *> cache;

    std::string s = image;
    s += namespaze;
    s += clazz;

    if (cache.count(s) > 0)
        return cache[s];

    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return 0;
    }

    void *klass = il2cpp_class_from_name(img, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s!", clazz);
        return 0;
    }

    cache[s] = klass;
    return klass;
}
// ================================================================================================================ //
void *Il2CppCreateClassInstance(const char *image, const char *namespaze, const char *clazz) {
    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return 0;
    }

    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s!", clazz);
        return 0;
    }

    void *obj = il2cpp_object_new(klass);
    if(!obj)
    {
        IL2CPP_LOGE("Can't create object for %s", clazz);
        return 0;
    }

    return obj;
}
// ================================================================================================================ //
void* Il2CppCreateArray(const char *image, const char *namespaze, const char *clazz, size_t length) {
    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return 0;
    }
    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s!", clazz);
        return 0;
    }

    return il2cpp_array_new(klass, length);
}
// ================================================================================================================ //
void Il2CppGetStaticFieldValue(const char *image, const char *namespaze, const char *clazz, const char *name, void *output) {
    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return;
    }
    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s for field %s!", clazz, name);
        return;
    }

    void *field = il2cpp_class_get_field_from_name(klass, name);
    if(!field) {
        IL2CPP_LOGE("Can't find field %s in class %s!", name, clazz);
        return;
    }

    il2cpp_field_static_get_value(field, output);
}
// ================================================================================================================ //
void *Il2CppGetStaticFieldHandle(const char *image, const char *namespaze, const char *clazz, const char *name) {
    // Resolving the FieldInfo* costs an image scan plus a class/field walk; callers
    // that read the same static field every frame resolve it once and reuse it.
    static std::map<std::string, void *> cache;

    std::string key = std::string(image) + "|" + namespaze + "|" + clazz + "|" + name;

    auto it = cache.find(key);
    if (it != cache.end())
        return it->second;

    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if (!klass) {
        IL2CPP_LOGE("Can't find class %s for field %s!", clazz, name);
        return 0;
    }

    void *field = il2cpp_class_get_field_from_name(klass, name);
    if (!field) {
        IL2CPP_LOGE("Can't find field %s in class %s!", name, clazz);
        return 0;
    }

    cache[key] = field;
    return field;
}
// ================================================================================================================ //
void Il2CppReadStaticField(void *field, void *output) {
    if (field)
        il2cpp_field_static_get_value(field, output);
}
// ================================================================================================================ //
void Il2CppSetStaticFieldValue(const char *image, const char *namespaze, const char *clazz, const char *name, void* value) {
    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return;
    }
    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s for field %s!", clazz, name);
        return;
    }

    void *field = il2cpp_class_get_field_from_name(klass, name);
    if(!field) {
        IL2CPP_LOGE("Can't find field %s in class %s!", name, clazz);
        return;
    }

    il2cpp_field_static_set_value(field, value);
}
// ================================================================================================================ //
void *Il2CppGetMethodOffset(const char *image, const char *namespaze, const char *clazz, const char *name, int argsCount) {
    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return 0;
    }

    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s for method %s!", clazz, name);
        return 0;
    }

    void **method = (void**)il2cpp_class_get_method_from_name(klass, name, argsCount);
    if(!method) {
        IL2CPP_LOGE("Can't find method %s in class %s!", name, clazz);
        return 0;
    }
    IL2CPP_LOGD("%s - [%s] %s::%s: %p", image, namespaze, clazz, name, *method);
    return *method;
}
// ================================================================================================================ //
void *Il2CppGetMethodOffset(const char *image, const char *namespaze, const char *clazz, const char *name, char** args, int argsCount) {
    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return 0;
    }

    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s for method %s!", clazz, name);
        return 0;
    }

    void *iter = 0;

    int score = 0;

    void **method = (void**) il2cpp_class_get_methods(klass, &iter);
    while(method) {
        const char *fname = il2cpp_method_get_name(method);
        if(strcmp(fname, name) == 0) {
            for (int i = 0; i < argsCount; i++) {
                void *arg = il2cpp_method_get_param(method, i);
                if (arg) {
                    const char *tname = il2cpp_type_get_name(arg);
                    if (strcmp(tname, args[i]) == 0) {
                        score++;
                    } else {
                        IL2CPP_LOGI("Argument at index %d didn't matched requested argument!\n\tRequested: %s\n\tActual: %s\nnSkipping function...", i, args[i], tname);
                        score = 0;
goto skip;
                    }
                }
            }
        }
        skip:

        if(score == argsCount)
        {
            IL2CPP_LOGD("%s - [%s] %s::%s: %p", image, namespaze, clazz, name, *method);
            return *method;
        }

        method = (void **) il2cpp_class_get_methods(klass, &iter);
    }
    IL2CPP_LOGE("Cannot find function %s in class %s!", name, clazz);
    return 0;
}
// ================================================================================================================ //
size_t Il2CppGetFieldOffset(const char *image, const char *namespaze, const char *clazz, const char *name) {
    void *img = Il2CppGetImageByName(image);
    if(!img) {
        IL2CPP_LOGE("Can't find image %s!", image);
        return -1;
    }
    void *klass = Il2CppGetClassType(image, namespaze, clazz);
    if(!klass) {
        IL2CPP_LOGE("Can't find class %s for field %s!", clazz, name);
        return -1;
    }

    void *field = il2cpp_class_get_field_from_name(klass, name);
    if(!field) {
        IL2CPP_LOGE("Can't find field %s in class %s!", name, clazz);
        return -1;
    }
    auto result = il2cpp_field_get_offset(field);
    IL2CPP_LOGD("%s - [%s] %s::%s: %p", image, namespaze, clazz, name, (void *) result);
    return result;
}
// ================================================================================================================ //
bool Il2CppIsAssembliesLoaded() {
    size_t size;
    void **assemblies = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &size);

    return size != 0 && assemblies != 0;
}
// ================================================================================================================ //