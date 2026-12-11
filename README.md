# CoDM ESP & Aimbot Mod Menu
This project was been shared on a telegram group, I will reshare here publicly so it is more known

![Menu - ESP tab](docs/images/menu-esp.png)

![Menu - Memory tab with the live engine state and report actions](docs/images/menu-memory.png)

# Features
- Auto update
- ESP Player Line, Box, Health, Name, Distance
- Aimbot
- Aim Location
- Arm Target
- Size POV
- Trigger
- AS and AIDE supported
- **Enable Esp** master switch (everything the overlay draws is behind it; with it
  off the drawing layer is hidden and requests no frames at all)
- **360 Alert** - an enemy inside the proximity radius is announced, also when it is
  behind you (the check uses world distance, not an on-screen projection)
- **Team ID** - the team number `[T2]` of the pawn, next to the name and also when
  Name ESP is off; with the Team ID switch on the account id `#…` follows it, read
  through the `get_PlayerID` getter so an `int` or `long` id is displayed correctly
- Health bar fill is clamped to `[0, max]`, so a respawn or an overshoot cannot draw
  outside the frame or wrap the colour
- **FOV target mode** only considers pawns with a valid projection (never one behind the
  camera); **Visibility Check** keeps the closest-target mode in front of the camera
- The **FOV Radius** limits both target modes: with a radius above 0 the head must project
  inside the ring even for closest-to-distance, so the ring always shows the aim zone
- A pawn **without a head bone** (LOD, respawn, or a build that does not fill the field)
  is still targeted: the aimbot and both target modes project an estimated head height
  above the root instead of dropping the target
- FOV ring driven by the FOV Radius slider in both target modes
- Five-tab layout `Home | ESP | Aimbot | Memory | Settings`: the **Settings**
  tab carries the Colors section (accent theme + 7-colour ESP palette) and, after
  login, the Key System section (status, expiry, HWID, log out); the **Memory**
  tab carries live engine state, report actions and real local-player memory
  operations (health read / heal / god mode, account data reset)
- ESP draw range slider, corner-box style and snapline start (top / middle / bottom)
- Box thickness (1-5) and ESP text size (6-14) sliders
- `RESET MENU POSITION` recovers a panel or icon that was dragged off screen
- Live engine state line and on-device report export (Memory tab)
- Adaptive overlay refresh: 30 FPS while an ESP feature draws, **1 FPS** while only the
  FOV ring is visible, and no frames at all while nothing is drawn (the open panel does
  not request draw frames)
- The drawing layer is hidden completely while there is nothing to show (a full
  screen layer redrawn 60 times per second starves the game and shows up as a freeze)
- A slow frame is logged (`esp frame took … ms`) but never disables the overlay: an
  earlier gap-based watchdog treated the normal no-frame state of a hidden overlay as
  a stuck engine and switched the ESP off on the first draw after reopening the menu

# Menu screens

| Home tab (activation) | ESP tab | Aimbot tab |
|---|---|---|
| ![Key tab](docs/images/menu-key.png) | ![ESP tab](docs/images/menu-esp.png) | ![AIM tab](docs/images/menu-aim.png) |

| Memory tab (state + report) | Settings tab (colors + key system) | |
|---|---|---|
| ![Memory tab](docs/images/menu-memory.png) | ![Settings tab](docs/images/menu-settings.png) | ![Colors section](docs/images/menu-colors.png) |

The tab row is `Home | ESP | Aimbot | Memory | Settings` and scrolls sideways when
the panel is too narrow. The panel starts at a fixed position and grows downwards with
the selected page (short pages end after their last row, long pages stop at the screen
edge and scroll). While no key is accepted only **Home** is reachable - it shows the
activation card (key input, paste, activate, HWID); after login **Home** shows the
license status and the Key System section moves into **Settings**.

The lower half of the **ESP** page holds the tuning controls:

![ESP controls](docs/images/menu-esp-advanced.png)

