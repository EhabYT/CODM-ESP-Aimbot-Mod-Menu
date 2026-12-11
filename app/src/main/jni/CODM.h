#include "Includes.h"
#include "Tools.h"
#include "Engine/Canvas.h"
#include "fake_dlfcn.h"
#include "Il2Cpp.h"
#include "Il2CppDirect.h"
#include "Vector2.hpp"
#include "Vector3.hpp"
#include "Quaternion.hpp"
#include <atomic>
//extern void StartRuntimeHook(const char *);
// ================================================================================================================================ //
#define SLEEP_TIME 1000LL / 60LL

std::map<std::string, u_long> Config;

// Mirror of the toggles in plain atomics: the render loop must not touch the
// string keyed map.
struct ConfigFast {
    std::atomic<int> esp_line{0};
    std::atomic<int> esp_box{0};
    std::atomic<int> esp_health{0};
    std::atomic<int> esp_name{0};
    std::atomic<int> esp_distance{0};
    std::atomic<int> esp_skel{0};
    std::atomic<int> esp_enable{1};   // master switch, on by default
    std::atomic<int> esp_alert{0};
    std::atomic<int> esp_prox{0};
    std::atomic<int> esp_proxrad{50};
    std::atomic<int> esp_maxdist{250};
    std::atomic<int> esp_linestart{0};   // 0 = top, 1 = middle, 2 = bottom
    std::atomic<int> esp_corners{0};
    // The ARGB value does not fit into a positive int, so the cast is
    // explicit: without it the initialisation is a narrowing error that only
    // compiles with the MS extensions of the compiler.
    std::atomic<int> esp_color{static_cast<int>(0xFFFF3C3C)};
    std::atomic<int> esp_thick{2};
    std::atomic<int> esp_textsize{8};
    std::atomic<int> esp_teamid{0};
    std::atomic<int> aim_aimbot{0};
    std::atomic<int> aim_location{0};
    std::atomic<int> aim_target{0};
    std::atomic<int> aim_size{0};
    std::atomic<int> aim_trigger{0};
    std::atomic<int> aim_fovring{0};
    std::atomic<int> aim_vischeck{0};
    std::atomic<int> aim_smooth{20};
    // Memory page: keeps the local pawn at full health while enabled. Written
    // by the aim worker every tick; switching it off stops the writes.
    std::atomic<int> mem_godmode{0};
};
ConfigFast g_cfg;

void ConfigSync(const char *key, u_long value) {
    int v = (int) value;
    if (!strcmp(key, "ESP::LINE")) g_cfg.esp_line = v;
    else if (!strcmp(key, "ESP::BOX")) g_cfg.esp_box = v;
    else if (!strcmp(key, "ESP::HEALTH")) g_cfg.esp_health = v;
    else if (!strcmp(key, "ESP::NAME")) g_cfg.esp_name = v;
    else if (!strcmp(key, "ESP::DISTANCE")) g_cfg.esp_distance = v;
    else if (!strcmp(key, "ESP::SKEL")) g_cfg.esp_skel = v;
    else if (!strcmp(key, "ESP::ENABLE")) g_cfg.esp_enable = v;
    else if (!strcmp(key, "ESP::ALERT")) g_cfg.esp_alert = v;
    else if (!strcmp(key, "ESP::PROX")) g_cfg.esp_prox = v;
    else if (!strcmp(key, "ESP::PROXRAD")) g_cfg.esp_proxrad = v;
    else if (!strcmp(key, "ESP::MAXDIST")) g_cfg.esp_maxdist = v;
    else if (!strcmp(key, "ESP::LINESTART")) g_cfg.esp_linestart = v;
    else if (!strcmp(key, "ESP::CORNERS")) g_cfg.esp_corners = v;
    else if (!strcmp(key, "ESP::COLOR")) g_cfg.esp_color = v;
    else if (!strcmp(key, "ESP::THICK")) g_cfg.esp_thick = v;
    else if (!strcmp(key, "ESP::TEXTSIZE")) g_cfg.esp_textsize = v;
    else if (!strcmp(key, "ESP::TEAMID")) g_cfg.esp_teamid = v;
    else if (!strcmp(key, "AIM::AIMBOT")) g_cfg.aim_aimbot = v;
    else if (!strcmp(key, "AIM::LOCATION")) g_cfg.aim_location = v;
    else if (!strcmp(key, "AIM::TARGET")) g_cfg.aim_target = v;
    else if (!strcmp(key, "AIM::SIZE")) g_cfg.aim_size = v;
    else if (!strcmp(key, "AIM::TRIGGER")) g_cfg.aim_trigger = v;
    else if (!strcmp(key, "AIM::FOVRING")) g_cfg.aim_fovring = v;
    else if (!strcmp(key, "AIM::VISCHECK")) g_cfg.aim_vischeck = v;
    else if (!strcmp(key, "AIM::SMOOTH")) g_cfg.aim_smooth = v;
    else if (!strcmp(key, "MEM::GODMODE")) g_cfg.mem_godmode = v;
}

// Every key the process will ever touch is created here. JNI_OnLoad runs
// single-threaded while libnino is still loading, before the menu, the draw
// loop or the worker threads exist. std::map::operator[] inserts on first
// access, so letting the draw thread and the worker thread create keys on
// demand means two threads mutating the same tree at once - the tree corrupts
// and the whole game process dies mid-boot. After this seeding, operator[]
// only reads or updates an existing node.
void SeedConfigKeys() {
    static const char *keys[] = {
        "ESP::LINE", "ESP::BOX", "ESP::HEALTH", "ESP::NAME", "ESP::DISTANCE",
        "ESP::SKEL", "ESP::PROX", "ESP::PROXRAD",
        "ESP::MAXDIST", "ESP::LINESTART", "ESP::CORNERS",
        "ESP::COLOR", "ESP::THICK", "ESP::TEXTSIZE",
        "ESP::ENABLE", "ESP::ALERT", "ESP::TEAMID",
        "AIM::AIMBOT", "AIM::LOCATION", "AIM::TARGET", "AIM::SIZE", "AIM::TRIGGER",
        "AIM::FOVRING", "AIM::SMOOTH", "AIM::VISCHECK", "AIM::KEYBIND",
        "MEM::GODMODE",
        "icon_opacity", "icon_size", "menu_opacity", "ui_scale",
    };
    for (auto k : keys)
        Config[std::string(k)] = 0;
}

// Written by the service UI thread (start-up, rotation, onCanvasDraw) and read
// by the aim worker: an atomic keeps the update visible without a lock.
std::atomic<int> g_screenWidth{0}, g_screenHeight{0};
// Written once by Init_Thread after every lookup succeeded, read every frame by
// the draw thread and the aimbot thread: a plain bool publishes no ordering
// guarantee, so the readers could see the flag before the pointer tables.
std::atomic<bool> bInitDone{false};
// Number of enemies the last draw pass actually marked. Shown in the menu so
// the state can be verified on the device that runs the game.
std::atomic<int> g_espPawns{0};
// Set as soon as a managed call faulted: the runtime may still hold a lock, so
// no further managed call is allowed.
std::atomic<bool> g_engineFaulted{false};
// Set when a single frame took far too long: something inside the runtime is
// stuck and the engine has to be abandoned.
std::atomic<bool> g_engineStuck{false};
int screenWidth = 0, screenHeight = 0;
uintptr_t g_il2cpp;
// ================================================================================================================================ //
std::map<std::string, uintptr_t> Fields;
std::map<std::string, uintptr_t> Methods;

// ---------------------------------------------------------------------------------------------- //
// Engine access layer.
//
// The 1.0.57 build ships no libil2cpp.so and no library exports the il2cpp C
// API (verified in every library of the package and at runtime through the
// system loader as well), so the runtime is reached through its own metadata
// structures. When a build does export the API, that path is used instead.
// ---------------------------------------------------------------------------------------------- //
Il2CppDirect g_direct;
// True when the il2cpp C API is unavailable and the direct resolver is used.
bool g_useDirect = false;

