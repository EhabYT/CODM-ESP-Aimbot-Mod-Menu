#include "Includes.h"
#include "CODM.h"

#include <signal.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <unwind.h>

bool titleValid = false;

// --------------------------------------------------------------------------- //
// Temporary crash attribution (see Diag.h). Several deaths of the game process
// arrive as a bare "exited due to signal (11)" with an empty crash buffer, so
// logcat cannot say which init step was running. The handler below persists
// signal info, the faulting pc, a frame-pointer unwind and /proc/self/maps to
// the app's own files directory using only async-signal-safe calls, then
// chains to whatever handler was installed before it.
// --------------------------------------------------------------------------- //
volatile int g_diagStage = 0;
volatile int g_diagSub = 0;

namespace {
    int g_diagFd = -1;
    void *g_diagNinoBase = 0;
    struct sigaction g_diagPrev[64];
    uint8_t g_diagAltStack[64 * 1024];
    bool g_diagAltReady = false;

    const int kDiagSigs[] = {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE};
    const int kDiagSigCount = 5;

    void diagWriteAll(int fd, const char *buf, size_t n) {
        while (n) {
            ssize_t w = write(fd, buf, n);
            if (w <= 0) break;
            buf += (size_t) w;
            n -= (size_t) w;
        }
    }

    struct DiagUnwind {
        uintptr_t pcs[40];
        int n;
    };

    _Unwind_Reason_Code diagUnwindCb(struct _Unwind_Context *ctx, void *arg) {
        DiagUnwind *u = (DiagUnwind *) arg;
        if (u->n < 40)
            u->pcs[u->n++] = (uintptr_t) _Unwind_GetIP(ctx);
        return _URC_NO_REASON;
    }