* `Draw Range` - enemies farther away are skipped before any draw work (50-400 m).
* `Corner Box` - draw eight corner brackets instead of a full rectangle.
* `Box Thickness` - stroke width of the box / corner brackets (1-5).
* `Text Size` - size of the distance and name labels (6-14).
* `Snapline Start` - where the snaplines begin: top, middle or bottom of the screen.

The **Colors** section (in the **Settings** tab) has two independent settings: the accent
colour of the menu itself and the colour used for snaplines, boxes and the skeleton. Both
cycle through their palettes on tap.

The **Settings** tab carries a live line that reports the state of the native side:

```
ENGINE: il2cpp=libunity.so/direct | ready=yes | enemies=3
```

* `il2cpp=` - the library the IL2CPP runtime was reached through.
* `ready=` - `yes` once every symbol the ESP needs was resolved.
* `enemies=` - how many enemies the last frame actually marked.

The **Memory** tab reports the same native state in more detail plus the JVM heap
and has four actions: `REFRESH` re-reads the state, `COPY` puts the full report on
the clipboard, `DUMP` writes `chitoge_report.txt` (engine, resolver counters,
resolved config and preferences) next to the crash log, and `CLEAR CRASH LOG`
truncates the crash record through the native descriptor. Below that it carries the
real memory operations, all of them pointer-validated inside the engine layer:

* **local health line** - the local pawn's `cur / max` health read straight from
  `AttackableTargetInfo` through the resolved offsets (refreshes while the page is
  on screen),
* `READ HP` / `HEAL FULL` - one fresh read, or write `max` back into the health
  slot (`MemLocalHealth` / `MemHealLocal` JNI entry points, guarded by the same
  `sigsetjmp` fault guard as the draw path),
* **God Mode (hold full health)** - the aim worker re-applies max health on every
  tick while the switch is on; switching it off simply stops the writes,
* **FEATURES line** - the feature flags the native engine is actually running
  (`FeatureStatus`), so a toggle can be proven to have reached the engine,
* `RESET ACCOUNT DATA` - removes the local key, saved config and preset from the
  device and re-locks the menu.

The report can be pulled without root:

```
adb pull /sdcard/Android/data/com.activision.callofduty.shooter/files/chitoge_report.txt
```

# CODM 1.0.57 (current build)

The 1.0.57 release of Call of Duty Mobile **does not ship `libil2cpp.so`**. The IL2CPP
runtime is linked into `libunity.so` (247 MB, with a 152 MB `il2cpp` ELF section) and its
API symbols are not exported - neither by the file loader nor by the system linker. A menu
that waits for `libil2cpp.so` therefore never finishes its start-up and every toggle stays
inert while the menu itself keeps working.

This build therefore reaches the runtime through its own metadata structures:

| Step | What happens |
|---|---|
| 1 | `Il2CppAttachAny()` tries `libil2cpp.so`, `libunity.so`, `libmain.so`, `libGameCore.so`, then the system loader |
| 2 | `Il2CppDirect` locates the `Il2CppMetadataRegistration` inside `libunity.so` (signature: the type/method/field tables of the runtime) |
| 3 | The mapped `global-metadata.dat` is located by its file header, indexed by (namespace|name), and one scan of the writable memory collects the class objects that carry exactly those name/namespace string pointers |
| 4 | The class layout is discovered by name (field array and method array, as pointers or as contiguous records) - no hardcoded offsets |
| 5 | Field offsets and the native entry points of the managed methods are read from that |

Every pointer is validated against `/proc/self/maps` before it is dereferenced, and a
`sigsetjmp` guard turns a faulting managed call into a disabled feature instead of a
crashed game. The older `il2cpp C API` path is kept and used automatically on builds that
do export it.

The lookup tables are kept sorted and searched binary, because the scan walks millions of
positions: a linear search there pegged a core and froze the game.

# Running the menu on its own

The menu is a normal Android service, so it can be started without the game to check the
interface and the activation flow:

```
adb install -r -g app/build/outputs/apk/debug/app-debug.apk
adb shell appops set com.gotoubun SYSTEM_ALERT_WINDOW allow
adb shell am start -n com.gotoubun/.MainActivity
```

The overlay icon sits on the right edge, one third down; tapping it opens the panel. With
no game running the engine line reads `ready=no` and `enemies=0` - that is the expected
state. If the panel or icon is dragged out of reach, `RESET MENU POSITION` in the
Settings tab puts both back (icon on the right edge, panel centred).

# Which package to use

| Path | How it is used | Status |
|---|---|---|
| `app/build/outputs/apk/debug/app-debug.apk` | injected into the **original** game APK (rootless injector, virtual space, ...) | **recommended** - the game keeps the original signature and starts normally |
| `CODM_1.0.57_MOD_DIAG.xapk` | the complete re-signed split set, installed as the game | the game starts and then dies with `SIGSEGV` in `UnityMain` a few seconds after the launcher |

The crash of the re-signed set is reproducible on every device and is caused by the
re-signing itself (the original, Activision signed, build boots fine with the very same
content). Everything the package contains is therefore signed and source stamped
consistently, so the structure of the set is correct - but a re-signed game is not a
supported way to run this title.

# Diagnosis

Six defects in the native side were found and fixed. Each one is listed with the
file it lived in and what it broke on a device.

| # | File | Defect | Effect |
|---|---|---|---|
| 1 | `app/src/main/jni/Il2CppDirect.cpp` | `StaticFieldValue()` returned the **static storage block** instead of the **slot** of the field | `BaseWorld::Instance` was read from the first static field of the class. The ESP walked a wrong object: nothing was drawn, or the game died on a bad pointer |
| 2 | `app/src/main/jni/Il2CppDirect.cpp` | `FieldOffset()` returned `0` for "not found" *and* for a real offset `0` | A static field that sits at offset `0` was treated as missing, the resolver never finished and the engine stayed `ready=no` forever |
| 3 | `app/src/main/jni/Il2CppDirect.cpp` | The ranges of `/proc/self/maps` were merged regardless of their permissions | A data address could pass the executable check and be called as a managed method |
| 4 | `app/src/main/jni/Il2Cpp.cpp` | `il2cpp_string_new_utf16` was resolved from the symbol `il2cpp_string_new` | The UTF-16 entry point had the ABI of the other one |
| 5 | `app/src/main/jni/fake_dlfcn.cpp` | The symbol address was computed with a heuristic bias (`sh_addr - sh_offset` of the first PROGBITS section) | A resolved function pointer could point into the wrong place and fault on the first call |
| 6 | `app/src/main/jni/Main.cpp` | The crash watchdog wrote the signal handler back every 10 ms for two minutes, whether it was displaced or not | It fought the crash SDK of the game for the whole start-up window, 48 000 times |

Two build defects came with them:

* `Android.mk` combined `-w` with `-Werror` (with every warning silenced `-Werror`
  can never fire), put the linker flag `-s` into the compiler flags and set
  `LOCAL_ARM_MODE := arm` for the 64 bit build as well.
* `CODM.h` initialised `esp_color` with `0xFFFF3C3C`, a value that does not fit
  into an `int`. That is a narrowing error and only compiled because the build
  used the MS extensions of the compiler - without `-fms-extensions` the file
  does not compile at all.

## What was changed on top of that

* the class lookup is metadata driven instead of a walk over the runtime's
  type table: the mapped `global-metadata.dat` is located by its header and
  indexed once by (namespace|name) (`Il2CppDirect::LocateMetadata()` /
  `BuildTypedefs()`), and one scan of the writable memory collects the class
  objects by the name/namespace pointer pair they carry at +16/+24
  (`ScanClasses()`). A class the runtime has not created yet stays a
  **retryable** miss - throttled to one scan per five seconds - so a later
  resolve round can pick it up instead of failing permanently,