void *EngineFindClass(const char *image, const char *ns, const char *cls) {
    if (g_useDirect)
        return g_direct.FindClass(ns, cls);
    return Il2CppGetClassType(image, ns, cls);
}

uintptr_t EngineFieldOffset(const char *image, const char *ns, const char *cls, const char *field,
                             const char *probe = nullptr) {
    if (g_useDirect) {
        void *k = g_direct.FindClass(ns, cls);
        if (!k) return 0;
        // -1 means "not found"; the map uses 0 for that. A field of an object
        // never sits at offset 0 (the object header is in front of it), so
        // nothing is lost here.
        int32_t off = g_direct.FieldOffset((Il2CppClassHead *) k, field, probe);
        return off > 0 ? (uintptr_t) off : 0;
    }
    return (uintptr_t) Il2CppGetFieldOffset(image, ns, cls, field);
}

// Native entry point of a managed method.
void *EngineMethodPointer(const char *image, const char *ns, const char *cls, const char *method, int argc,
                          const char *probe = nullptr) {
    if (g_useDirect) {
        void *k = g_direct.FindClass(ns, cls);
        if (!k) return nullptr;
        return g_direct.MethodPointer((Il2CppClassHead *) k, method, argc, probe);
    }
    return Il2CppGetMethodOffset(image, ns, cls, method, argc);
}

// Address of the storage of a static field (read the pointer from it).
void *EngineStaticFieldStorage(const char *image, const char *ns, const char *cls, const char *field) {
    if (g_useDirect) {
        void *k = g_direct.FindClass(ns, cls);
        if (!k) return nullptr;
        return g_direct.StaticFieldValue((Il2CppClassHead *) k, field, cls);
    }
    return Il2CppGetStaticFieldHandle(image, ns, cls, field);
}

// Read-only lookups for the wrappers below: they are called concurrently from
// the draw and worker threads, and operator[] is a non-const operation that
// inserts (and mutates the tree) on a miss.
uintptr_t MethodAt(const char *key) {
    auto it = Methods.find(key);
    return it != Methods.end() ? it->second : 0;
}

uintptr_t FieldAt(const char *key) {
    auto it = Fields.find(key);
    return it != Fields.end() ? it->second : 0;
}

void *GetBaseWorldInstanceField();
// Reads a static field through the engine layer (API or direct resolver).
inline void EngineReadStaticField(void *storage, void *out) {
    if (!storage) {
        *(void **) out = 0;
        return;
    }
    if (g_useDirect) {
        // Direct path: the resolver returns the address of the slot itself
        // (the static storage block plus the offset of the field), so the
        // value is the word at that address.
        *(void **) out = *(void **) storage;
        return;
    }
    Il2CppReadStaticField(storage, out);
}
// Resolved once by Init_Thread before bInitDone is published. The previous lazy
// static inside the getter let the draw thread and the worker thread resolve it
// at the same time, and that helper memoizes into a std::map - two threads
// inserting there corrupts it (same crash shape as the Config map).
void *g_BaseWorldInstanceField = 0;


// ================================================================================================================================ //
struct FrameState {
    uintptr_t get_position = 0;
    uintptr_t get_main = 0;
    uintptr_t world_to_screen = 0;
    uintptr_t local_pawn = 0;
    void *camera = 0;
    bool prepared = false;
};

thread_local FrameState g_frame;

// Resolves the entry points used by the frame and drops the cached camera.
inline void PrepareFrame() {
    g_frame.get_position = MethodAt("Transform::get_position");
    g_frame.get_main = MethodAt("Camera::get_main");
    g_frame.world_to_screen = MethodAt("Camera::WorldToScreenPoint");
    g_frame.local_pawn = MethodAt("Gameplay::get_LocalPawn");
    g_frame.camera = 0;
    g_frame.prepared = true;
}

class Transform {
public:
    Vector3 get_position() {
        if (!g_frame.prepared)
            PrepareFrame();
        auto Transform_get_position = (Vector3 (*)(Transform *)) g_frame.get_position;
        if (!Transform_get_position)   // unresolved pointer must never be called
            return {0, 0, 0};
        return Transform_get_position(this);
    }
};

class Component {
public:
    Transform *get_transform() {
        auto Component_get_transform = (Transform *(*)(Component *)) (MethodAt("Component::get_transform"));
        if (!Component_get_transform)
            return 0;
        return Component_get_transform(this);
    }
};

class Camera {
public:
    static Camera *get_main() {
        if (!g_frame.prepared)
            PrepareFrame();
        auto Camera_get_main = (Camera *(*)()) g_frame.get_main;
        if (!Camera_get_main)
            return 0;
        return Camera_get_main();
    }
};

Vector3 WorldToScreen(Vector3 pos) {
    if (!g_frame.prepared)
        PrepareFrame();
    // The camera is the same for the whole frame: fetching it again for every
    // projection was the most expensive call in the render path.
    if (!g_frame.camera) {
        auto Camera_get_main = (Camera *(*)()) g_frame.get_main;
        if (!Camera_get_main)
            return {0, 0, 0};
        g_frame.camera = (void *) Camera_get_main();
    }
    if (!g_frame.camera)
        return {0, 0, 0};
    auto Camera_WorldToScreenPoint = (Vector3 (*)(Camera *, Vector3)) g_frame.world_to_screen;
    if (!Camera_WorldToScreenPoint)
        return {0, 0, 0};
    return Camera_WorldToScreenPoint((Camera *) g_frame.camera, pos);
}

bool isInsideFOV(int x, int y);

