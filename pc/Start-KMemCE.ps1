param(
    [int]$Port = 52736,
    [string]$Target = "",
    [string]$AdbPath = "",
    [string]$CePath = "D:\Cheat Engine\cheatengine-x86_64.exe",
    [switch]$NoPagedOnly,
    [switch]$NoKernelDrv,
    [switch]$LaunchCE,
    [switch]$VerboseLog
)

$ErrorActionPreference = "Stop"

if ($AdbPath -and (Test-Path $AdbPath)) {
    $AdbExe = $AdbPath
} elseif (Get-Command adb -ErrorAction SilentlyContinue) {
    $AdbExe = (Get-Command adb).Source
} elseif (Test-Path (Join-Path $env:USERPROFILE "bin\adb\adb.exe")) {
    $AdbExe = Join-Path $env:USERPROFILE "bin\adb\adb.exe"
} else {
    Write-Host "[ERR] adb.exe not found. Add adb to PATH or pass -AdbPath <path>." -ForegroundColor Red
    exit 1
}

$CeExe = $CePath
$RootDir = Split-Path $PSScriptRoot -Parent
$DrvLocal = Join-Path $RootDir "driver\kmem_drv.ko"
$HelperLocal = Join-Path $RootDir "kmem_helper"
$SpeedLocal = Join-Path $RootDir "speed\uid_speed.ko"

function Invoke-Adb {
    param([string[]]$ArgsList)
    if ($script:SelectedTarget) {
        & $AdbExe -s $script:SelectedTarget @ArgsList
    } else {
        & $AdbExe @ArgsList
    }
}

$script:SelectedTarget = $Target
if (-not $script:SelectedTarget) {
    $lines = & $AdbExe devices | Select-String -Pattern "\tdevice$"
    if ($lines.Count -gt 0) {
        $script:SelectedTarget = ($lines[0].Line -split "\s+")[0].Trim()
    }
}

if (-not $script:SelectedTarget) {
    $manual = Read-Host "Enter wireless ADB address (e.g. 192.168.1.100:5555)"
    if (-not $manual) { exit 1 }
    & $AdbExe connect $manual
    $script:SelectedTarget = $manual.Trim()
}

Write-Host "[*] Target device: $script:SelectedTarget" -ForegroundColor Green
$idOut = (Invoke-Adb @("shell", "id") | Out-String).Trim()
if ($idOut -notmatch "uid=0") {
    Write-Host "[ERR] Current adbd is not root ($idOut). Enable Root ADB first." -ForegroundColor Red
    exit 1
}

$stage = Join-Path $env:TEMP "kmem_ce_stage"
New-Item -ItemType Directory -Path $stage -Force | Out-Null
try {
    Invoke-Adb @("shell", "mkdir -p /data/1") | Out-Null
    if (Test-Path $HelperLocal) {
        Copy-Item $HelperLocal (Join-Path $stage "kmem_helper") -Force
        Invoke-Adb @("push", (Join-Path $stage "kmem_helper"), "/data/1/kmem_helper") | Out-Null
        Invoke-Adb @("shell", "chmod 755 /data/1/kmem_helper") | Out-Null
    }
    if ((-not $NoKernelDrv) -and (Test-Path $DrvLocal)) {
        Copy-Item $DrvLocal (Join-Path $stage "kmem_drv.ko") -Force
        Invoke-Adb @("push", (Join-Path $stage "kmem_drv.ko"), "/data/1/kmem_drv.ko") | Out-Null
    }
    if (Test-Path $SpeedLocal) {
        Copy-Item $SpeedLocal (Join-Path $stage "uid_speed.ko") -Force
        Invoke-Adb @("push", (Join-Path $stage "uid_speed.ko"), "/data/1/uid_speed.ko") | Out-Null
    }
} finally {
    Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
}

$drvLoadedByUs = $false
try {
    if (-not $NoKernelDrv) {
        $hasDev = (Invoke-Adb @("shell", "[ -e /dev/kmem_drv ] && echo YES || echo NO") | Out-String).Trim()
        if ($hasDev -ne "YES") {
            Write-Host "[*] Loading kernel driver /data/1/kmem_drv.ko..." -ForegroundColor Cyan
            Invoke-Adb @("shell", "insmod /data/1/kmem_drv.ko")
            if ($LASTEXITCODE -ne 0) { throw "Failed to insmod kmem_drv.ko" }
            $drvLoadedByUs = $true
        }
        $devCheck = (Invoke-Adb @("shell", "ls -l /dev/kmem_drv") | Out-String).Trim()
        Write-Host "[+] Driver ready: $devCheck" -ForegroundColor Green
    }

    Invoke-Adb @("forward", "tcp:$Port", "tcp:$Port") | Out-Null
    Write-Host "[+] ADB forward ready: 127.0.0.1:$Port -> device:$Port" -ForegroundColor Green
    Write-Host "    In Cheat Engine: Select Process -> Network -> Host: 127.0.0.1  Port: $Port" -ForegroundColor Yellow
    Write-Host "    Press Ctrl+C to stop server, unload kmem_drv, and remove port forwarding." -ForegroundColor DarkGray

    if ($LaunchCE -and (Test-Path $CeExe)) {
        Start-Process -FilePath $CeExe | Out-Null
    }

    $srvArgs = "/data/1/kmem_helper --ceserver --port $Port"
    if ($NoPagedOnly) { $srvArgs += " --no-paged-only" } else { $srvArgs += " --paged-only" }
    if ($NoKernelDrv) { $srvArgs += " --no-drv" }
    if ($VerboseLog) { $srvArgs += " --verbose" }

    Invoke-Adb @("shell", $srvArgs)
} finally {
    Write-Host "`n[*] Cleaning up device and ADB state..." -ForegroundColor Cyan
    try { Invoke-Adb @("shell", "pkill -f 'kmem_helper --ceserver' 2>/dev/null || true") | Out-Null } catch {}
    try { Invoke-Adb @("shell", "if [ -e /proc/uid_speed ]; then echo 'off' > /proc/uid_speed 2>/dev/null || true; fi") | Out-Null } catch {}
    if ($drvLoadedByUs) {
        try { Invoke-Adb @("shell", "rmmod kmem_drv 2>/dev/null || true") | Out-Null } catch {}
    }
    try { Invoke-Adb @("forward", "--remove", "tcp:$Port") | Out-Null } catch {}
    Write-Host "[+] Cleanup complete." -ForegroundColor Green
}