* the static field slot is found through the one **writable** pointer of the
  class object, so a field that is not set yet (the world does not exist before
  the first match) does not block the engine any more,
* the signal handler is only written back when the game actually took it over,
* `Application.mk` pins `APP_PLATFORM := android-21` instead of letting the NDK
  fall back to `android-16`,
* the 400 ms inter-frame watchdog was removed. A hidden overlay produces no frames by
  design, so the first draw after reopening the menu looked like a stuck engine and
  switched the ESP (and the master switch) off. The duration of a frame is still
  measured and logged when it exceeds 250 ms, but it never disables drawing,
* the FOV radius is enforced in **both** target modes: with a radius above 0 the head
  bone has to project inside the ring even in closest-to-distance mode, so the aimbot
  can never pick a target outside the circle the menu shows. Visibility check still
  requires a projection in front of the camera,
* the screen size is pushed to the native side when the service starts and after a
  rotation (`setScreenSize`), not only while the overlay draws. An aim-only setup
  (ring and ESP off) previously left the FOV centre at (0,0), so the circle test
  rejected every target and the aimbot never engaged,
* a ring-only overlay (FOV ring on, radius above 0, no ESP feature) redraws once per
  second instead of at the 30 FPS ESP rate. The open panel no longer requests draw
  frames at all; previously it kept the full-screen layer invalidating at 10 FPS while
  it was open. Measured on MuMu 12 (Android 15, 1600x900), engine not mapped, menu
  open: ring-only 1.0-1.5 % of one core, box ESP enabled 3.0-4.0 %. The same test on
  an injected build exercises the extra per-frame engine work and is expected to be
  higher for box ESP.

# Verification

## Offline verification (no device)

`tools/verify_game_metadata.py` replays the resolver's assumptions against the real
game files (`global-metadata.dat` + `libunity.so`, taken from the `config.arm64_v8a`
split):

```powershell
python tools\verify_game_metadata.py <path\to\global-metadata.dat> <path\to\libunity.so>
```

It parses the metadata header chain and record layouts (type definitions 80 bytes,
fields 10 bytes, methods 42 bytes), checks every field/method the menu needs, then
replicates the registration scan of `Il2CppDirect::Init()` - including the relocation
dump of `libunity.so`, without which every pointer slot of the registration reads as
zero - and validates the first type entries with the same rules the C++ side uses.

Beyond the metadata file, the *runtime* side of the resolver was proven by
disassembling the code in `libunity.so` that builds the structs itself:

* `Il2CppMethodInfoRaw` is **88 bytes**: the writer at `0x323f1a4-0x323f350` allocates
  with `mov w1,#88` and stores every field the C++ header declares at the exact
  offsets used there (`methodPointer@0`, `invoker_method@8`, `name@16`,
  `declaring_type@24`, `return_type@32`, `parameters@40`, `methodDefinition@48`,
  `auxRef@64`, `auxFlags@72`, `token@76`, `flags@80`, `iflags@82`, `slot@84`,
  `parameters_count@86`, `bitflags@87`). The getters for `methodPointer` (`0x321e670`)
  and `invoker_method` (`0x321ffa8`) were disassembled too: both are indexed table
  lookups, confirming `@0`/`@8` semantics. The previously shipped 80-byte layout was
  off by 8 bytes from `token` on and missed `auxRef@64`/`auxFlags@72` entirely - a
  mode-1 (contiguous) method array would have been read with the wrong stride.
* `Il2CppFieldInfoRaw` is **32 bytes** with `offset` at **+24**: the field builder at
  `0x323f610-0x323f69c` allocates `mov w1,#32`, strides by 32 and stores
  `name@0` (metadata string), `type@8`, `parent@16` (the class) and
  `offset@24` (`str w0,[x25,#8]`) - the value comes from the leaf getter at
  `0x3220eb8`, which indexes `registration+88` (`fieldOffsets`) twice:
  `fieldOffsets[typeDefIdx][fieldIdx]`, the very table the offline verifier prints
  (`0xe749598`). The builder also reads `field_count` at `class+184` and
  `typeDef.fieldStart@32`, matching the verifier's derived values.