uintptr_t GetClosestTarget() {
    uintptr_t result = 0;

    float MaxDist = std::numeric_limits<float>::infinity();

    void *BaseWorld_Instance = 0;
    EngineReadStaticField(GetBaseWorldInstanceField(), &BaseWorld_Instance);
    // The static slot is resolved once at start-up. When the value in it is
    // not the world instance (the game replaced it, the resolver picked the
    // wrong slot), the pointer is checked before it is dereferenced.
    if (BaseWorld_Instance && Tools::IsPtrValid(BaseWorld_Instance)) {
        auto m_Game = *(uintptr_t *) ((uintptr_t) BaseWorld_Instance + FieldAt("BaseWorld::m_Game"));
        if (m_Game && Tools::IsPtrValid((void *) m_Game)) {
            auto Gameplay_get_LocalPawn = (uintptr_t (*)()) (MethodAt("Gameplay::get_LocalPawn"));
            auto LocalPawn = Gameplay_get_LocalPawn ? Gameplay_get_LocalPawn() : (uintptr_t) 0;
            if (LocalPawn && Tools::IsPtrValid((void *) LocalPawn)) {
                Vector3 MyPos{0, 0, 0};

                const uintptr_t localMeshOffset = FieldAt("Pawn::m_Mesh");
                auto local_m_Mesh = localMeshOffset ? *(Transform **) ((uintptr_t) LocalPawn + localMeshOffset) : 0;
                if (local_m_Mesh) {
                    MyPos = local_m_Mesh->get_position();
                }

                auto EnemyPawns = *(List<uintptr_t> **) (m_Game + FieldAt("BaseGame::EnemyPawns"));
                if (!EnemyPawns)
                    EnemyPawns = *(List<uintptr_t> **) (m_Game + FieldAt("BaseGame::AllPawns"));
                if (EnemyPawns) {
                    auto Items = EnemyPawns->getItems();
                    if (Items) {
                        const uintptr_t aliveOffset = FieldAt("Pawn::m_IsAlive");
                        const uintptr_t meshOffset = FieldAt("Pawn::m_Mesh");
                        const uintptr_t headBoneOffset = FieldAt("Pawn::m_HeadBone");
                        const int fovRadius = g_cfg.aim_size.load();
                        const bool visCheck = g_cfg.aim_vischeck.load() != 0;
                        for (int i = 0; i < EnemyPawns->getSize(); i++) {
                            auto Pawn = Items[i];
                            if (Pawn) {
                                // A missing field must not read Pawn+0 as "alive".
                                if (aliveOffset && !*(bool *) (Pawn + aliveOffset))
                                    continue;

                                auto m_Mesh = meshOffset ? *(Transform **) (Pawn + meshOffset) : 0;
                                if (!m_Mesh)
                                    continue;

                                auto RootPos = m_Mesh->get_position();
                                float Distance = Vector3::Distance(MyPos, RootPos);

                                // The FOV radius limits both target modes: the ring
                                // the menu draws is the zone the aimbot uses. A
                                // projection behind the camera never counts as
                                // inside it.
                                if (visCheck || fovRadius > 0) {
                                    auto m_HeadBone = headBoneOffset ? *(Transform **) (Pawn + headBoneOffset) : 0;
                                    // Without a usable head bone the projected point is
                                    // an estimated head height above the root, so a
                                    // pawn whose head bone has not been filled in is
                                    // still targetable instead of never selectable.
                                    Vector3 aimPos;
                                    if (m_HeadBone && Tools::IsPtrValid(m_HeadBone))
                                        aimPos = m_HeadBone->get_position();
                                    else {
                                        aimPos = RootPos;
                                        aimPos.Y += 1.5f;
                                    }
                                    auto aimSc = WorldToScreen(aimPos);
                                    if (aimSc.Z <= 0)
                                        continue;
                                    if (fovRadius > 0 && !isInsideFOV((int) aimSc.X, (int) aimSc.Y))
                                        continue;
                                }

                                if (Distance < MaxDist) {
                                    result = Pawn;
                                    MaxDist = Distance;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    return result;
}

bool isInsideFOV(int x, int y) {
    if (!g_cfg.aim_size.load())
        return true;

    int circle_x = g_screenWidth.load() / 2;
    int circle_y = g_screenHeight.load() / 2;
    int rad = g_cfg.aim_size.load();
    return (x - circle_x) * (x - circle_x) + (y - circle_y) * (y - circle_y) <= rad * rad;
}

uintptr_t GetInsideFOVTarget() {
    uintptr_t result = 0;

    float MaxDist = std::numeric_limits<float>::infinity();

    void *BaseWorld_Instance = 0;
    EngineReadStaticField(GetBaseWorldInstanceField(), &BaseWorld_Instance);
    if (BaseWorld_Instance && Tools::IsPtrValid(BaseWorld_Instance)) {
        auto m_Game = *(uintptr_t *) ((uintptr_t) BaseWorld_Instance + FieldAt("BaseWorld::m_Game"));
        if (m_Game && Tools::IsPtrValid((void *) m_Game)) {
            auto Gameplay_get_LocalPawn = (uintptr_t (*)()) (MethodAt("Gameplay::get_LocalPawn"));
            auto LocalPawn = Gameplay_get_LocalPawn ? Gameplay_get_LocalPawn() : (uintptr_t) 0;
            if (LocalPawn && Tools::IsPtrValid((void *) LocalPawn)) {
                Vector3 MyPos{0, 0, 0};

                const uintptr_t localMeshOffset = FieldAt("Pawn::m_Mesh");
                auto local_m_Mesh = localMeshOffset ? *(Transform **) ((uintptr_t) LocalPawn + localMeshOffset) : 0;
                if (local_m_Mesh) {
                    MyPos = local_m_Mesh->get_position();
                }

                auto EnemyPawns = *(List<uintptr_t> **) (m_Game + FieldAt("BaseGame::EnemyPawns"));
                if (!EnemyPawns)
                    EnemyPawns = *(List<uintptr_t> **) (m_Game + FieldAt("BaseGame::AllPawns"));
                if (EnemyPawns) {
                    auto Items = EnemyPawns->getItems();
                    if (Items) {
                        const uintptr_t aliveOffset = FieldAt("Pawn::m_IsAlive");
                        const uintptr_t meshOffset = FieldAt("Pawn::m_Mesh");
                        const uintptr_t headBoneOffset = FieldAt("Pawn::m_HeadBone");
                        Vector2 v2Middle = Vector2((float) (g_screenWidth.load() / 2), (float) (g_screenHeight.load() / 2));
                        for (int i = 0; i < EnemyPawns->getSize(); i++) {
                            auto Pawn = Items[i];
                            if (Pawn) {
                                // A missing field must not read Pawn+0 as "alive".
                                if (aliveOffset && !*(bool *) (Pawn + aliveOffset))
                                    continue;

                                auto m_HeadBone = headBoneOffset ? *(Transform **) (Pawn + headBoneOffset) : 0;
                                Vector3 headPos;
                                if (m_HeadBone && Tools::IsPtrValid(m_HeadBone)) {
                                    headPos = m_HeadBone->get_position();
                                } else {
                                    // No head bone: project an estimated head height
                                    // so the pawn stays selectable in this mode too.
                                    auto m_Mesh = meshOffset ? *(Transform **) (Pawn + meshOffset) : 0;
                                    if (!m_Mesh || !Tools::IsPtrValid(m_Mesh))
                                        continue;
                                    headPos = m_Mesh->get_position();
                                    headPos.Y += 1.5f;
                                }

                                auto HeadSc = WorldToScreen(headPos);
                                // This mode aims through screen coordinates, so a
                                // pawn behind the camera has no usable position
                                // and must never win the FOV test.
                                if (HeadSc.Z <= 0)
                                    continue;

                                Vector2 v2Loc = Vector2(HeadSc.X, HeadSc.Y);

                                if (isInsideFOV((int) HeadSc.X, (int) HeadSc.Y)) {
                                    float Distance = Vector2::Distance(v2Middle, v2Loc);

                                    if (Distance < MaxDist) {
                                        result = Pawn;
                                        MaxDist = Distance;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    return result;
}
// ================================================================================================================================ //
// FieldInfo* for BaseWorld::Instance, pre-resolved in Init_Thread (see the
// global's declaration for why it must not be resolved lazily here).
void *GetBaseWorldInstanceField() {
    return g_BaseWorldInstanceField;
}

// ---------------------------------------------------------------------------------------------- //
// Local player memory access layer (Memory page). Every helper validates the
// world, the pawn and the health storage before it reads or writes, and
// reports failure instead of touching an address the resolver did not fill
// in - a toggle on the Memory page must never take the process down.
// ---------------------------------------------------------------------------------------------- //
namespace MemOps {
    // Current local pawn, or 0 when the engine is not ready or the pointers
    // along the way do not validate.
    uintptr_t LocalPawn() {
        if (!bInitDone.load() || g_engineFaulted.load())
            return 0;
        uintptr_t gameOff = FieldAt("BaseWorld::m_Game");
        if (!gameOff)
            return 0;
        void *world = 0;
        EngineReadStaticField(GetBaseWorldInstanceField(), &world);
        if (!world || !Tools::IsPtrValid(world))
            return 0;
        auto m_Game = *(uintptr_t *) ((uintptr_t) world + gameOff);
        if (!m_Game || !Tools::IsPtrValid((void *) m_Game))
            return 0;
        auto getLocal = (uintptr_t (*)()) MethodAt("Gameplay::get_LocalPawn");
        if (!getLocal)
            return 0;
        uintptr_t pawn = getLocal();          // managed call: needs an attached thread
        return (pawn && Tools::IsPtrValid((void *) pawn)) ? pawn : 0;
    }

    // AttackableTargetInfo* of a pawn (the health storage), or 0 when any of
    // the offsets is missing or the pointer does not validate.
    uintptr_t HealthInfo(uintptr_t pawn) {
        if (!pawn)
            return 0;
        const uintptr_t infoOff = FieldAt("AttackableTarget::m_AttackableInfo");
        const uintptr_t hpOff = FieldAt("AttackableTargetInfo::m_Health");
        const uintptr_t maxOff = FieldAt("AttackableTargetInfo::m_MaxHealth");
        if (!infoOff || !hpOff || !maxOff)
            return 0;
        auto info = *(uintptr_t *) (pawn + infoOff);
        if (!info || !Tools::IsPtrValid((void *) info))
            return 0;
        return info;
    }

    // Reads cur/max health. False when the fields are not resolved or the
    // stored max is not a sane health value (uninitialised slot).
    bool ReadHealth(uintptr_t pawn, float *cur, float *max) {
        if (cur) *cur = 0.0f;
        if (max) *max = 0.0f;
        uintptr_t info = HealthInfo(pawn);
        if (!info)
            return false;
        const uintptr_t hpOff = FieldAt("AttackableTargetInfo::m_Health");
        const uintptr_t maxOff = FieldAt("AttackableTargetInfo::m_MaxHealth");
        float maxHp = *(float *) (info + maxOff);
        if (!(maxHp > 0.0f) || maxHp >= 1000000.0f)
            return false;
        if (max) *max = maxHp;
        if (cur) *cur = *(float *) (info + hpOff);
        return true;
    }

    // Writes a health value, clamped to [0, max]. False when nothing valid
    // could be written, so the caller can report honestly.
    bool WriteHealth(uintptr_t pawn, float value) {
        uintptr_t info = HealthInfo(pawn);
        if (!info)
            return false;
        const uintptr_t hpOff = FieldAt("AttackableTargetInfo::m_Health");
        const uintptr_t maxOff = FieldAt("AttackableTargetInfo::m_MaxHealth");
        float maxHp = *(float *) (info + maxOff);
        if (!(maxHp > 0.0f) || maxHp >= 1000000.0f)
            return false;
        if (value < 0.0f) value = 0.0f;
        if (value > maxHp) value = maxHp;
        *(float *) (info + hpOff) = value;
        return true;
    }

    // Full heal: cur = max. Used by the HEAL button and by god mode.
    bool Heal(uintptr_t pawn) {
        return WriteHealth(pawn, 1.0e30f);   // clamped to max inside WriteHealth
    }

    // Account id of a pawn through PlayerInfo::get_PlayerID, or 0 when the
    // getter or the PlayerInfo field is unresolved or does not validate.
    unsigned long long PlayerId(uintptr_t pawn) {
        if (!pawn)
            return 0;
        const uintptr_t infoOff = FieldAt("Pawn::m_PlayerInfo");
        auto getPlayerId = (unsigned long long (*)(uintptr_t)) MethodAt("PlayerInfo::get_PlayerID");
        if (!infoOff || !getPlayerId)
            return 0;
        auto info = *(uintptr_t *) (pawn + infoOff);
        if (!info || !Tools::IsPtrValid((void *) info))
            return 0;
        return getPlayerId(info);
    }
}

// ================================================================================================================================ //
void native_onCanvasDraw(JNIEnv *env, jobject obj, jobject canvas, int screenWidth, int screenHeight, float screenDensity) {
    static Canvas *m_Canvas = 0;
    if (!m_Canvas) {
        LOGI("Canvas Object: %p | Width: %d | Height: %d | Density: %f", canvas, screenWidth, screenHeight, screenDensity);
        m_Canvas = new Canvas(env, screenWidth, screenHeight, screenDensity);
    }

    m_Canvas->UpdateCanvas(canvas);

    g_screenWidth = screenWidth;
    g_screenHeight = screenHeight;

    float lineSize = m_Canvas->scaleSize(0.8f);

    if (!bInitDone)
        return;

    // The old guard compared the gap between two draws with a 400 ms limit.
    // A hidden overlay produces no frames for minutes by design, so the first
    // draw after reopening the menu looked like a stuck engine and switched
    // the ESP off (and the master switch with it). The duration of the frame
    // itself is measured instead: a slow frame is logged, never turned into a
    // disabled engine.
    const long long frameStart = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch()).count();

    PrepareFrame();

    // The overlay runs on the service UI thread, which the il2cpp runtime
    // does not know. Every managed call below needs an attached thread.
    Il2CppEnsureAttached();

    // The pawn walk below costs a full enemy-list traversal plus one world-to-screen
    // projection per pawn; skip it entirely when nothing is configured to draw.
    const bool bDrawEsp = g_cfg.esp_line.load() || g_cfg.esp_box.load() || g_cfg.esp_health.load() ||
                          g_cfg.esp_name.load() || g_cfg.esp_distance.load() ||
                          g_cfg.esp_teamid.load() ||
                          g_cfg.esp_skel.load() || g_cfg.esp_alert.load() || g_cfg.esp_prox.load();
    // The ring visualises the FOV radius in both target modes; a radius of 0
    // would draw nothing, so it is not counted as an active overlay.
    const bool bDrawRing = g_cfg.aim_fovring.load() != 0 && g_cfg.aim_size.load() > 0;
    if (!bDrawEsp && !bDrawRing)
        return;

    // SetResolution rewrites the game's display mode; doing it every frame on the
    // GL thread blocks the renderer for a full mode-switch handshake each draw.
    // Only re-issue it when the surface size actually changed.
    static int lastW = 0, lastH = 0;
    static long long lastResolutionChange = 0;
    if (screenWidth != lastW || screenHeight != lastH) {
        long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count();
        // A mode switch blocks the renderer, so it is issued at most once every
        // two seconds - a size that flips every frame would freeze the game.
        if (now - lastResolutionChange > 2000) {
            auto Screen_SetResolution = (void (*)(void *, int, int, bool)) (MethodAt("Screen::SetResolution"));
            if (Screen_SetResolution) {
                Screen_SetResolution(0, screenWidth, screenHeight, true);
                lastResolutionChange = now;
            }
        }
        lastW = screenWidth;
        lastH = screenHeight;
    }

    if (bDrawRing)
        m_Canvas->drawCircle(screenWidth / 2, screenHeight / 2, g_cfg.aim_size.load(), 1.5f, false, ARGB(255, 0, 255, 0));

    if (!bDrawEsp)
        return;

    // The managed calls below run inside a fault guard: a call that faults
    // disables the overlay instead of taking the game down with it.
    auto espFrame = [&]() {
        // Master switch: everything the overlay draws for the ESP is behind it.
        if (!g_cfg.esp_enable.load()) {
            g_espPawns = 0;
            return;
        }
        // BaseWorld::Instance is a static field; its FieldInfo* is resolved once and then
    // re-read directly, so the draw path no longer re-walks image/class/field per frame.
    void *BaseWorld_Instance = 0;
    EngineReadStaticField(GetBaseWorldInstanceField(), &BaseWorld_Instance);
    if (!Tools::IsPtrValid(BaseWorld_Instance)) {
        g_espPawns = 0;
        return;
    }

    auto m_Game = *(uintptr_t *) ((uintptr_t) BaseWorld_Instance + FieldAt("BaseWorld::m_Game"));
    if (!Tools::IsPtrValid((void *) m_Game)) {
        g_espPawns = 0;
        return;
    }

    auto Gameplay_get_LocalPawn = (uintptr_t (*)()) (MethodAt("Gameplay::get_LocalPawn"));
    auto LocalPawn = Gameplay_get_LocalPawn ? Gameplay_get_LocalPawn() : (uintptr_t) 0;
    if (!Tools::IsPtrValid((void *) LocalPawn)) {
        g_espPawns = 0;
        return;
    }

    Vector3 MyPos{0, 0, 0};
    auto local_m_Mesh = *(Transform **) (LocalPawn + FieldAt("Pawn::m_Mesh"));
    if (Tools::IsPtrValid(local_m_Mesh))
        MyPos = local_m_Mesh->get_position();

    // EnemyPawns is the enemy list; AllPawns is the fallback when the build
    // renamed the first one.
    uintptr_t pawnsOffset = FieldAt("BaseGame::EnemyPawns");
    if (!pawnsOffset)
        pawnsOffset = FieldAt("BaseGame::AllPawns");
    auto EnemyPawns = pawnsOffset ? *(List<uintptr_t> **) (m_Game + pawnsOffset) : 0;
    if (!Tools::IsPtrValid(EnemyPawns)) {
        g_espPawns = 0;
        return;
    }

    auto Items = EnemyPawns->getItems();
    if (!Tools::IsPtrValid(Items)) {
        g_espPawns = 0;
        return;
    }

    const uintptr_t meshOffset = FieldAt("Pawn::m_Mesh");
    const uintptr_t headBoneOffset = FieldAt("Pawn::m_HeadBone");
    const uintptr_t playerInfoOffset = FieldAt("Pawn::m_PlayerInfo");
    const uintptr_t isAliveOffset = FieldAt("Pawn::m_IsAlive");
    const uintptr_t attackableInfoOffset = FieldAt("AttackableTarget::m_AttackableInfo");
    const uintptr_t healthOffset = FieldAt("AttackableTargetInfo::m_Health");
    const uintptr_t maxHealthOffset = FieldAt("AttackableTargetInfo::m_MaxHealth");
    const uintptr_t nickNameOffset = FieldAt("PlayerInfo::m_NickName");

    const uintptr_t teamIdOffset = FieldAt("PlayerInfo::m_TeamID");
    auto getPlayerId = (unsigned long long (*)(uintptr_t)) (MethodAt("PlayerInfo::get_PlayerID"));
    const int alertRadius = g_cfg.esp_proxrad.load();
    const int maxDist = g_cfg.esp_maxdist.load();
    const int espColor = g_cfg.esp_color.load();
    const float boxThick = (float) std::max(1, g_cfg.esp_thick.load());
    const float textSize = (float) g_cfg.esp_textsize.load();
    bool alert = false;
    int drawn = 0;
    for (int i = 0; i < EnemyPawns->getSize(); i++) {
        auto Pawn = Items[i];
        if (!Tools::IsPtrValid((void *) Pawn))
            continue;

        // Dead players are skipped only when the build exposes the flag.
        if (isAliveOffset) {
            auto alive = *(bool *) (Pawn + isAliveOffset);
            if (!alive)
                continue;
        }

        // The head bone is optional: without it the root transform is used, so
        // the box still marks the player.
        Transform *head = 0;
        if (headBoneOffset) {
            auto m_HeadBone = *(Transform **) (Pawn + headBoneOffset);
            if (Tools::IsPtrValid(m_HeadBone))
                head = m_HeadBone;
        }
        auto m_Mesh = meshOffset ? *(Transform **) (Pawn + meshOffset) : 0;
        if (!Tools::IsPtrValid(m_Mesh))
            continue;
        if (!head)
            head = m_Mesh;

        // 360 alert / proximity warning: distance only, so it also fires for an
        // enemy behind the camera. A pawn that is off screen has no valid
        // projection, so this must run before the HeadSc.Z check below.
        auto RootPos = m_Mesh->get_position();
        float Distance = Vector3::Distance(MyPos, RootPos);
        if ((g_cfg.esp_alert.load() || g_cfg.esp_prox.load()) && Distance < (float) alertRadius)
            alert = true;

        auto HeadPos = head->get_position();
        auto HeadSc = WorldToScreen(HeadPos);
        auto RootSc = WorldToScreen(RootPos);
        if (HeadSc.Z <= 0)
            continue;
        // The root can be behind the camera while the head is in front, e.g.
        // when a pawn is right on top of the player: its projection is not a
        // usable box anchor.
        const bool rootVisible = RootSc.Z > 0;

        // Draw range: 0 means unlimited, otherwise far pawns are skipped before
        // any of the per-feature work below.
        if (maxDist > 0 && Distance > (float) maxDist)
            continue;

        drawn++;

        if (g_cfg.esp_line.load()) {
            float startX = screenWidth / 2.0f;
            float startY = g_cfg.esp_linestart.load() == 1 ? screenHeight / 2.0f
                         : g_cfg.esp_linestart.load() == 2 ? (float) screenHeight
                         : 0.0f;
            m_Canvas->drawLine(startX, startY, HeadSc.X, screenHeight - HeadSc.Y, lineSize, espColor);
        }
        if (g_cfg.esp_box.load() && rootVisible) {
            float boxHeight = std::fabs(HeadSc.Y - RootSc.Y);
            float boxWidth = boxHeight * 0.65f;
            Vector2 vBox = {HeadSc.X - (boxWidth / 2), HeadSc.Y};
            float left = vBox.X;
            float top = screenHeight - vBox.Y;
            float right = left + boxWidth;
            float bottom = top + boxHeight;

            if (g_cfg.esp_corners.load()) {
                // Corner brackets: only the ends of the box are drawn.
                float cw = std::max(6.0f, boxWidth * 0.25f);
                float ch = std::max(8.0f, boxHeight * 0.15f);
                m_Canvas->drawLine(left, top, left + cw, top, boxThick, espColor);
                m_Canvas->drawLine(left, top, left, top + ch, boxThick, espColor);
                m_Canvas->drawLine(right, top, right - cw, top, boxThick, espColor);
                m_Canvas->drawLine(right, top, right, top + ch, boxThick, espColor);
                m_Canvas->drawLine(left, bottom, left + cw, bottom, boxThick, espColor);
                m_Canvas->drawLine(left, bottom, left, bottom - ch, boxThick, espColor);
                m_Canvas->drawLine(right, bottom, right - cw, bottom, boxThick, espColor);
                m_Canvas->drawLine(right, bottom, right, bottom - ch, boxThick, espColor);
            } else {
                m_Canvas->drawBorder(left, top, boxWidth, boxHeight, boxThick, espColor);
            }
        }
        if (g_cfg.esp_skel.load() && rootVisible) {
            // The head bone and the mesh root are the two bone positions this
            // build exposes: the line is the spine of the skeleton.
            m_Canvas->drawLine(HeadSc.X, screenHeight - HeadSc.Y, RootSc.X, screenHeight - RootSc.Y, lineSize, espColor);
        }
        if (g_cfg.esp_health.load() && attackableInfoOffset && healthOffset && maxHealthOffset) {
            auto m_AttackableInfo = *(uintptr_t *) (Pawn + attackableInfoOffset);
            if (m_AttackableInfo) {
                float CurHP = *(float *) (m_AttackableInfo + healthOffset);
                float MaxHP = *(float *) (m_AttackableInfo + maxHealthOffset);

                // Damage and respawn can briefly report values outside
                // [0, MaxHP]; the fill and its colour have to stay inside the
                // border, so the ratio is clamped before it is used.
                if (MaxHP > 0.0f && MaxHP < 1000000.0f) {
                    if (CurHP < 0.0f) CurHP = 0.0f;
                    if (CurHP > MaxHP) CurHP = MaxHP;
                    float ratio = CurHP / MaxHP;
                    long Color = ARGB(155, std::min((int) (510.0f * (1.0f - ratio)), 255),
                                       std::min((int) (510.0f * ratio), 255), 0);

                    // The head position is already projected for the box: no
                    // extra managed call for the bar anchor.
                    auto mWidth = m_Canvas->scaleSize(35.f);
                    auto mHeight = mWidth * 0.175f;
                    float barX = HeadSc.X - (mWidth / 2);
                    float barY = HeadSc.Y + (mHeight * 2);

                    m_Canvas->drawBox(barX, screenHeight - barY, (ratio * mWidth), mHeight, Color);
                    m_Canvas->drawBorder(barX, screenHeight - barY, mWidth, mHeight, 1.0f, BLACK);
                }
            }
        }
        if (g_cfg.esp_name.load() || g_cfg.esp_distance.load() || g_cfg.esp_teamid.load()) {
            Vector3 BelowRoot = RootPos;
            Vector3 BelowRootSc = WorldToScreen(BelowRoot);
            if (BelowRootSc.Z > 0) {
                std::wstring ws;

                // The player id does not depend on the nickname: Team ID alone
                // must still produce a label.
                if ((g_cfg.esp_name.load() || g_cfg.esp_teamid.load()) && playerInfoOffset) {
                    auto m_PlayerInfo = *(uintptr_t *) (Pawn + playerInfoOffset);
                    if (Tools::IsPtrValid((void *) m_PlayerInfo)) {
                        if (g_cfg.esp_name.load() && nickNameOffset) {
                            auto m_NickName = *(String **) (m_PlayerInfo + nickNameOffset);
                            if (m_NickName)
                                ws += m_NickName->WCString();
                        }
                        // Team number. "Name & Team ESP" promises the team with
                        // the name, so the team shows for either switch; the raw
                        // 32-bit load is correct for int and long fields alike.
                        if ((g_cfg.esp_teamid.load() || g_cfg.esp_name.load()) && teamIdOffset) {
                            auto m_TeamID = *(int *) (m_PlayerInfo + teamIdOffset);
                            if (!ws.empty())
                                ws += L" ";
                            ws += L"[T";
                            ws += std::to_wstring(m_TeamID);
                            ws += L"]";
                        }
                        // Account id, next to the team. The getter returns int or
                        // long; ARM64 leaves a non-negative int zero-extended in
                        // x0, so one 64-bit load covers both layouts.
                        if (g_cfg.esp_teamid.load() && getPlayerId) {
                            auto m_PlayerID = getPlayerId(m_PlayerInfo);
                            if (m_PlayerID) {
                                ws += L" #";
                                ws += std::to_wstring((unsigned long long) m_PlayerID);
                            }
                        }
                    }
                }

                if (g_cfg.esp_distance.load()) {
                    if (!ws.empty())
                        ws += L" [";
                    ws += std::to_wstring((int) Distance);
                    ws += L"m]";
                }

                if (!ws.empty()) {
                    auto mText = m_Canvas->getTextBounds(ws.c_str(), 0, ws.size());
                    m_Canvas->drawText(ws.c_str(), BelowRootSc.X, screenHeight - BelowRootSc.Y + mText->getHeight(), textSize, Align::CENTER, PINK, BLACK);
                }
            }
        }
    }

    if (alert) {
        // A red band at the top of the screen: an enemy is inside the radius.
        m_Canvas->drawBox(0, 0, screenWidth, m_Canvas->scaleSize(4.f), ARGB(190, 255, 40, 40));
        m_Canvas->drawText("ENEMY NEAR", screenWidth / 2.0f, m_Canvas->scaleSize(14.f), 12.f, Align::CENTER, ARGB(255, 255, 60, 60), ARGB(160, 0, 0, 0));
    }

    g_espPawns = drawn;
    };

    if (g_useDirect) {
        static int faults = 0;
        bool ok = g_direct.Guarded(espFrame);
        if (!ok) {
            // One fault is enough: the runtime can be left with a held lock and
            // the next call would hang the game.
            if (++faults == 1)
                LOGW("esp frame faulted - engine disabled");
            g_engineFaulted = true;
            bInitDone = false;
            g_cfg.esp_enable = 0;
            g_espPawns = 0;
        }
    } else {
        espFrame();
    }

    long long spent = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count() - frameStart;
    if (spent > 250)
        LOGW("esp frame took %lld ms", spent);
}

void *Main_Thread(void *) {
    g_diagStage = 20;
    pthread_setname_np(pthread_self(), "ChitogeMain");
    LOGI("Chitoge draw/aim thread started");
    // The aim worker is its own thread; the runtime has to know it.
    Il2CppEnsureAttached();
    while (g_il2cpp) {
        if (g_engineFaulted.load() || g_engineStuck.load())
            break;
        PrepareFrame();
        auto t1 = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

        // The managed calls of the aim worker run inside the same fault guard
        // as the overlay: one fault switches the whole engine off instead of
        // leaving the runtime with a held lock.
        auto aimFrame = [&]() {


        void *BaseWorld_Instance = 0;
        EngineReadStaticField(GetBaseWorldInstanceField(), &BaseWorld_Instance);
        if (BaseWorld_Instance && Tools::IsPtrValid(BaseWorld_Instance)) {
            auto m_Game = *(uintptr_t *) ((uintptr_t) BaseWorld_Instance + FieldAt("BaseWorld::m_Game"));
            if (m_Game && Tools::IsPtrValid((void *) m_Game)) {
                auto Gameplay_get_LocalPawn = (uintptr_t (*)()) (MethodAt("Gameplay::get_LocalPawn"));
                auto LocalPawn = Gameplay_get_LocalPawn ? Gameplay_get_LocalPawn() : (uintptr_t) 0;
                if (LocalPawn && Tools::IsPtrValid((void *) LocalPawn)) {
                    // Memory page: god mode re-applies full health on every
                    // worker tick while the switch is on. Switching it off
                    // simply stops the writes - no other state to unwind.
                    if (g_cfg.mem_godmode.load())
                        MemOps::Heal(LocalPawn);

                    if (g_cfg.aim_aimbot.load()) {
                        bool bTriggerReady = g_cfg.aim_trigger.load() == 0;
                        if (g_cfg.aim_trigger.load() == 1) {
                            auto Pawn_get_IsFiring = (bool (*)(uintptr_t)) (MethodAt("Pawn::get_IsFiring"));
                            bTriggerReady = Pawn_get_IsFiring && Pawn_get_IsFiring(LocalPawn);
                        } else if (g_cfg.aim_trigger.load() == 2) {
                            auto Pawn_IsAiming = (bool (*)(uintptr_t)) (MethodAt("Pawn::IsAiming"));
                            bTriggerReady = Pawn_IsAiming && Pawn_IsAiming(LocalPawn);
                        }
                        if (bTriggerReady) {
                            uintptr_t Target = 0;
                            if (g_cfg.aim_target.load() == 0) {
                                Target = GetClosestTarget();
                            }
                            if (g_cfg.aim_target.load() == 1) {
                                Target = GetInsideFOVTarget();
                            }
                            if (Target) {
                                Vector3 targetPos;
                                bool bHasAimPos = false;
                                const uintptr_t targetHeadOffset = FieldAt("Pawn::m_HeadBone");
                                auto m_HeadBone = targetHeadOffset ? *(Transform **) ((uintptr_t) Target + targetHeadOffset) : 0;
                                if (m_HeadBone && Tools::IsPtrValid(m_HeadBone)) {
                                    targetPos = m_HeadBone->get_position();
                                    bHasAimPos = true;
                                } else {
                                    // No head bone (LOD, respawn, build without the
                                    // field): aim at an estimated head height above
                                    // the root instead of doing nothing.
                                    const uintptr_t targetMeshOffset = FieldAt("Pawn::m_Mesh");
                                    auto m_Mesh = targetMeshOffset ? *(Transform **) ((uintptr_t) Target + targetMeshOffset) : 0;
                                    if (m_Mesh && Tools::IsPtrValid(m_Mesh)) {
                                        targetPos = m_Mesh->get_position();
                                        targetPos.Y += 1.5f;
                                        bHasAimPos = true;
                                    }
                                }
                                if (bHasAimPos) {
                                    if (g_cfg.aim_location.load() == 1) {
                                        targetPos.Y -= 0.2f;
                                    } else if (g_cfg.aim_location.load() == 2) {
                                        targetPos.Y -= 0.4f;
                                    }
                                }

                                if (bHasAimPos) {
                                    auto main = Camera::get_main();
                                    if (main) {
                                        auto mainView = ((Component *) main)->get_transform();
                                        if (mainView) {
                                            auto Pawn_SetAimRotation = (void (*)(uintptr_t, Quaternion)) (MethodAt("Pawn::SetAimRotation"));
                                            if (Pawn_SetAimRotation) {
                                                Vector3 dir = Vector3::Normalized(targetPos - mainView->get_position());
                                                int smooth = g_cfg.aim_smooth.load();
                                                if (smooth > 0) {
                                                    // 0 = snap to the target, 100 = slow glide.
                                                    float alpha = 1.0f - (float) (smooth > 94 ? 94 : smooth) / 100.0f;
                                                    if (alpha < 0.08f) alpha = 0.08f;
                                                    static Vector3 s_dir;
                                                    static bool s_has = false;
                                                    static uintptr_t s_target = 0;
                                                    if (!s_has || s_target != Target) {
                                                        // A new target: start from its direction, no sweep.
                                                        s_dir = dir;
                                                        s_has = true;
                                                        s_target = Target;
                                                    } else {
                                                        s_dir = Vector3::Normalized(Vector3::Lerp(s_dir, dir, alpha));
                                                    }
                                                    dir = s_dir;
                                                }
                                                Pawn_SetAimRotation(LocalPawn, Quaternion::LookRotation(dir, Vector3::Up()));
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        };

        if (g_useDirect) {
            if (!g_direct.Guarded(aimFrame)) {
                LOGW("aim frame faulted - engine disabled");
                g_engineFaulted = true;
                bInitDone = false;
                g_cfg.aim_aimbot = 0;
                break;
            }
        } else {
            aimFrame();
        }
        auto td = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() - t1;
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max(0LL, SLEEP_TIME - td)));
    }
    return 0;
}
// ================================================================================================================================ //

void AutoAdjustResolution(uintptr_t thiz) {
    return;
}

// ================================================================================================================================ //
void *Init_Thread(void *) {
    g_diagStage = 3;
    g_diagSub = 0;
    pthread_setname_np(pthread_self(), "ChitogeInit");
    LOGI("Chitoge init thread started");

    // The 1.0.57 build does not ship a separate libil2cpp.so: the runtime is
    // linked into libunity.so. The old code polled /proc/self/maps for
    // "libil2cpp.so" forever, so the init never finished, bInitDone stayed
    // false and every toggle in the menu did nothing. The API is now looked
    // up in every library that can host it.
    static const char *kIl2CppHosts[] = {"libil2cpp.so", "libunity.so", "libmain.so", "libGameCore.so"};

    int pollN = 0;
    while (!Il2CppReady()) {
        // Re-claim the fatal-signal handlers each pass: the game's crash SDK
        // installs its own and would otherwise leave these deaths unmapped.
        DiagInstall();
        g_diagStage = 4;
        g_diagSub = 1;                     // inside the /proc/self/maps scan
        g_il2cpp = Tools::GetBaseAddress("libunity.so");
        if (!g_il2cpp)
            g_il2cpp = Tools::GetBaseAddress("libil2cpp.so");
        g_diagSub = 2;                     // scan done

        if (!g_useDirect) {
            // The API path is tried first: a build that exports it is used as is.
            if (!Il2CppAttachAny(kIl2CppHosts, (int) (sizeof(kIl2CppHosts) / sizeof(kIl2CppHosts[0])))) {
                if (++pollN <= 5)
                    LOGI("Chitoge maps poll %d base=%p (il2cpp API not exported yet)", pollN, (void *) g_il2cpp);
                if (pollN >= 3) {
                    // This build exports no il2cpp C API at all: switch to the
                    // direct metadata resolver instead of loading libraries
                    // over and over again.
                    g_useDirect = true;
                    Il2CppSetLibraryName("libunity.so/direct");
                    LOGW("il2cpp C API is not exported - using the direct metadata resolver");
                    g_diagSub = 3;         // slept, looping
                    sleep(2);
                    continue;
                }
                g_diagSub = 3;             // slept, looping
                sleep(1);
                continue;
            }
            if (++pollN <= 5)
                LOGI("Chitoge maps poll %d base=%p (il2cpp API from %s)", pollN, (void *) g_il2cpp,
                     Il2CppLibraryName());
            break;
        }

        // This build exports no il2cpp C API, so the runtime is reached through
        // its own metadata structures instead. The scan is cheap now (sorted
        // range lookup) but it still walks megabytes, so it runs every two
        // seconds instead of every second.
        if (g_direct.Init("libunity.so")) {
            LOGI("direct resolver ready: %d types", (int) g_direct.Ready());
            g_direct.Probe("GameBase", "Pawn");
            g_direct.Probe("UnityEngine", "Camera");
            break;
        }
        g_diagSub = 3;                     // slept, looping
        sleep(2);
    }

    g_diagStage = 5;
    g_diagSub = 0;
    LOGI("il2cpp host: %p (%s)", (void *) g_il2cpp, Il2CppLibraryName());

    g_diagStage = 6;
    g_diagSub = 0;
    // The runtime only knows the threads it created; the init worker, the
    // overlay draw callback and the aim worker all have to attach before any
    // managed call.
    Il2CppEnsureAttached();
    g_diagStage = 7;
    g_diagSub = 0;

    sleep(5);

    // Under houdini translation the managed assemblies publish well after
    // libil2cpp itself appears. The old code resolved exactly once after a
    // fixed sleep and published regardless, so a slow boot left this thread
    // and the draw/aim loops jumping through null function pointers - a SIGSEGV
    // at 0x0 that kills the game process seconds after it opens. The lookup
    // therefore repeats until every pointer the ESP path dereferences is
    // present; if a game update ever renames a symbol the menu simply stays
    // functional while ESP/aim stay disabled instead of crashing the process.
    auto ResolveAll = []() {
        Methods["Transform::get_position"] = (uintptr_t) EngineMethodPointer("UnityEngine.dll", "UnityEngine", "Transform", "get_position", 0, "get_position");

        Methods["Camera::get_main"] = (uintptr_t) EngineMethodPointer("UnityEngine.dll", "UnityEngine", "Camera", "get_main", 0, "get_main");

        Methods["Camera::WorldToScreenPoint"] = (uintptr_t) EngineMethodPointer("UnityEngine.dll", "UnityEngine", "Camera", "WorldToScreenPoint", 1, "WorldToScreenPoint");

        Methods["Component::get_transform"] = (uintptr_t) EngineMethodPointer("UnityEngine.dll", "UnityEngine", "Component", "get_transform", 0, "get_transform");

        Methods["Screen::SetResolution"] = (uintptr_t) EngineMethodPointer("UnityEngine.dll", "UnityEngine", "Screen", "SetResolution", 3, "SetResolution");

        Methods["Gameplay::get_LocalPawn"] = (uintptr_t) EngineMethodPointer("Assembly-CSharp.dll", "GameEngine", "GamePlay", "get_LocalPawn", 0, "get_LocalPawn");

        Fields["BaseWorld::m_Game"] = EngineFieldOffset("Assembly-CSharp.dll", "GameEngine", "BaseWorld", "m_Game", "m_Game");
        Fields["BaseGame::AllPawns"] = EngineFieldOffset("Assembly-CSharp.dll", "GameBase", "BaseGame", "AllPawns", "EnemyPawns");
        Fields["BaseGame::EnemyPawns"] = EngineFieldOffset("Assembly-CSharp.dll", "GameBase", "BaseGame", "EnemyPawns", "EnemyPawns");

        Methods["Pawn::SetAimRotation"] = (uintptr_t) EngineMethodPointer("Assembly-CSharp.dll", "GameBase", "Pawn", "SetAimRotation", 1, "SetAimRotation");
        Methods["Pawn::get_IsFiring"] = (uintptr_t) EngineMethodPointer("Assembly-CSharp.dll", "GameBase", "Pawn", "get_IsFiring", 0, "get_IsFiring");
        Methods["Pawn::IsAiming"] = (uintptr_t) EngineMethodPointer("Assembly-CSharp.dll", "GameBase", "Pawn", "IsAiming", 0, "IsAiming");

        Fields["Pawn::m_PlayerInfo"] = EngineFieldOffset("Assembly-CSharp.dll", "GameBase", "Pawn", "m_PlayerInfo", "m_Mesh");
        Fields["Pawn::m_HeadBone"] = EngineFieldOffset("Assembly-CSharp.dll", "GameBase", "Pawn", "m_HeadBone", "m_Mesh");
        Fields["Pawn::m_Mesh"] = EngineFieldOffset("Assembly-CSharp.dll", "GameBase", "Pawn", "m_Mesh", "m_Mesh");
        Fields["Pawn::m_IsAlive"] = EngineFieldOffset("Assembly-CSharp.dll", "GameBase", "Pawn", "m_IsAlive", "m_Mesh");

        Fields["AttackableTarget::m_AttackableInfo"] = EngineFieldOffset("Assembly-CSharp.dll", "GameEngine", "AttackableTarget", "m_AttackableInfo", "m_AttackableInfo");
        Fields["AttackableTargetInfo::m_Health"] = EngineFieldOffset("Assembly-CSharp.dll", "GameEngine", "AttackableTargetInfo", "m_Health", "m_Health");
        Fields["AttackableTargetInfo::m_MaxHealth"] = EngineFieldOffset("Assembly-CSharp.dll", "GameEngine", "AttackableTargetInfo", "m_MaxHealth", "m_Health");

        Fields["PlayerInfo::m_NickName"] = EngineFieldOffset("Assembly-CSharp.dll", "GameEngine", "PlayerInfo", "m_NickName", "m_NickName");
        // The Team ID label must show the team, not the account id: m_TeamID and
        // m_PlayerID share one type in the metadata, so the team number is read
        // as 32 bits (correct for both int and long on little-endian).
        Fields["PlayerInfo::m_TeamID"] = EngineFieldOffset("Assembly-CSharp.dll", "GameEngine", "PlayerInfo", "m_TeamID", "m_TeamID");
        // The numeric player id has no fixed width in the metadata (int or long),
        // so it is read through its getter instead of a raw 8-byte load.
        Methods["PlayerInfo::get_PlayerID"] = (uintptr_t) EngineMethodPointer("Assembly-CSharp.dll", "GameEngine", "PlayerInfo", "get_PlayerID", 0, "get_PlayerID");

        // Must be resolved here, single-threaded: the draw and aimbot threads
        // read it through GetBaseWorldInstanceField() only after publishing.
        g_BaseWorldInstanceField = EngineStaticFieldStorage("Assembly-CSharp.dll", "GameEngine", "BaseWorld", "Instance");
    };

    // Pointers the ESP walk dereferences (function pointers directly, offsets
    // that produce object pointers indirectly). Only the core set blocks the
    // start: a single renamed field used to keep bInitDone false forever, so
    // the menu looked alive while every toggle did nothing. Aim-only entries
    // are checked at their call sites, and the optional ESP entries fall back
    // to a simpler rendering.
    auto EssentialsReady = []() {
        return MethodAt("Gameplay::get_LocalPawn") &&
               MethodAt("Transform::get_position") &&
               MethodAt("Component::get_transform") &&
               MethodAt("Camera::get_main") &&
               MethodAt("Camera::WorldToScreenPoint") &&
               FieldAt("BaseWorld::m_Game") &&
               (FieldAt("BaseGame::EnemyPawns") || FieldAt("BaseGame::AllPawns")) &&
               FieldAt("Pawn::m_Mesh") &&
               g_BaseWorldInstanceField;
    };

    // Names of the core entries that are still missing (for the log).
    auto MissingCore = []() {
        std::string missing;
        auto need = [&](bool ok, const char *name) {
            if (!ok) {
                if (!missing.empty()) missing += ",";
                missing += name;
            }
        };
        need(MethodAt("Gameplay::get_LocalPawn"), "get_LocalPawn");
        need(MethodAt("Transform::get_position"), "get_position");
        need(MethodAt("Component::get_transform"), "get_transform");
        need(MethodAt("Camera::get_main"), "get_main");
        need(MethodAt("Camera::WorldToScreenPoint"), "WorldToScreenPoint");
        need(FieldAt("BaseWorld::m_Game"), "m_Game");
        need(FieldAt("BaseGame::EnemyPawns") || FieldAt("BaseGame::AllPawns"), "EnemyPawns");
        need(FieldAt("Pawn::m_Mesh"), "m_Mesh");
        need(g_BaseWorldInstanceField != 0, "BaseWorld::Instance");
        return missing;
    };

    for (int attempt = 1; ; attempt++) {
        DiagInstall();
        g_diagStage = 8;
        g_diagSub = attempt;
        ResolveAll();
        if (EssentialsReady())
            break;
        if (attempt % 5 == 1)
            LOGI("il2cpp resolve incomplete (attempt %d), missing: %s", attempt, MissingCore().c_str());
        sleep(5);
    }

    // Optional entries: their absence only disables the feature that needs
    // them, never the whole ESP.
    LOGI("optional: headBone=%d playerInfo=%d isAlive=%d health=%d aim=%d teamId=%d",
         FieldAt("Pawn::m_HeadBone") ? 1 : 0,
         FieldAt("Pawn::m_PlayerInfo") ? 1 : 0,
         FieldAt("Pawn::m_IsAlive") ? 1 : 0,
         FieldAt("AttackableTargetInfo::m_Health") ? 1 : 0,
         MethodAt("Pawn::SetAimRotation") ? 1 : 0,
         (FieldAt("PlayerInfo::m_TeamID") || MethodAt("PlayerInfo::get_PlayerID")) ? 1 : 0);

    g_diagStage = 9;
    g_diagSub = 0;
    bInitDone = true;

    // Main_Thread was defined but never started, so the aimbot loop never ran.
    pthread_t tMain;
    pthread_create(&tMain, 0, Main_Thread, 0);
    pthread_detach(tMain);
    g_diagStage = 10;

    return 0;
}

void native_Init(JNIEnv *env, jclass clazz, jobject mContext) {
    g_diagStage = 2;
    g_diagSub = 0;
    // Prefer the system-created app-external directory for the crash record:
    // it needs no storage permission and the Java side re-reads it on the next
    // launch (Launcher.dumpDiagRecord).
    if (mContext) {
        jclass ctxCls = env->GetObjectClass(mContext);
        jmethodID getDir = ctxCls ? env->GetMethodID(ctxCls, "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;") : 0;
        if (getDir) {
            jobject dirObj = env->CallObjectMethod(mContext, getDir, (jstring) 0);
            if (env->ExceptionCheck()) { env->ExceptionClear(); dirObj = 0; }
            if (dirObj) {
                jclass dirCls = env->GetObjectClass(dirObj);
                jmethodID getPath = dirCls ? env->GetMethodID(dirCls, "getAbsolutePath", "()Ljava/lang/String;") : 0;
                jstring jpath = getPath ? (jstring) env->CallObjectMethod(dirObj, getPath) : 0;
                if (env->ExceptionCheck()) { env->ExceptionClear(); jpath = 0; }
                if (jpath) {
                    const char *p = env->GetStringUTFChars(jpath, 0);
                    if (p) { DiagOpenAt(p); env->ReleaseStringUTFChars(jpath, p); }
                }
            }
        } else if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }
    DiagInstall();
    LOGI("Chitoge native_Init dispatch, stage=%d diagfd=%d", g_diagStage, DiagFd());
    pthread_t t;
    pthread_create(&t, 0, Init_Thread, 0);
    pthread_detach(t);
}

