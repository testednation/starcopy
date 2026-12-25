param(
    [string]$WorkDir = 'C:\StarCopy\_bench_tmp',
    [int]$LargeMB = 256,
    [int]$SmallCount = 2000
)

$ErrorActionPreference = 'Stop'
$sc = 'C:\StarCopy\bin\StarCopy.exe'
if (-not (Test-Path $sc)) { throw "Build StarCopy.exe first." }

if (Test-Path $WorkDir) { Remove-Item -Recurse -Force $WorkDir }
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null

try {
    Write-Host "=== 1. CORRECTNESS TESTS (unaligned tails, 0B, read-only, timestamps, --verify) ==="
    $cSrc = Join-Path $WorkDir 'corr_src'
    $cDst = Join-Path $WorkDir 'corr_dst'
    New-Item -ItemType Directory -Force -Path "$cSrc\sub" | Out-Null

    $rng = New-Object Random 1337
    foreach ($spec in @(
        @{ Name='zero.bin'; Size=0 },
        @{ Name='one.bin'; Size=1 },
        @{ Name='odd511.bin'; Size=511 },
        @{ Name='odd513.bin'; Size=513 },
        @{ Name='odd4097.bin'; Size=4097 },
        @{ Name='sub\large_unaligned.bin'; Size=(16*1024*1024 + 13) }
    )) {
        $p = Join-Path $cSrc $spec.Name
        $b = New-Object byte[] $spec.Size
        if ($spec.Size -gt 0) { $rng.NextBytes($b) }
        [IO.File]::WriteAllBytes($p, $b)
    }
    Set-ItemProperty (Join-Path $cSrc 'odd513.bin') -Name IsReadOnly -Value $true
    $ts = [DateTime]::new(2024, 6, 15, 12, 34, 56)
    [IO.File]::SetLastWriteTime((Join-Path $cSrc 'odd4097.bin'), $ts)

    & $sc --verify $cSrc "$cDst\"
    if ($LASTEXITCODE -ne 0) { throw "StarCopy correctness copy failed!" }

    # Verify byte-for-byte SHA256 + timestamp + readonly attribute
    $dstRoot = Join-Path $cDst 'corr_src'
    foreach ($rel in @('zero.bin','one.bin','odd511.bin','odd513.bin','odd4097.bin','sub\large_unaligned.bin')) {
        $h1 = (Get-FileHash (Join-Path $cSrc $rel) -Algorithm SHA256).Hash
        $h2 = (Get-FileHash (Join-Path $dstRoot $rel) -Algorithm SHA256).Hash
        if ($h1 -ne $h2) { throw "SHA256 mismatch on $rel!" }
    }
    if (-not (Get-Item (Join-Path $dstRoot 'odd513.bin')).IsReadOnly) { throw "ReadOnly attribute not preserved!" }
    $gotTs = [IO.File]::GetLastWriteTime((Join-Path $dstRoot 'odd4097.bin'))
    if ([math]::Abs(($gotTs - $ts).TotalSeconds) -gt 2) { throw "Timestamp mismatch: $gotTs vs $ts" }

    # Verify diff-sizedate skips everything on 2nd run
    $out2 = & $sc --mode=diff-sizedate $cSrc "$cDst\" | Out-String
    if ($out2 -notmatch 'skipped=6') { throw "diff-sizedate did not skip 6 unchanged files: $out2" }
    Write-Host "  [PASS] All byte-exact, attribute, timestamp, unbuffered-verify, and diff-mode checks passed!"

    Write-Host "`n=== 2. LARGE FILE BENCHMARK (${LargeMB} MB) ==="
    $bigSrc = Join-Path $WorkDir 'big_src'
    New-Item -ItemType Directory -Force -Path $bigSrc | Out-Null
    $bigFile = Join-Path $bigSrc 'payload.bin'
    $chunk = New-Object byte[] (1MB)
    $rng.NextBytes($chunk)
    $fs = [IO.File]::Create($bigFile)
    for ($i=0; $i -lt $LargeMB; $i++) { $fs.Write($chunk, 0, $chunk.Length) }
    $fs.Flush($true); $fs.Close()

    # StarCopy (unbuffered ring buffer)
    $d1 = Join-Path $WorkDir 'big_sc'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & $sc --silent $bigFile "$d1\"
    $sw.Stop()
    Write-Host ("  StarCopy (NO_BUFFERING ring) : {0:N3} s ({1:N1} MB/s)" -f $sw.Elapsed.TotalSeconds, ($LargeMB / $sw.Elapsed.TotalSeconds))

    # Robocopy /J (unbuffered)
    $d2 = Join-Path $WorkDir 'big_robo'
    $sw.Restart()
    robocopy $bigSrc $d2 'payload.bin' /J /NFL /NDL /NJH /NJS /NP | Out-Null
    $sw.Stop()
    Write-Host ("  Robocopy /J (unbuffered)     : {0:N3} s ({1:N1} MB/s)" -f $sw.Elapsed.TotalSeconds, ($LargeMB / $sw.Elapsed.TotalSeconds))

    # Windows CopyFile (cached)
    $d3 = Join-Path $WorkDir 'big_win'
    New-Item -ItemType Directory -Force -Path $d3 | Out-Null
    $sw.Restart()
    [IO.File]::Copy($bigFile, (Join-Path $d3 'payload.bin'), $true)
    $sw.Stop()
    Write-Host ("  Win32 CopyFile (RAM-cached)  : {0:N3} s ({1:N1} MB/s)" -f $sw.Elapsed.TotalSeconds, ($LargeMB / $sw.Elapsed.TotalSeconds))

    Write-Host "`n=== 3. SMALL FILES BENCHMARK ($SmallCount x 8 KB) ==="
    $smSrc = Join-Path $WorkDir 'sm_src'
    New-Item -ItemType Directory -Force -Path $smSrc | Out-Null
    $sbuf = New-Object byte[] 8192
    $rng.NextBytes($sbuf)
    for ($i=0; $i -lt $SmallCount; $i++) {
        [IO.File]::WriteAllBytes((Join-Path $smSrc "f$i.bin"), $sbuf)
    }

    $sd1 = Join-Path $WorkDir 'sm_sc'
    $sw.Restart()
    & $sc --silent $smSrc "$sd1\"
    $sw.Stop()
    Write-Host ("  StarCopy (Win11 IoRing pool) : {0:N3} s ({1:N0} files/s)" -f $sw.Elapsed.TotalSeconds, ($SmallCount / $sw.Elapsed.TotalSeconds))

    $sd2 = Join-Path $WorkDir 'sm_robo'
    $sw.Restart()
    robocopy $smSrc $sd2 /E /MT:8 /NFL /NDL /NJH /NJS /NP | Out-Null
    $sw.Stop()
    Write-Host ("  Robocopy /MT:8               : {0:N3} s ({1:N0} files/s)" -f $sw.Elapsed.TotalSeconds, ($SmallCount / $sw.Elapsed.TotalSeconds))

    $sd3 = Join-Path $WorkDir 'sm_win'
    New-Item -ItemType Directory -Force -Path $sd3 | Out-Null
    $sw.Restart()
    for ($i=0; $i -lt $SmallCount; $i++) {
        [IO.File]::Copy((Join-Path $smSrc "f$i.bin"), (Join-Path $sd3 "f$i.bin"), $true)
    }
    $sw.Stop()
    Write-Host ("  Win32 CopyFile (sequential)  : {0:N3} s ({1:N0} files/s)" -f $sw.Elapsed.TotalSeconds, ($SmallCount / $sw.Elapsed.TotalSeconds))
} finally {
    if (Test-Path $WorkDir) {
        Get-ChildItem $WorkDir -Recurse -Force -ErrorAction SilentlyContinue | ForEach-Object {
            if ($_.Attributes -band [IO.FileAttributes]::ReadOnly) { $_.Attributes = 'Normal' }
        }
        Remove-Item -Recurse -Force $WorkDir -ErrorAction SilentlyContinue
    }
}