    void diagHandler(int sig, siginfo_t *si, void *ucp) {
        // FIRST: a fault of a thread inside a fault-guarded section (a probe
        // into memory the runtime just unmapped, a stale game pointer in an
        // ESP frame) is not a crash - return to that section's sigsetjmp
        // without writing a record. This must not depend on the chain below:
        // the chain ends at the game's crash SDK, which swallows signals and
        // re-executes the faulting instruction forever - observed as a resolve
        // thread stuck inside its class scan while identical fault records
        // flooded the log. GuardScope itself no longer installs any handler
        // (that raced with this handler and with the watchdog); recovery goes
        // through here, which is re-claimed every few milliseconds.
        if ((sig == SIGSEGV || sig == SIGBUS) && Il2CppDirect::GuardActive()) {
            // ...but a guarded fault still has to leave a trace. Without one
            // a scan that keeps faulting is invisible in the diag file (the
            // records below are never reached, and logcat rotates away in
            // minutes), and a guarded fault is precisely what wedges a thread
            // under houdini - so these lines are how a regression of the
            // page-probe protection gets spotted. Throttled: the first
            // sixteen, then every 256th.
            static volatile sig_atomic_t g_guardRecs = 0;
            int gr = (int) g_guardRecs;
            g_guardRecs = (sig_atomic_t) (gr + 1);
            int gfd = g_diagFd;
            if (gfd >= 0 && (gr < 16 || (gr & 255) == 0)) {
                void *gpc = 0;
                if (ucp) {
#if defined(__aarch64__)
                    gpc = (void *) ((ucontext_t *) ucp)->uc_mcontext.pc;
#elif defined(__arm__)
                    gpc = (void *) ((ucontext_t *) ucp)->uc_mcontext.arm_pc;
#elif defined(__x86_64__)
                    gpc = (void *) ((ucontext_t *) ucp)->uc_mcontext.gregs[REG_RIP];
#endif
                }
                char b[192];
                int gn = snprintf(b, sizeof b, "G sig=%d pc=%p tid=%d stage=%d sub=%d n=%d\n",
                                  sig, gpc, (int) syscall(__NR_gettid),
                                  g_diagStage, g_diagSub, gr);
                if (gn > 0) diagWriteAll(gfd, b, (size_t) gn);
            }
            Il2CppDirect::GuardJump();
        }

        int fd = g_diagFd;
        if (fd >= 0) {
            // Cap the records: a fault that keeps re-executing (the crash SDK
            // swallows the signal, the instruction faults again) used to write
            // a full /proc/self/maps per record - observed 1.55 GB log with
            // 3795 identical records. Only the first few records get the full
            // unwind + maps, later ones are a single cheap line.
            static volatile sig_atomic_t g_diagRecords = 0;
            int rec = (int) g_diagRecords;
            if (rec < 8)
                g_diagRecords = (sig_atomic_t) (rec + 1);

            char name[16] = {0};
            prctl(PR_GET_NAME, name);

            void *pc = 0;
            if (ucp) {
#if defined(__aarch64__)
                pc = (void *) ((ucontext_t *) ucp)->uc_mcontext.pc;
#elif defined(__arm__)
                pc = (void *) ((ucontext_t *) ucp)->uc_mcontext.arm_pc;
#elif defined(__x86_64__)
                pc = (void *) ((ucontext_t *) ucp)->uc_mcontext.gregs[REG_RIP];
#endif
            }

            char line[320];
            int n;
            if (rec >= 8) {
                n = snprintf(line, sizeof line, "D sig=%d pc=%p tid=%d stage=%d (suppressed)\n",
                             sig, pc, (int) syscall(__NR_gettid), g_diagStage);
                if (n > 0) diagWriteAll(fd, line, (size_t) n);
                goto chain;
            }

            n = snprintf(line, sizeof line,
                         "D sig=%d code=%d addr=%p pc=%p tid=%d name=%s stage=%d sub=%d\n",
                         sig, si ? si->si_code : -1, si ? si->si_addr : (void *) 0, pc,
                         (int) syscall(__NR_gettid), name, g_diagStage, g_diagSub);
            if (n > 0) diagWriteAll(fd, line, (size_t) n);

            DiagUnwind u;
            u.n = 0;
            _Unwind_Backtrace(diagUnwindCb, &u);
            for (int i = 0; i < u.n; i += 6) {
                n = snprintf(line, sizeof line, "U %d %p %p %p %p %p %p\n", i,
                             (void *) u.pcs[i],
                             (i + 1 < u.n) ? (void *) u.pcs[i + 1] : (void *) 0,
                             (i + 2 < u.n) ? (void *) u.pcs[i + 2] : (void *) 0,
                             (i + 3 < u.n) ? (void *) u.pcs[i + 3] : (void *) 0,
                             (i + 4 < u.n) ? (void *) u.pcs[i + 4] : (void *) 0,
                             (i + 5 < u.n) ? (void *) u.pcs[i + 5] : (void *) 0);
                if (n > 0) diagWriteAll(fd, line, (size_t) n);
            }

            // Raw maps at the moment of death: every pc above and every library
            // loaded so far can be symbolized offline against these ranges.
            {
            int mfd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
            if (mfd >= 0) {
                diagWriteAll(fd, "M\n", 2);
                char chunk[1024];
                ssize_t r;
                while ((r = read(mfd, chunk, sizeof chunk)) > 0)
                    diagWriteAll(fd, chunk, (size_t) r);
                close(mfd);
            }
            diagWriteAll(fd, "E\n", 2);
            }
        }

    chain:
        ;
        // Chain: the game's own crash handler (CrashSight) still gets its turn.
        if (sig > 0 && sig < 64) {
            struct sigaction &prev = g_diagPrev[sig];
            if (prev.sa_flags & SA_SIGINFO) {
                if (prev.sa_sigaction && prev.sa_sigaction != diagHandler)
                    prev.sa_sigaction(sig, si, ucp);
                else {
                    struct sigaction dfl;
                    memset(&dfl, 0, sizeof dfl);
                    dfl.sa_handler = SIG_DFL;
                    sigaction(sig, &dfl, 0);
                    syscall(__NR_tgkill, getpid(), (pid_t) syscall(__NR_gettid), sig);
                }
            } else if (prev.sa_handler == SIG_IGN) {
                return;
            } else if (prev.sa_handler && prev.sa_handler != SIG_DFL) {
                prev.sa_handler(sig);
            } else {
                struct sigaction dfl;
                memset(&dfl, 0, sizeof dfl);
                dfl.sa_handler = SIG_DFL;
                sigaction(sig, &dfl, 0);
                syscall(__NR_tgkill, getpid(), (pid_t) syscall(__NR_gettid), sig);
            }
        }
    }