* `Il2CppClassHead` (`image@0`, `gc_desc@8`, `name@16`, `namespaze@24`) is corroborated
  by the class writers (`0x2f36d3c`, `0x32de64c`) and by every class the scan matches.

Latest run against the 1.0.57 files: `OVERALL: ALL CHECKS PASSED (static/offline)` -
registration at `0xdf0bb80`, 52 237 type definitions, header pairs `string@+24` /
`typeDefinitions@+160` confirmed, name/namespace pointers for `Camera`, `Transform`,
`GameBase.Pawn` and `GameEngine.BaseWorld` printed for the runtime class scan.

This is a static proof of the metadata side only: the class scan
(`ScanClasses()`) and the field/method offsets are observable only inside a running
game process and need the device run below.

## Device run

`tools/verify_modmenu.ps1` collects the whole evidence chain in one run: the
package state, the process of the game, the library inside that process, the
menu log, the native crash record, the engine report and a verdict table.

```powershell
# device connected, game running, menu already up
.\tools\verify_modmenu.ps1

# clear the buffer, start the game and give the menu 25 s
.\tools\verify_modmenu.ps1 -Launch -ClearLog -WaitSeconds 25
```

The evidence is written to `.\verify-out` (`logcat.txt`, `maps.txt`,
`chitoge_diag.log`, `chitoge_report.txt`).

The same checks by hand:

```bash
adb devices -l
adb shell pidof com.activision.callofduty.shooter
adb shell getprop ro.product.cpu.abi
adb shell dumpsys package com.activision.callofduty.shooter | grep -i abi
adb shell dumpsys package com.activision.callofduty.shooter | grep -i versionName
adb logcat -d | grep -iE "PMods|Chitoge|SIGSEGV|Fatal signal|avc: *denied"
adb pull /sdcard/Android/data/com.activision.callofduty.shooter/files/chitoge_diag.log
adb pull /sdcard/Android/data/com.activision.callofduty.shooter/files/chitoge_report.txt
```

## Acceptance criteria

| Check | Expected |
|---|---|
| `pidof com.activision.callofduty.shooter` | a pid |
| `libnino.so` in `/proc/<pid>/maps` | the library is loaded in the game process |
| logcat | `nino JNI_OnLoad ok`, `starting Floating service`, `metadata registration at ...`, `global-metadata at ...`, `metadata index: ... type definitions`, `class scan: ... new classes` |
| logcat | no `Fatal signal`, no `SIGSEGV`, no `avc: denied` |
| `chitoge_report.txt` | `init=yes`, `RESOLVER ready=yes` |
| the Settings line of the menu | `ENGINE: il2cpp=libunity.so/direct | ready=yes | enemies=<n>` |
| one toggle at a time | no crash, the value reaches the engine |

A line in `chitoge_diag.log` of the form `D sig=11 ... stage=<n> sub=<n>` names
the init step the process died in; `stage=9` means the engine was already ready.

# Packaging

The 1.0.57 package is a split APK set (base + `config.arm64_v8a` + five asset packs). Two
details matter when the package is rebuilt and re-signed:

| Detail | Why |
|---|---|
| `stamp-cert-sha256` | Unity writes the expected SHA-256 of the **source stamp** signer into the base APK (root) and into every asset pack (root). It must match the certificate that signed the source stamp. |
| source stamp | The APK signing block carries a source stamp (`apksigner sign --stamp-signer ...`). Without it the asset packs are not accepted by the runtime. |

The delivered package is signed with `modkey.jks` and stamped with `stampkey.jks`; both
stamps are written into the splits, so the set stays internally consistent.

```powershell
# base
apksigner sign --ks modkey.jks --ks-pass pass:*** --key-pass pass:*** `
               --stamp-signer --ks stampkey.jks --ks-pass pass:*** --key-pass pass:*** base.apk
