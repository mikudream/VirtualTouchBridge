$ErrorActionPreference = 'Stop'

$ProjectRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $ProjectRoot 'build'
$MagiskDir = Join-Path $ProjectRoot 'magisk'
$DistDir = Join-Path $ProjectRoot 'dist'
$ZipOut = Join-Path $DistDir 'vtouch_bridge_v1.5.4.zip'

$DaemonBin = Join-Path $BuildDir 'vtouch_daemon'
$CursorDex = Join-Path $BuildDir 'vtouch_cursor.dex'

if (!(Test-Path $DaemonBin) -or !(Test-Path $CursorDex)) {
    throw "Missing build artifacts in $BuildDir. Run .\build.ps1 first."
}

if (!(Test-Path $DistDir)) {
    New-Item -ItemType Directory -Path $DistDir | Out-Null
}

Copy-Item $DaemonBin (Join-Path $MagiskDir 'vtouch_daemon') -Force
Copy-Item $CursorDex (Join-Path $MagiskDir 'vtouch_cursor.dex') -Force

# Normalize LF line endings on all shell/prop/updater files
$TextFiles = @(
    (Join-Path $MagiskDir 'module.prop'),
    (Join-Path $MagiskDir 'customize.sh'),
    (Join-Path $MagiskDir 'service.sh'),
    (Join-Path $MagiskDir 'action.sh'),
    (Join-Path $MagiskDir 'uninstall.sh'),
    (Join-Path $MagiskDir 'META-INF\com\google\android\update-binary'),
    (Join-Path $MagiskDir 'META-INF\com\google\android\updater-script'),
    (Join-Path $MagiskDir 'system\bin\dumpsys')
)

foreach ($tf in $TextFiles) {
    $raw = [System.IO.File]::ReadAllText($tf, [System.Text.Encoding]::UTF8)
    $lf = $raw.Replace("`r`n", "`n")
    [System.IO.File]::WriteAllText($tf, $lf, (New-Object System.Text.UTF8Encoding($false)))
}

$pyPack = @"
import os, zipfile
magisk_dir = r'$MagiskDir'
zip_out = r'$ZipOut'
with zipfile.ZipFile(zip_out, 'w', compression=zipfile.ZIP_DEFLATED) as zf:
    for root, _, files in os.walk(magisk_dir):
        for fn in sorted(files):
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, magisk_dir).replace('\\\\', '/')
            if rel.startswith('run/'):
                continue
            zf.write(full, rel)
with zipfile.ZipFile(zip_out, 'r') as zf:
    names = [info.filename for info in zf.infolist()]
    assert 'service.sh' in names, 'service.sh missing from ZIP'
    assert 'action.sh' in names, 'action.sh missing from ZIP'
    assert 'system/bin/dumpsys' in names, 'system/bin/dumpsys missing from ZIP'
    assert 'system/bin/dumpsys.vt_real' not in names, 'system/bin/dumpsys.vt_real must not be packaged in ZIP'
    for info in zf.infolist():
        print(f'{info.filename:45s} {info.file_size:8d} bytes')
"@

python -c $pyPack
if ($LASTEXITCODE -ne 0) { throw "Packaging ZIP failed" }

$zfi = Get-Item $ZipOut
Write-Host ("Built Magisk ZIP: {0} ({1} bytes)" -f $zfi.FullName, $zfi.Length)
