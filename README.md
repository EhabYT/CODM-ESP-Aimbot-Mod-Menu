# CoDM ESP & Aimbot Mod Menu
This project was been shared on a telegram group, I will reshare here publicly so it is more known

![](https://i.imgur.com/EpttQ8B.png)

# Features
- Auto update
- ESP Player Line, Box, Health, Name, Distance
- Aimbot
- Aim Location
- Arm Target
- Size POV
- Trigger
- AS and AIDE supported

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

    loop 60 FPS
        F->>E: onCanvasDraw(canvas, w, h, density)
        E->>G: read IL2CPP player state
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
    P --> U["Tabs 1-3 unlocked<br/>30-day license"]
```

# Credits
Pmods Sausage

# DISCLAIMER
**THE SOURCE IS OLD AND MAY NOT WORK ON LATEST VERSION DUE TO CHANGES. YOU MUST UPDATE AND FIX CODES BY YOURSELF! NO QUESTION ASKED!**

**THIS PROJECT IS FOR EDUCATIONAL USE ONLY. WE DO NOT CONDONE THIS PROJECT BEING USED TO GAIN AN ADVANTAGE AGAINST OTHER PEOPLE. WE ARE NOT RESPONSIBLE FOR ANY DAMAGES**
