#pragma once

// Temporary crash-attribution aid.
//
// g_diagStage / g_diagSub are written by every init step (see CODM.h,
// Il2Cpp.cpp, Main.cpp) and read from inside the fatal-signal handler, so a
// death that produces no logcat tombstone can still be attributed to an init
// step by reading the persisted record from the app's external files dir.
//
// Stage values:
//    1  JNI_OnLoad finished (library resident)
//    2  native_Init called, init thread created
//    3  init thread running
//    4  /proc/self/maps base-address poll   (sub 1=inside scan, 2=scan done/sleeping, 3=slept)
//    5  libil2cpp base found
//    6  Il2CppAttach                        (sub = dlopen retry count, 100 = dlsym phase)
//    7  attach finished, waiting for managed bootstrap
//    8  symbol resolve loop                 (sub = attempt number)
//    9  essentials resolved, publishing bInitDone
//   10  draw/aim thread created
//   20  draw/aim thread running

extern volatile int g_diagStage;
extern volatile int g_diagSub;

// (Re)installs the diagnostic handlers for fatal signals and opens the
// output record. Safe to call more than once: an earlier handler that is
// already ours is never re-chained.
void DiagInstall();

// Library base address of libnino.so itself (for offline symbolization of
// the persisted backtrace).
void *DiagNinoBase();

// Opens the record inside an explicitly supplied directory (the Java-side
// getExternalFilesDir result). No-op when the record is already open.
void DiagOpenAt(const char *dir);

// Current record descriptor (-1 when no record could be opened).
int DiagFd();
