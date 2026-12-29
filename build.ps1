param(
    [ValidateSet('x64','x86','xp','all')]
    [string]$Arch = 'x64',
    [switch]$WithTests,
    [switch]$Installer,
    [switch]$UnifiedInstaller
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$binDir = Join-Path $root 'bin'
$objDir = Join-Path $root 'build'
New-Item -ItemType Directory -Force -Path $binDir, $objDir | Out-Null

$version = (Get-Content (Join-Path $root 'VERSION') -Raw).Trim()

function Get-DevkitBin([string]$Target) {
    if ($Target -eq 'x64') {
        $p = 'C:\tools\w64devkit\bin'
        if (Test-Path (Join-Path $p 'g++.exe')) { return $p }
        throw "64-bit w64devkit not found at $p"
    }
    foreach ($cand in @('C:\tools\w64devkit32\w64devkit\bin', 'C:\tools\w64devkit32\bin')) {
        if (Test-Path (Join-Path $cand 'g++.exe')) { return $cand }
    }
    throw "32-bit w64devkit not found (checked C:\tools\w64devkit32\w64devkit\bin)"
}

function Assert-XpPeClean([string]$ObjdumpPath, [string]$PePath) {
    if (-not (Test-Path $ObjdumpPath)) { return }
    $leaf = Split-Path -Leaf $PePath
    Write-Host "  Verifying Windows XP SP3 PE import table ($leaf) ..."
    $peDump = & $ObjdumpPath -p $PePath
    $forbidden = @(
        'bcrypt\.dll', 'rstrtmgr\.dll', 'dwmapi\.dll', 'api-ms-win',
        'RegGetValueW', 'RegDeleteTreeW', 'SetFileInformationByHandle',
        'GetTickCount64', 'SHGetKnownFolderPath', 'inet_pton', 'inet_ntop',
        'CopyFile2', 'FindFirstStreamW', 'GetDpiForWindow',
        'InitOnceExecuteOnce', 'AcquireSRWLock', 'CancelIoEx'
    )
    $leaks = @()
    foreach ($pat in $forbidden) {
        $m = $peDump | Select-String -Pattern $pat
        if ($m) { $leaks += "$pat => $($m[0].Line.Trim())" }
    }
    if ($leaks.Count -gt 0) {
        throw "XP PE import audit FAILED for $leaf! Forbidden Vista+ imports found:`n$($leaks -join "`n")"
    }
    $dlls = ($peDump | Select-String -Pattern 'DLL Name:' | ForEach-Object { $_.Line.Trim() }) -join ', '
    Write-Host "  [XP Audit PASS] $leaf Imported DLLs: $dlls"
}

function Invoke-BuildTarget([string]$Target) {
    $devkit = Get-DevkitBin $Target
    $gxx = Join-Path $devkit 'g++.exe'
    $windres = Join-Path $devkit 'windres.exe'
    $objdump = Join-Path $devkit 'objdump.exe'
    Write-Host "[StarCopy build] v$version ($Target) using $gxx"

    $isXp = ($Target -eq 'xp')
    $winverFlags = if ($isXp) {
        @('-DSTARCOPY_XP=1', '-D_WIN32_WINNT=0x0501', '-DNTDDI_VERSION=0x05010300')
    } else {
        @('-D_WIN32_WINNT=0x0A00', '-DNTDDI_VERSION=0x0A00000D')
    }

    $commonFlags = @(
        '-std=c++20', '-O3', '-Wall', '-Wextra', '-Wno-missing-field-initializers',
        '-DUNICODE', '-D_UNICODE', '-DWIN32_LEAN_AND_MEAN',
        '-static', '-static-libgcc', '-static-libstdc++', '-Wl,-Bstatic', '-lpthread', '-Wl,-Bdynamic'
    ) + $winverFlags

    # 0. Compile Win32 manifest + icon + version resource
    $resObj = Join-Path $objDir "StarCopy_$Target.res"
    $rcFile = Join-Path $root 'src\common\StarCopy.rc'
    if (Test-Path $windres) {
        Write-Host "  Compiling resources (StarCopy.rc -> $Target) ..."
        & $windres -I (Join-Path $root 'src\common') $rcFile -O coff -o $resObj
        if ($LASTEXITCODE -ne 0) { throw "windres failed for $Target (exit $LASTEXITCODE)" }
    }

    # 1. Build Engine EXE
    $exeName = switch ($Target) {
        'x64' { 'StarCopy.exe' }
        'x86' { 'StarCopy-x86.exe' }
        'xp'  { 'StarCopy-xp.exe' }
    }
    $exeOut = Join-Path $binDir $exeName
    $engineSrcs = @(
        (Join-Path $root 'src\engine\main.cpp'),
        (Join-Path $root 'src\engine\topology.cpp'),
        (Join-Path $root 'src\engine\copy_engine.cpp'),
        (Join-Path $root 'src\engine\features.cpp'),
        (Join-Path $root 'src\engine\peer_net.cpp'),
        (Join-Path $root 'src\engine\mtp_device.cpp'),
        (Join-Path $root 'src\engine\trusted_installer.cpp'),
        (Join-Path $root 'src\engine\cli_shim.cpp'),
        (Join-Path $root 'src\engine\sys_replace.cpp'),
        (Join-Path $root 'src\engine\themes.cpp'),
        (Join-Path $root 'src\engine\ui_progress.cpp'),
        (Join-Path $root 'src\engine\explorer_hook.cpp')
    )
    if (Test-Path $resObj) { $engineSrcs += $resObj }
    if ($isXp) { $engineSrcs += (Join-Path $root 'src\common\xp_shims.cpp') }

    $exeFlags = @() + $commonFlags
    if ($isXp) { $exeFlags += '-Wl,--subsystem,console:5.01' }
    $libs = if ($isXp) {
        @('-lole32', '-loleaut32', '-lshell32', '-ladvapi32', '-luuid', '-luser32', '-lgdi32', '-lpowrprof', '-lws2_32')
    } else {
        @('-lole32', '-loleaut32', '-lshell32', '-ladvapi32', '-luuid', '-luser32', '-lgdi32', '-lbcrypt', '-lrstrtmgr', '-lpowrprof', '-lws2_32', '-lportabledeviceguids')
    }

    Write-Host "  Compiling $exeName ..."
    & $gxx @exeFlags -municode @engineSrcs -o $exeOut @libs
    if ($LASTEXITCODE -ne 0) { throw "$exeName build failed (exit $LASTEXITCODE)" }

    if ($isXp) {
        Assert-XpPeClean $objdump $exeOut

        # 2b. Build Windows XP SP3+ Shell Extension & SHFileOperationW IAT Hook DLL (zero Vista+ imports!)
        $xpDllOut = Join-Path $binDir 'StarCopyXpHook.dll'
        $xpDllSrcs = @(
            (Join-Path $root 'src\shell\xp_hook_dllmain.cpp'),
            (Join-Path $root 'src\shell\iat_hook.cpp'),
            (Join-Path $root 'src\common\xp_shims.cpp'),
            (Join-Path $root 'src\shell\StarCopyXpHook.def')
        )
        $xpDllFlags = @() + $commonFlags + @('-Wl,--subsystem,windows:5.01', '-shared')
        Write-Host "  Compiling StarCopyXpHook.dll ..."
        & $gxx @xpDllFlags @xpDllSrcs -o $xpDllOut -lole32 -lshell32 -ladvapi32 -luuid -luser32
        if ($LASTEXITCODE -ne 0) { throw "StarCopyXpHook.dll build failed (exit $LASTEXITCODE)" }
        Assert-XpPeClean $objdump $xpDllOut
    } else {
        # 2. Build Shell COM Drop-In + SHFileOperationW Hook DLL (Vista+ x64 / x86)
        $dllName = if ($Target -eq 'x64') { 'StarCopyShell.dll' } else { 'StarCopyShell-x86.dll' }
        $dllOut = Join-Path $binDir $dllName
        $shellSrcs = @(
            (Join-Path $root 'src\shell\dllmain.cpp'),
            (Join-Path $root 'src\shell\file_op_proxy.cpp'),
            (Join-Path $root 'src\shell\drag_drop_ext.cpp'),
            (Join-Path $root 'src\shell\iat_hook.cpp'),
            (Join-Path $root 'src\shell\StarCopyShell.def')
        )
        Write-Host "  Compiling $dllName ..."
        & $gxx @commonFlags -shared @shellSrcs -o $dllOut -lole32 -lshell32 -ladvapi32 -luuid -luser32
        if ($LASTEXITCODE -ne 0) { throw "$dllName build failed (exit $LASTEXITCODE)" }
    }

    if ($WithTests -and $Target -eq 'x64') {
        $testOut = Join-Path $binDir 'test_com_proxy.exe'
        Write-Host "  Compiling test_com_proxy.exe ..."
        & $gxx @commonFlags -municode (Join-Path $root 'bench\test_com_proxy.cpp') -o $testOut -lole32 -lshell32 -luuid
        if ($LASTEXITCODE -ne 0) { throw "test_com_proxy.exe build failed (exit $LASTEXITCODE)" }
    }
}

$targets = if ($UnifiedInstaller -or $Arch -eq 'all') { @('x64', 'x86', 'xp') } else { @($Arch) }
foreach ($t in $targets) { Invoke-BuildTarget $t }

if ($Installer -or $UnifiedInstaller) {
    $isccCandidates = @(
        'C:\tools\InnoSetup\ISCC.exe',
        'C:\Program Files (x86)\Inno Setup 6\ISCC.exe',
        'C:\Program Files\Inno Setup 6\ISCC.exe'
    )
    $iscc = $isccCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $iscc) {
        $cmd = Get-Command ISCC.exe -ErrorAction SilentlyContinue
        if ($cmd) { $iscc = $cmd.Source }
    }
    if (-not $iscc) {
        Write-Warning "Inno Setup (ISCC.exe) not found."
    } else {
        if ($UnifiedInstaller) {
            Write-Host "  Building Unified Inno Setup installer (x64 + WOW64 x86 + XP portable/hook) via $iscc ..."
            & $iscc "/DMyAppVersion=$version" (Join-Path $root 'installer-unified.iss')
            if ($LASTEXITCODE -ne 0) { throw "ISCC.exe failed on installer-unified.iss (exit $LASTEXITCODE)" }
        } else {
            Write-Host "  Building Inno Setup installer ($Arch) via $iscc ..."
            & $iscc "/DMyAppVersion=$version" "/DMyArch=$Arch" (Join-Path $root 'installer.iss')
            if ($LASTEXITCODE -ne 0) { throw "ISCC.exe failed on installer.iss (exit $LASTEXITCODE)" }
        }
    }
}

Get-ChildItem $binDir -File | Where-Object { $_.Name -like 'StarCopy*' } |
    Select-Object Name, @{N='SizeKB';E={[math]::Round($_.Length/1KB,1)}}, LastWriteTime |
    Format-Table -AutoSize
Write-Host "[StarCopy build] OK"
