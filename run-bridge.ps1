param(
    [Parameter(Mandatory = $true)]
    [string]$Serial,
    [int]$Width = 1080,
    [int]$Height = 2640,
    [ValidateSet('i2c', 'usb', 'virtual')]
    [string]$Bus = 'i2c',
    [int]$Port = 39393,
    [string]$Name = 'generic-touchscreen',
    [ValidateSet(0, 90, 180, 270)]
    [int]$Rotation = 0,
    [string]$Mouse = 'off',
    [double]$Sensitivity = 1.5,
    [string]$Viewport = '',
    [switch]$AutoRot,
    [ValidateSet('overlay', 'stylus', 'both')]
    [string]$Cursor = 'overlay',
    [int]$CursorPort = 39394,
    [int]$CursorSize = 36,
    [int]$IdleHideSec = 5,
    [ValidateSet('touch', 'passthrough')]
    [string]$StartMode = 'touch',
    [ValidateSet('auto', 'system', 'direct')]
    [string]$Coords = 'auto'
)

$ErrorActionPreference = 'Stop'
$ProjectRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$Adb = 'D:\DSH\Tools\toolchains\android-sdk\platform-tools\adb.exe'
$Scrcpy = 'D:\DSH\Tools\bin\scrcpy-win64-v5.0.1\scrcpy.exe'
$LocalBin = Join-Path $ProjectRoot 'build\vtouch_daemon'
$LocalDex = Join-Path $ProjectRoot 'build\vtouch_cursor.dex'
$RemoteDir = '/data/local/tmp/vtouch'
$RemoteBin = "$RemoteDir/vtouch_daemon"
$RemoteDex = "$RemoteDir/vtouch_cursor.dex"
$RemoteRot = "$RemoteDir/rotation"

if (!(Test-Path $LocalBin)) {
    throw "Missing binary $LocalBin. Run .\build.ps1 first."
}

Write-Host "Stopping any existing vtouch_daemon / VTouchCursor on $Serial..."
"pkill -x vtouch_daemon 2>/dev/null || true; pkill -f '[V]TouchCursor' 2>/dev/null || true" | & $Adb -s $Serial shell su | Out-Null

Write-Host "Deploying binaries to $RemoteDir..."
& $Adb -s $Serial shell "mkdir -p $RemoteDir"
if ($LASTEXITCODE -ne 0) { throw "mkdir failed" }
& $Adb -s $Serial shell "rm -f $RemoteRot $RemoteRot.tmp"
& $Adb -s $Serial push $LocalBin $RemoteBin
if ($LASTEXITCODE -ne 0) { throw "adb push vtouch_daemon failed" }
& $Adb -s $Serial shell "chmod 755 $RemoteBin"
if ($LASTEXITCODE -ne 0) { throw "chmod failed" }

if ($Cursor -eq 'overlay' -or $Cursor -eq 'both') {
    if (!(Test-Path $LocalDex)) {
        throw "Missing dex $LocalDex. Run .\build.ps1 first."
    }
    & $Adb -s $Serial push $LocalDex $RemoteDex
    if ($LASTEXITCODE -ne 0) { throw "adb push vtouch_cursor.dex failed" }
    & $Adb -s $Serial shell "chmod 644 $RemoteDex"

    Write-Host "Starting VTouchCursor (port=$CursorPort, size=$CursorSize)..."
    "rm -f $RemoteDir/cursor.log; nohup setsid env CLASSPATH=$RemoteDex app_process / VTouchCursor --port $CursorPort --size $CursorSize --rotation-file $RemoteRot >$RemoteDir/cursor.log 2>&1 </dev/null &" | & $Adb -s $Serial shell su
    if ($LASTEXITCODE -ne 0) { throw "Failed to start VTouchCursor" }
    Start-Sleep -Milliseconds 800
}

$extraArgs = "--mouse $Mouse --sensitivity $Sensitivity --cursor $Cursor --cursor-port $CursorPort --idle-hide $IdleHideSec --start-mode $StartMode --coords $Coords --rotation-file $RemoteRot"
if ($Viewport -ne '') {
    $extraArgs += " --viewport $Viewport"
}
if ($AutoRot) {
    $extraArgs += " --auto-rot"
}

Write-Host "Starting vtouch_daemon (${Width}x${Height}, bus=$Bus, port=$Port, $extraArgs)..."
"rm -f $RemoteDir/daemon.log; nohup setsid $RemoteBin --name $Name --width $Width --height $Height --bus $Bus --port $Port --rotation $Rotation $extraArgs >$RemoteDir/daemon.log 2>&1 </dev/null &" | & $Adb -s $Serial shell su
if ($LASTEXITCODE -ne 0) { throw "Failed to start vtouch_daemon" }

Start-Sleep -Milliseconds 1500
& $Adb -s $Serial forward "tcp:$Port" "tcp:$Port"
if ($LASTEXITCODE -ne 0) { throw "adb forward failed" }

if ($Cursor -eq 'overlay' -or $Cursor -eq 'both') {
    Write-Host "=== Cursor Log ==="
    & $Adb -s $Serial shell "cat $RemoteDir/cursor.log"
}

Write-Host "=== Daemon Log ==="
& $Adb -s $Serial shell "cat $RemoteDir/daemon.log"

Write-Host "=== Ping Check ==="
python (Join-Path $ProjectRoot 'pc_sender.py') --port $Port --ping

Write-Host ""
Write-Host "Ready! Suggested commands:"
Write-Host "  1) Mirror display 0 without mouse injection:"
Write-Host "     `"$Scrcpy`" -s $Serial --display-id=0 --mouse=disabled --no-audio"
if ($Mouse -eq 'off') {
    Write-Host "  2) Launch PC virtual touchpad GUI:"
    Write-Host "     python `"$(Join-Path $ProjectRoot 'pc_sender.py')`" --port $Port --width $Width --height $Height --gui"
}