```

# Chatflow

## Build & Injection Pipeline

```mermaid
flowchart TD
    subgraph SRC["Source"]
        A1["app/src/main/java<br/>MainActivity · Launcher · Floating"]
        A2["app/src/main/jni<br/>Main.cpp · Il2Cpp · Substrate hooks"]
        A3["app/src/main/res + assets"]
    end

    subgraph BUILD["Gradle build — AGP 7.1.0, NDK 21.4.7075529"]
        B1[":app:assembleDebug"]
        B2["libnino.so<br/>armeabi-v7a + arm64-v8a"]
        B3["classes.dex + resources"]
    end

    A1 --> B1
    A2 --> B1
    A3 --> B1
    B1 --> B2
    B1 --> B3

    subgraph INJECT["inject_work pipeline"]
        C1["Decode CODM base APK"]
        C2["Merge lib/ + dex + smali hook<br/>Launcher.Init(context)"]
        C3["Repack + zipalign"]
        C4["Sign with modkey.jks<br/>apksigner"]
    end

    B2 --> C2
    B3 --> C2
    C1 --> C2
    C2 --> C3
    C3 --> C4
    C4 --> D["game_modded_signed.apk<br/>install on device"]
```

## Runtime Flow

```mermaid
sequenceDiagram
    autonumber
    participant G as CODM process
    participant L as Launcher.java
    participant N as libnino.so
    participant F as Floating service
    participant E as Native engine

    G->>L: Launcher.Init(context) from patched smali
    L->>N: System.loadLibrary("nino")
    N->>N: JNI_OnLoad → RegisterNatives
    L->>N: native Init(context)
    L->>F: startService(Floating)
    F->>F: Settings.canDrawOverlays() check
    F->>F: CreateIcon + CreateLayout + CreateCanvas

    loop 30 FPS while an ESP feature draws, 1 FPS for the ring only, none otherwise
        F->>E: onCanvasDraw(canvas, w, h, density)
        E->>E: attach the thread to the IL2CPP runtime
        E->>G: read player state through the resolved entry points
        E-->>F: draw ESP line / box / health / name / distance
    end

    F->>E: onSendConfig(key, value) on toggle
    Note over E: Config map updated → aimbot and ESP behavior changes
```

## Activation Gate

```mermaid
flowchart LR
    A["Menu toggle / slider"] --> B{"isActivated()"}
    B -- "yes" --> C["UpdateConfiguration(key, value)"]
    B -- "no" --> G["value forced to 0"]
    G --> C
    C --> D["native onSendConfig"]
    D --> E["Config[key] = value"]
    E --> F["Engine loop reads Config"]
```

## Key Validation

```mermaid
flowchart TD
    K["16-char key input"] --> N["normalizeKey: trim / uppercase / strip dashes"]
    N --> L{"length == 16 and charset valid?"}
    L -- "no" --> X["STATUS: INVALID KEY"]
    L -- "yes" --> H["FNV-1a hash of 12-char payload mod 32^4"]
    H --> M{"checksum == last 4 chars?"}
    M -- "no" --> X
    M -- "yes" --> S["setActivated()<br/>activated=1 + timestamp"]
    S --> P["PushSavedConfig() → native"]
    P --> U["All tabs unlocked<br/>30-day license (status in Settings)"]
```

# Credits
Pmods Sausage

# DISCLAIMER
**THE SOURCE IS OLD AND MAY NOT WORK ON LATEST VERSION DUE TO CHANGES. YOU MUST UPDATE AND FIX CODES BY YOURSELF! NO QUESTION ASKED!**

**THIS PROJECT IS FOR EDUCATIONAL USE ONLY. WE DO NOT CONDONE THIS PROJECT BEING USED TO GAIN AN ADVANTAGE AGAINST OTHER PEOPLE. WE ARE NOT RESPONSIBLE FOR ANY DAMAGES**