    void diagInstallOne(int sig) {
        if (sig <= 0 || sig >= 64) return;
        struct sigaction cur;
        memset(&cur, 0, sizeof cur);
        bool first = true;
        if (sigaction(sig, 0, &cur) == 0) {
            first = !(cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == diagHandler;
            if (!first) {
                // Never chain onto ourselves - that would recurse inside the
                // handler. Anything else (including SIG_DFL) is remembered as
                // the chain target. A SIG_DFL here means somebody explicitly
                // RESET the disposition - with a raised signal that kills the
                // process before any handler can run, which is exactly the
                // silent-death pattern, so it is worth a record line.
                g_diagPrev[sig] = cur;
                bool isDfl = !(cur.sa_flags & SA_SIGINFO) && cur.sa_handler == SIG_DFL;
                if (g_diagFd >= 0 && isDfl && sig == SIGSEGV) {
                    char b[64];
                    int n = snprintf(b, sizeof b, "DFL sig=%d\n", sig);
                    if (n > 0) diagWriteAll(g_diagFd, b, (size_t) n);
                    LOGW("diag: SIGSEGV disposition was reset to DFL by someone else");
                }
            }
        }
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = diagHandler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(sig, &sa, 0);

        // Verify the install actually stuck; a failure here would explain a
        // record that never contains its "D" line.
        struct sigaction chk;
        memset(&chk, 0, sizeof chk);
        if (sigaction(sig, 0, &chk) == 0) {
            bool ours = (chk.sa_flags & SA_SIGINFO) && chk.sa_sigaction == diagHandler;
            if (!ours && g_diagFd >= 0) {
                char b[64];
                int n = snprintf(b, sizeof b, "FAIL sig=%d\n", sig);
                if (n > 0) diagWriteAll(g_diagFd, b, (size_t) n);
            }
        }
    }
}  // namespace

void *DiagNinoBase() { return g_diagNinoBase; }

int DiagFd() { return g_diagFd; }

void DiagOpenAt(const char *dir) {
    if (g_diagFd >= 0 || !dir || !*dir) return;
    mkdir(dir, 0777);
    char path[512];
    snprintf(path, sizeof path, "%s/chitoge_diag.log", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0) return;
    g_diagFd = fd;
    int n = snprintf(path, sizeof path, "P nino=%p stage=%d\n", g_diagNinoBase, g_diagStage);
    if (n > 0) diagWriteAll(g_diagFd, path, (size_t) n);
}

void DiagInstall() {
    if (g_diagFd < 0) {
        const char *dirs[] = {
                "/sdcard/Android/data/com.activision.callofduty.shooter/files",
                "/sdcard/Download",
        };
        char path[320];
        for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]) && g_diagFd < 0; i++) {
            mkdir(dirs[i], 0777);
            snprintf(path, sizeof path, "%s/chitoge_diag.log", dirs[i]);
            g_diagFd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        }
        if (g_diagFd >= 0) {
            int n = snprintf(path, sizeof path, "P nino=%p stage=%d\n", g_diagNinoBase, g_diagStage);
            if (n > 0) diagWriteAll(g_diagFd, path, (size_t) n);
        }
    }

    if (!g_diagAltReady) {
        stack_t ss;
        memset(&ss, 0, sizeof ss);
        ss.ss_sp = g_diagAltStack;
        ss.ss_size = sizeof g_diagAltStack;
        if (sigaltstack(&ss, 0) == 0)
            g_diagAltReady = true;
    }

    for (int i = 0; i < kDiagSigCount; i++)
        diagInstallOne(kDiagSigs[i]);
}

namespace {
    // The game's crash SDK re-installs its own SIGSEGV handler a moment after
    // startup, which silently displaces the diagnostic handler (observed: the
    // record ends after its header line while the process still dies on
    // signal 11 with an empty crash buffer). A short-lived watchdog re-claims
    // the handlers every 100ms through the crash window, chaining to whatever
    // is currently installed so the game's handler still runs.
    bool g_diagWatchdogStarted = false;

