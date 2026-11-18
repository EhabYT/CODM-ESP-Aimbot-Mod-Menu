<#
.SYNOPSIS
    Verifies the CODM mod menu on a connected device.

.DESCRIPTION
    Runs the whole evidence chain of the menu in one go:

      1. device / package state
      2. process of the game (pid) and its ABI
      3. the injected library inside the game process
      4. logcat of the menu (PMods / Chitoge*) and of the crash handler
      5. the native crash record and the engine report of the device
      6. a verdict table with the acceptance criteria

    Nothing is changed on the device except the logcat buffer, which is
    cleared at the start of the run when -ClearLog is given.

.PARAMETER Package
    Package name of the game. Default: com.activision.callofduty.shooter

.PARAMETER Serial
    Serial of the device. Empty = the only connected device.

.PARAMETER OutDir
    Directory for the collected evidence. Default: .\verify-out

.PARAMETER Launch
    Start the game before the run (and wait for the menu to come up).

.PARAMETER WaitSeconds
    How long the menu is given to initialise. Default: 25

.PARAMETER ClearLog
    Clear the logcat buffer before the run.

.EXAMPLE
    .\tools\verify_modmenu.ps1 -Launch -ClearLog
#>
[CmdletBinding()]
param(
    [string]$Package = "com.activision.callofduty.shooter",
    [string]$Serial = "",
    [string]$OutDir = ".\verify-out",
    [switch]$Launch,
    [int]$WaitSeconds = 25,
    [switch]$ClearLog
)

$ErrorActionPreference = "Stop"

function Invoke-Adb {
    param([Parameter(ValueFromRemainingArguments = $true)][string[]]$AdbArgs)
    $all = @()
    if ($Serial) { $all += @("-s", $Serial) }
    $all += $AdbArgs
    & adb @all 2>&1
}

function Invoke-AdbShell {
    param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Command)
    $joined = ($Command -join " ")
    Invoke-Adb "shell" $joined
}

$verdict = New-Object System.Collections.Generic.List[object]

function Add-Verdict {
    param([string]$Check, [bool]$Ok, [string]$Detail)
    $mark = if ($Ok) { "PASS" } else { "FAIL" }
    $script:verdict.Add([pscustomobject]@{ Check = $Check; Result = $mark; Detail = $Detail })
}

if (-not (Get-Command adb -ErrorAction SilentlyContinue)) {
    Write-Error "adb was not found in PATH. Add the platform-tools directory of the Android SDK to PATH."
}

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }
$OutDir = (Resolve-Path $OutDir).Path

Write-Host "== 1. device ==" -ForegroundColor Cyan
$devices = Invoke-Adb "devices" -l
$devices | Out-String | Write-Host
$deviceLines = @($devices | Where-Object { $_ -match "^\S+\s+device" })
if ($deviceLines.Count -eq 0) { Write-Error "no device in 'adb devices'. Connect the device and enable USB debugging." }
if ($Serial -and -not ($devices -match [regex]::Escape($Serial))) { Write-Error "device '$Serial' is not in the list" }

Write-Host "== 2. package ==" -ForegroundColor Cyan
$pkgInfo = Invoke-AdbShell "dumpsys package $Package" | Out-String
$versionLine = ($pkgInfo -split "`n" | Where-Object { $_ -match "versionName|versionCode" } | Select-Object -First 2) -join " | "
Write-Host $versionLine
$abiProp = (Invoke-AdbShell "getprop ro.product.cpu.abi" | Out-String).Trim()
Write-Host "device abi: $abiProp"
$pkgAbis = ($pkgInfo -split "`n" | Where-Object { $_ -match "primaryCpuAbi|secondaryCpuAbi|nativeLibraryDir" } | ForEach-Object { $_.Trim() }) -join " | "
Write-Host $pkgAbis

if ($ClearLog) { Invoke-Adb "logcat" "-c" | Out-Null; Write-Host "logcat buffer cleared" }

if ($Launch) {
    Write-Host "== 3. launch ==" -ForegroundColor Cyan
    Invoke-AdbShell "monkey -p $Package -c android.intent.category.LAUNCHER 1" | Out-Null
    Write-Host "game started, waiting $WaitSeconds s for the menu"
    Start-Sleep -Seconds $WaitSeconds
}

