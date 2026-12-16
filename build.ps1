$ErrorActionPreference = 'Stop'

$ProjectRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$Clang = 'D:\DSH\Tools\toolchains\android-ndk-r27c\toolchains\llvm\prebuilt\windows-x86_64\bin\aarch64-linux-android29-clang.cmd'
$OutDir = Join-Path $ProjectRoot 'build'
$TmpDir = Join-Path $OutDir 'tmp'

if (!(Test-Path $Clang)) {
    throw "NDK clang not found: $Clang"
}

if (!(Test-Path $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir | Out-Null
}
if (!(Test-Path $TmpDir)) {
    New-Item -ItemType Directory -Path $TmpDir | Out-Null
}

$env:TEMP = $TmpDir
$env:TMP = $TmpDir

$Targets = @(
    @{ Src = 'src\vtouch_daemon.c'; Out = 'build\vtouch_daemon'; Extra = @('-lm') },
    @{ Src = 'src\evgrab_probe.c';  Out = 'build\evgrab_probe';  Extra = @() }
)

foreach ($t in $Targets) {
    $srcPath = Join-Path $ProjectRoot $t.Src
    $outPath = Join-Path $ProjectRoot $t.Out
    Write-Host "Building $($t.Src) -> $($t.Out)..."
    & $Clang -O2 -Wall -Wextra -pie @($t.Extra) $srcPath -o $outPath
    if ($LASTEXITCODE -ne 0) {
        throw "Compilation failed for $($t.Src) (exit=$LASTEXITCODE)"
    }
    $fi = Get-Item $outPath
    Write-Host ("  OK: {0} ({1} bytes)" -f $fi.FullName, $fi.Length)
}

$Javac = 'C:\Program Files\Java\jdk-17\bin\javac.exe'
$AndroidJar = 'D:\DSH\Tools\toolchains\android-sdk\platforms\android-34\android.jar'
$D8 = 'D:\DSH\Tools\toolchains\android-sdk\build-tools\34.0.0\d8.bat'

if (!(Test-Path $Javac)) { throw "javac not found: $Javac" }
if (!(Test-Path $AndroidJar)) { throw "android.jar not found: $AndroidJar" }
if (!(Test-Path $D8)) { throw "d8.bat not found: $D8" }

$env:JAVA_HOME = 'C:\Program Files\Java\jdk-17'
if ($env:PATH -notlike '*jdk-17\bin*') {
    $env:PATH = "C:\Program Files\Java\jdk-17\bin;$env:PATH"
}

$ClassesDir = Join-Path $OutDir 'classes'
$DexDir = Join-Path $OutDir 'dex'
if (!(Test-Path $ClassesDir)) { New-Item -ItemType Directory -Path $ClassesDir | Out-Null }
if (!(Test-Path $DexDir)) { New-Item -ItemType Directory -Path $DexDir | Out-Null }

$JavaSrc = Join-Path $ProjectRoot 'src\VTouchCursor.java'
Write-Host "Building src\VTouchCursor.java -> build\vtouch_cursor.dex..."
& $Javac -source 11 -target 11 -cp $AndroidJar -d $ClassesDir $JavaSrc
if ($LASTEXITCODE -ne 0) { throw "javac failed (exit=$LASTEXITCODE)" }

$ClassFiles = Get-ChildItem $ClassesDir -Filter '*.class' | ForEach-Object { $_.FullName }
& $D8 --min-api 29 --output $DexDir @($ClassFiles)
if ($LASTEXITCODE -ne 0) { throw "d8 failed (exit=$LASTEXITCODE)" }

$DexOut = Join-Path $OutDir 'vtouch_cursor.dex'
Copy-Item (Join-Path $DexDir 'classes.dex') $DexOut -Force
$dfi = Get-Item $DexOut
Write-Host ("  OK: {0} ({1} bytes)" -f $dfi.FullName, $dfi.Length)