    void *diagWatchdog(void *) {
        // 10 ms cadence: the observed silent deaths are consistent with the
        // disposition being reset to SIG_DFL and the signal raised inside a
        // window shorter than the previous 100 ms re-claim period.
        //
        // The loop runs for the whole life of the process: the crash window is
        // not limited to the first 40 seconds, and a bounded loop left the
        // later deaths unrecorded.
        int reclaimLog = 0;
        for (long i = 0;; i++) {
            // Detect + log a reset BEFORE re-installing so logcat shows who
            // keeps wiping the handler.
            //
            // The handler is only written back when it was actually taken
            // over. Re-installing it unconditionally would replace the
            // game's own crash handler tens of thousands of times a minute
            // and would fight the crash SDK for the whole session.
            bool displaced = false;
            for (int s = 0; s < kDiagSigCount; s++) {
                struct sigaction cur;
                memset(&cur, 0, sizeof cur);
                if (sigaction(kDiagSigs[s], 0, &cur) != 0) continue;
                bool ours = (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == diagHandler;
                if (!ours) {
                    displaced = true;
                    if (kDiagSigs[s] == SIGSEGV && (reclaimLog++ % 100 == 0))
                        LOGW("diag: SIGSEGV handler displaced (reclaim #%d)", reclaimLog);
                }
            }
            if (displaced)
                DiagInstall();
            if (i % 500 == 0 && g_diagFd >= 0) {
                char b[64];
                int n = snprintf(b, sizeof b, "W i=%d stage=%d sub=%d\n",
                                 (int) i, g_diagStage, g_diagSub);
                if (n > 0) diagWriteAll(g_diagFd, b, (size_t) n);
            }
            // A resolve thread wedged mid-attempt stops advancing stage and
            // sub while this loop keeps running - the signature of the
            // houdini fault storm (observed: the scan thread spun forever on
            // one instruction and stage never left 8 for the whole session).
            // Say it once a minute instead of leaving a silent stage-8.
            {
                static int s_lastStage = -1, s_lastSub = -1;
                static long s_stallAt = 0;
                if (g_diagStage != s_lastStage || g_diagSub != s_lastSub) {
                    s_lastStage = g_diagStage;
                    s_lastSub = g_diagSub;
                    s_stallAt = i;
                } else if (g_diagFd >= 0 && i - s_stallAt >= 6000) {
                    char b[80];
                    int n = snprintf(b, sizeof b, "STALL i=%d stage=%d sub=%d\n",
                                     (int) i, g_diagStage, g_diagSub);
                    if (n > 0) diagWriteAll(g_diagFd, b, (size_t) n);
                    s_stallAt = i;
                }
            }
            // The game's crash SDK (and later phases of the game - login,
            // loading, a match start) re-installs SIGSEGV repeatedly, so the
            // reclaim runs at 10 ms for the WHOLE life of the process. The
            // cadence must stay tight: a guarded fault that lands while the
            // SDK is the current handler is swallowed and re-executed forever
            // (stuck scan thread, houdini-style fault dump flooding logcat).
            usleep(10000);
        }
    }
}

namespace {
    void diagStartWatchdogOnce() {
        if (g_diagWatchdogStarted) return;
        g_diagWatchdogStarted = true;
        pthread_t t;
        if (pthread_create(&t, 0, diagWatchdog, 0) == 0)
            pthread_detach(t);
    }
}


extern "C" {
JNIEXPORT jstring
JNICALL
Java_com_gotoubun_Floating_Title(JNIEnv *env, jobject thiz) {
    titleValid = true;
    return env->NewStringUTF(("PMods Sausage"));
}

// Live state of the native side, shown in the menu so the state of the
// engine can be read on the device that runs the game.
JNIEXPORT jstring
JNICALL
Java_com_gotoubun_Floating_Status(JNIEnv *env, jobject thiz) {
    char buf[256];
    snprintf(buf, sizeof buf, "ENGINE: il2cpp=%s | ready=%s | enemies=%d",
             Il2CppLibraryName(), bInitDone ? "yes" : "no", (int) g_espPawns.load());
    return env->NewStringUTF(buf);
}

// Multi-line view of the resolver for the Memory page. Kept separate from
// Status() so the compact Settings line stays one line.
JNIEXPORT jstring
JNICALL
Java_com_gotoubun_Floating_MemoryStatus(JNIEnv *env, jobject thiz) {
    char buf[384];
    snprintf(buf, sizeof buf,
             "ENGINE %s | init=%s | fault=%s\n"
             "RESOLVER direct=%s | ready=%s | types=%d\n"
             "CACHE classes=%d | layouts=%d | enemies=%d",
             Il2CppLibraryName(),
             bInitDone ? "yes" : "no",
             g_engineFaulted ? "yes" : (g_engineStuck ? "stuck" : "no"),
             g_useDirect ? "yes" : "no",
             g_direct.Ready() ? "yes" : "no",
             (int) g_direct.TypeCount(),
             g_direct.CachedClassCount(), g_direct.CachedLayoutCount(),
             (int) g_espPawns.load());
    return env->NewStringUTF(buf);
}

// Full text report: engine state, resolver counters and the resolved config.
// The Java layer adds device/prefs and writes it to a file for adb pull.
JNIEXPORT jstring
JNICALL
Java_com_gotoubun_Floating_Report(JNIEnv *env, jobject thiz) {
    std::string out;
    out.reserve(4096);
    char line[512];

    snprintf(line, sizeof line,
             "ENGINE lib=%s init=%s useDirect=%s faulted=%s stuck=%s\n",
             Il2CppLibraryName(), bInitDone ? "yes" : "no", g_useDirect ? "yes" : "no",
             g_engineFaulted ? "yes" : "no", g_engineStuck ? "yes" : "no");
    out += line;

    snprintf(line, sizeof line,
             "RESOLVER ready=%s types=%d cachedClasses=%d cachedLayouts=%d error=%s\n",
             g_direct.Ready() ? "yes" : "no", (int) g_direct.TypeCount(),
             g_direct.CachedClassCount(), g_direct.CachedLayoutCount(),
             g_direct.LastError()[0] ? g_direct.LastError() : "none");
    out += line;

    int fields = bInitDone ? (int) Fields.size() : -1;
    int methods = bInitDone ? (int) Methods.size() : -1;
    snprintf(line, sizeof line, "LOOKUPS fields=%d methods=%d enemies=%d\n",
             fields, methods, (int) g_espPawns.load());
    out += line;

    out += "CONFIG\n";
    for (auto it = Config.begin(); it != Config.end(); ++it) {
        snprintf(line, sizeof line, "  %s=%llu\n",
                 it->first.c_str(), (unsigned long long) it->second);
        out += line;
    }
    return env->NewStringUTF(out.c_str());
}

// Clears the crash record through the descriptor the signal handler writes to:
// deleting the file instead would leave the handler writing to an unlinked
// inode, so the next crash would still be lost.
JNIEXPORT jboolean
JNICALL
Java_com_gotoubun_Floating_ClearLog(JNIEnv *env, jobject thiz) {
    if (g_diagFd < 0) return JNI_FALSE;
    if (ftruncate(g_diagFd, 0) != 0) return JNI_FALSE;
    lseek(g_diagFd, 0, SEEK_SET);
    const char *hdr = "log cleared from the menu\n";
    diagWriteAll(g_diagFd, hdr, strlen(hdr));
    return JNI_TRUE;
}

// --------------------------------------------------------------------------- //
// Memory page: local pawn health read through the engine layer. The read
// makes one managed call, so the UI thread is attached first and the whole
// walk runs inside the fault guard - a fault disables the engine instead of
// taking the process down (the same contract as the draw path).
// --------------------------------------------------------------------------- //
JNIEXPORT jstring
JNICALL
Java_com_gotoubun_Floating_MemLocalHealth(JNIEnv *env, jobject thiz) {
    char buf[256];
    if (!bInitDone.load()) {
        snprintf(buf, sizeof buf, "LOCAL: engine not ready");
        return env->NewStringUTF(buf);
    }
    if (g_engineFaulted.load()) {
        snprintf(buf, sizeof buf, "LOCAL: engine faulted (disabled)");
        return env->NewStringUTF(buf);
    }

    std::string out = "LOCAL: no pawn (not in a match?)";
    auto read = [&]() {
        uintptr_t pawn = MemOps::LocalPawn();
        if (!pawn) {
            out = "LOCAL: no pawn (not in a match?)";
            return;
        }
        float cur = 0.0f, max = 0.0f;
        if (!MemOps::ReadHealth(pawn, &cur, &max)) {
            out = "LOCAL: health fields unresolved";
            return;
        }
        snprintf(buf, sizeof buf, "LOCAL HP: %.0f / %.0f | god=%s",
                 cur, max, g_cfg.mem_godmode.load() ? "on" : "off");
        out = buf;
    };

    Il2CppEnsureAttached();
    bool ok = true;
    if (g_useDirect) ok = g_direct.Guarded(read);
    else read();
    if (!ok) {
        // One fault is enough: the runtime can be left with a held lock.
        LOGW("mem local read faulted - engine disabled");
        g_engineFaulted = true;
        bInitDone = false;
        out = "LOCAL: fault while reading (engine disabled)";
    }
    return env->NewStringUTF(out.c_str());
}

// Memory page: restore the local pawn to full health. Same guard contract as
// the read above; returns false (instead of writing) when nothing validated.
JNIEXPORT jboolean
JNICALL
Java_com_gotoubun_Floating_MemHealLocal(JNIEnv *env, jobject thiz) {
    if (!bInitDone.load() || g_engineFaulted.load())
        return JNI_FALSE;

    bool healed = false;
    auto heal = [&]() {
        uintptr_t pawn = MemOps::LocalPawn();
        if (pawn)
            healed = MemOps::Heal(pawn);
    };

    Il2CppEnsureAttached();
    bool ok = true;
    if (g_useDirect) ok = g_direct.Guarded(heal);
    else heal();
    if (!ok) {
        LOGW("mem heal faulted - engine disabled");
        g_engineFaulted = true;
        bInitDone = false;
        return JNI_FALSE;
    }
    return healed ? JNI_TRUE : JNI_FALSE;
}

// Memory page: account id of the local pawn through the resolved getter. One
// managed call, so the same attach + fault guard contract as the health read.
JNIEXPORT jstring
JNICALL
Java_com_gotoubun_Floating_MemPlayerId(JNIEnv *env, jobject thiz) {
    if (!bInitDone.load())
        return env->NewStringUTF("ID: engine not ready");
    if (g_engineFaulted.load())
        return env->NewStringUTF("ID: engine faulted (disabled)");

    unsigned long long id = 0;
    auto read = [&]() {
        uintptr_t pawn = MemOps::LocalPawn();
        if (pawn)
            id = MemOps::PlayerId(pawn);
    };

    Il2CppEnsureAttached();
    bool ok = true;
    if (g_useDirect) ok = g_direct.Guarded(read);
    else read();
    if (!ok) {
        LOGW("mem player id faulted - engine disabled");
        g_engineFaulted = true;
        bInitDone = false;
        return env->NewStringUTF("ID: fault while reading (engine disabled)");
    }

    char buf[80];
    if (id)
        snprintf(buf, sizeof buf, "ID: %llu", id);
    else
        snprintf(buf, sizeof buf, "ID: unavailable (no pawn / unresolved)");
    return env->NewStringUTF(buf);
}

// Memory page: compact list of the feature flags the engine is running with.
// Plain atomic reads only - no managed call, safe from the UI thread at any
// time. This is the internal check that a toggle really reached the engine.
JNIEXPORT jstring
JNICALL
Java_com_gotoubun_Floating_FeatureStatus(JNIEnv *env, jobject thiz) {
    std::string feats;
    auto add = [&](const char *name, bool on) {
        if (!on) return;
        if (!feats.empty()) feats += ",";
        feats += name;
    };
    add("line", g_cfg.esp_line.load() != 0);
    add("box", g_cfg.esp_box.load() != 0);
    add("hp", g_cfg.esp_health.load() != 0);
    add("name", g_cfg.esp_name.load() != 0);
    add("dist", g_cfg.esp_distance.load() != 0);
    add("skel", g_cfg.esp_skel.load() != 0);
    add("team", g_cfg.esp_teamid.load() != 0);
    add("alert", g_cfg.esp_alert.load() != 0);
    add("prox", g_cfg.esp_prox.load() != 0);
    add("corners", g_cfg.esp_corners.load() != 0);
    if (feats.empty()) feats = "none";

    char buf[320];
    snprintf(buf, sizeof buf,
             "FEATURES master=%s | %s | aim=%s fov=%d smooth=%d | god=%s | drawn=%d",
             g_cfg.esp_enable.load() ? "on" : "off",
             feats.c_str(),
             g_cfg.aim_aimbot.load() ? "on" : "off",
             g_cfg.aim_size.load(),
             g_cfg.aim_smooth.load(),
             g_cfg.mem_godmode.load() ? "on" : "off",
             (int) g_espPawns.load());
    return env->NewStringUTF(buf);
}
}
void native_onSendConfig(JNIEnv *env, jobject thiz, jstring s, jstring v) {
    const char *config = env->GetStringUTFChars(s, 0);
    const char *value = env->GetStringUTFChars(v, 0);

    // Only pre-seeded keys are accepted (see SeedConfigKeys). operator[] would
    // insert a new node here, mutating the tree while the draw and worker
    // threads are reading it - exactly the corruption that took the process
    // down when a menu toggle raced the first frames after boot.
    auto it = Config.find(config);
    if (it != Config.end())
        it->second = (u_long) strtoul(value, 0, 0);
    else
        LOGI("config key not seeded, ignored: %s", config);

    // Mirror the value into the atomics the render loop reads.
    ConfigSync(config, (u_long) strtoul(value, 0, 0));

    env->ReleaseStringUTFChars(s, config);
    env->ReleaseStringUTFChars(v, value);
}

// The aim worker needs the screen centre for the FOV test even when the
// overlay never draws (aimbot only, FOV ring off). The Java side knows the
// real display size at service start and after a rotation, so it pushes it
// here instead of waiting for the first onCanvasDraw.
void native_setScreenSize(JNIEnv *env, jobject thiz, jint w, jint h) {
    if (w > 0 && h > 0) {
        if (g_screenWidth.load() != w || g_screenHeight.load() != h)
            LOGI("screen size %dx%d", w, h);
        g_screenWidth = w;
        g_screenHeight = h;
    }
}

jclass (*orig_FindClass)(JNIEnv *env, const char *name);
int Register1(JNIEnv *env) {
    JNINativeMethod methods[] = {{"onSendConfig", "(Ljava/lang/String;Ljava/lang/String;)V", (void *) native_onSendConfig},
                                 {"onCanvasDraw", "(Landroid/graphics/Canvas;IIF)V",         (void *) native_onCanvasDraw},
                                 {"setScreenSize", "(II)V",                                 (void *) native_setScreenSize},
                                 {"Status",       "()Ljava/lang/String;",                   (void *) Java_com_gotoubun_Floating_Status},
                                 {"MemoryStatus", "()Ljava/lang/String;",                   (void *) Java_com_gotoubun_Floating_MemoryStatus},
                                 {"Report",       "()Ljava/lang/String;",                   (void *) Java_com_gotoubun_Floating_Report},
                                 {"ClearLog",     "()Z",                                    (void *) Java_com_gotoubun_Floating_ClearLog},
                                 // Memory page: local health read/write + feature list.
                                 {"MemLocalHealth", "()Ljava/lang/String;",                 (void *) Java_com_gotoubun_Floating_MemLocalHealth},
                                 {"MemHealLocal",   "()Z",                                   (void *) Java_com_gotoubun_Floating_MemHealLocal},
                                 {"MemPlayerId",    "()Ljava/lang/String;",                 (void *) Java_com_gotoubun_Floating_MemPlayerId},
                                 {"FeatureStatus",  "()Ljava/lang/String;",                 (void *) Java_com_gotoubun_Floating_FeatureStatus}};


    jclass clazz = env->FindClass("com/gotoubun/Floating");
    if (!clazz)
        return -1;

    if (env->RegisterNatives(clazz, methods, sizeof(methods) / sizeof(methods[0])) != 0)
        return -1;

    return 0;
}

int Register2(JNIEnv *env) {
    JNINativeMethod methods[] = {{"Init",  "(Landroid/content/Context;)V",                   (void *) native_Init}};

    jclass clazz = env->FindClass("com/gotoubun/Launcher");
    if (!clazz)
        return -1;

    if (env->RegisterNatives(clazz, methods, sizeof(methods) / sizeof(methods[0])) != 0)
        return -1;

    return 0;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    JNIEnv *env;
    vm->GetEnv((void **) &env, JNI_VERSION_1_6);
    // Single-threaded moment: no other mod thread or Java callback exists yet,
    // so every Config key can be created here without racing anybody.
    SeedConfigKeys();
    if (Register1(env) != 0)
        return -1;
    if (Register2(env) != 0)
        return -1;

    Dl_info info;
    if (dladdr((void *) JNI_OnLoad, &info) && info.dli_fbase)
        g_diagNinoBase = info.dli_fbase;
    DiagInstall();
    diagStartWatchdogOnce();
    g_diagStage = 1;
    LOGI("nino JNI_OnLoad ok, lib=%p base=%p diagfd=%d", (void *) JNI_OnLoad, g_diagNinoBase, g_diagFd);

    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL
JNI_OnUnload(JavaVM *vm, void *reserved) {
}