Write-Host "== 4. process ==" -ForegroundColor Cyan
$pid_ = (Invoke-AdbShell "pidof $Package" | Out-String).Trim()
Write-Host "pid: '$pid_'"
$pidOk = $pid_ -match "^\d+$"
Add-Verdict "game process is running" $pidOk "pidof $Package -> '$pid_'"

$maps = ""
if ($pidOk) {
    $maps = (Invoke-AdbShell "su -c 'cat /proc/$pid_/maps'" | Out-String)
    if (-not $maps) { $maps = (Invoke-AdbShell "cat /proc/$pid_/maps" | Out-String) }
    $nino = ($maps -split "`n" | Where-Object { $_ -match "libnino\.so" } | Select-Object -First 3) -join "`n"
    Write-Host "libnino.so mappings:"; if ($nino) { Write-Host $nino } else { Write-Host "  (none)" }
    Add-Verdict "libnino.so is mapped in the game" ([bool]$nino) $(if ($nino) { $nino.Split("`n")[0].Trim() } else { "no mapping found (root needed for /proc/$pid_/maps)" })
    $maps | Out-File -Encoding utf8 (Join-Path $OutDir "maps.txt")
}

Write-Host "== 5. logcat ==" -ForegroundColor Cyan
$log = Invoke-Adb "logcat" "-d" "-v" "time" | Out-String
$log | Out-File -Encoding utf8 (Join-Path $OutDir "logcat.txt")
$menu = ($log -split "`n" | Where-Object { $_ -match "PMods|Chitoge" }) | Select-Object -First 120
Write-Host "menu lines:"; $menu | ForEach-Object { Write-Host "  $_" }

$libOk = $log -match "nino JNI_OnLoad ok"
Add-Verdict "library loaded (JNI_OnLoad)" $libOk $(if ($libOk) { "nino JNI_OnLoad ok" } else { "no JNI_OnLoad line in logcat" })

$menuStarted = $log -match "starting Floating service"
Add-Verdict "menu service started" $menuStarted $(if ($menuStarted) { "starting Floating service" } else { "no 'starting Floating service' line" })

$resolved = $log -match "direct resolver ready|provides the il2cpp API"
Add-Verdict "il2cpp runtime reached" $resolved $(if ($resolved) { "resolver reported the runtime" } else { "no resolver line - the runtime was not reached" })

$missing = ($log -split "`n" | Where-Object { $_ -match "resolve incomplete" } | Select-Object -Last 1)
Add-Verdict "core symbols resolved" (-not $missing) $(if ($missing) { $missing.Trim() } else { "no missing-symbol report" })

$segv = ($log -split "`n" | Where-Object { $_ -match "Fatal signal|SIGSEGV|Fatal crash" } | Select-Object -First 5) -join "`n"
Add-Verdict "no fatal signal in the log" (-not $segv) $(if ($segv) { $segv } else { "clean" })

$denied = ($log -split "`n" | Where-Object { $_ -match "avc: *denied" } | Select-Object -First 5) -join "`n"
Add-Verdict "no SELinux denial" (-not $denied) $(if ($denied) { $denied } else { "clean" })

Write-Host "== 6. records ==" -ForegroundColor Cyan
$filesDir = "/sdcard/Android/data/$Package/files"
foreach ($name in @("chitoge_diag.log", "chitoge_report.txt")) {
    $remote = "$filesDir/$name"
    $local = Join-Path $OutDir $name
    & adb $(if ($Serial) { @("-s", $Serial) }) pull $remote $local 2>&1 | Out-Null
    if (Test-Path $local) {
        Write-Host "--- $name ---"
        Get-Content $local | Select-Object -First 40 | ForEach-Object { Write-Host "  $_" }
    } else {
        Write-Host "--- $name : not on the device ---"
    }
}
$report = Join-Path $OutDir "chitoge_report.txt"
if (Test-Path $report) {
    $ready = (Get-Content $report -Raw) -match "init=yes"
    Add-Verdict "engine initialised (report says init=yes)" $ready "see $report"
}

Write-Host ""
Write-Host "== verdict ==" -ForegroundColor Cyan
$verdict | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
$failed = @($verdict | Where-Object { $_.Result -eq "FAIL" })
Write-Host "evidence: $OutDir"
if ($failed.Count -eq 0) {
    Write-Host "ALPHA works: every check passed." -ForegroundColor Green
    exit 0
} else {
    Write-Host "$($failed.Count) check(s) failed - the first one is the cause to look at." -ForegroundColor Red
    exit 1
}
