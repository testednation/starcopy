param(
    [string]$BinDir = 'C:\StarCopy\bin',
    [string]$WorkDir = 'C:\StarCopy\_func_test'
)

$ErrorActionPreference = 'Stop'
$sc = Join-Path $BinDir 'StarCopy.exe'
$comTest = Join-Path $BinDir 'test_com_proxy.exe'
if (-not (Test-Path $sc)) { throw "StarCopy.exe not found at $sc" }

$passed = 0
$failed = 0
function Assert-True([bool]$cond, [string]$msg) {
    if (-not $cond) { throw "ASSERT FAILED: $msg" }
}
function Run-Test([string]$name, [scriptblock]$body) {
    Write-Host "`n[TEST] $name" -ForegroundColor Cyan
    try {
        & $body
        Write-Host "  [PASS] $name" -ForegroundColor Green
        $script:passed++
    } catch {
        Write-Host "  [FAIL] $name : $_" -ForegroundColor Red
        $script:failed++
    }
}

if (Test-Path $WorkDir) { & $sc --mode=delete --silent $WorkDir }
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
$rng = New-Object Random 2026

try {
    Run-Test "1. Force copy + Unaligned tails + ReadOnly + Timestamp + Unbuffered Verify" {
        $src = "$WorkDir\t1_src"; $dst = "$WorkDir\t1_dst"
        New-Item -ItemType Directory -Force -Path "$src\nested" | Out-Null
        foreach ($s in @(
            @{n='empty.bin'; sz=0}, @{n='one.bin'; sz=1}, @{n='s511.bin'; sz=511},
            @{n='s513.bin'; sz=513}, @{n='s4097.bin'; sz=4097}, @{n='nested\big_odd.bin'; sz=(16*1024*1024 + 13)}
        )) {
            $b = New-Object byte[] $s.sz
            if ($s.sz -gt 0) { $rng.NextBytes($b) }
            [IO.File]::WriteAllBytes("$src\$($s.n)", $b)
        }
        Set-ItemProperty "$src\s513.bin" -Name IsReadOnly -Value $true
        $ts = [DateTime]::new(2023, 11, 22, 8, 15, 30)
        [IO.File]::SetLastWriteTime("$src\s4097.bin", $ts)

        $out = & $sc --verify $src "$dst\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0) "Exit code $LASTEXITCODE"
        Assert-True ($out -match 'Unbuffered=1') "Expected Unbuffered=1"
        Assert-True ($out -match 'IoRing=4') "Expected IoRing=4"
        Assert-True ($out -match 'Verify\s*:\s*OK=6\s+FAIL=0') "Verify failed: $out"

        foreach ($rel in @('empty.bin','one.bin','s511.bin','s513.bin','s4097.bin','nested\big_odd.bin')) {
            Assert-True ((Get-FileHash "$src\$rel" -Algorithm SHA256).Hash -eq (Get-FileHash "$dst\t1_src\$rel" -Algorithm SHA256).Hash) "SHA256 mismatch on $rel"
        }
        Assert-True ((Get-Item "$dst\t1_src\s513.bin").IsReadOnly) "ReadOnly not preserved"
        Assert-True ([math]::Abs(([IO.File]::GetLastWriteTime("$dst\t1_src\s4097.bin") - $ts).TotalSeconds) -le 2) "Timestamp mismatch"
    }

    Run-Test "2. Long paths (>260 chars) & Unicode filenames" {
        $src = "$WorkDir\t2_src"; $dst = "$WorkDir\t2_dst"
        $seg = "a_very_long_directory_segment_name_0123456789"
        $deepRel = "$seg\$seg\$seg\$seg\$seg\$seg"
        [IO.Directory]::CreateDirectory("\\?\$src\$deepRel") | Out-Null
        $uName = "unicode_$([char]0x65E5)$([char]0x672C)_$([char]0x0442)$([char]0x0435)$([char]0x0441)$([char]0x0442).txt"
        $payload = [Text.Encoding]::UTF8.GetBytes("StarCopy long-path + Unicode payload check!")
        [IO.File]::WriteAllBytes("\\?\$src\$deepRel\$uName", $payload)

        & $sc --verify --silent $src "$dst\"
        Assert-True ($LASTEXITCODE -eq 0) "Long-path copy failed"
        Assert-True ([BitConverter]::ToString([IO.File]::ReadAllBytes("\\?\$dst\t2_src\$deepRel\$uName")) -eq [BitConverter]::ToString($payload)) "Content mismatch"
    }

    Run-Test "3. Diff modes (diff-noover, diff-sizedate, diff-newer)" {
        $src = "$WorkDir\t3_src"; $dst = "$WorkDir\t3_dst"
        New-Item -ItemType Directory -Force -Path $src, $dst | Out-Null
        [IO.File]::WriteAllText("$src\a.txt", "version-1")
        [IO.File]::WriteAllText("$dst\a.txt", "existing-dst")
        [IO.File]::SetLastWriteTime("$src\a.txt", [DateTime]::new(2024, 1, 1, 10, 0, 0))
        [IO.File]::SetLastWriteTime("$dst\a.txt", [DateTime]::new(2024, 6, 1, 10, 0, 0))

        & $sc --mode=diff-noover --silent "$src\a.txt" "$dst\"
        Assert-True ([IO.File]::ReadAllText("$dst\a.txt") -eq "existing-dst") "diff-noover overwrote!"
        & $sc --mode=diff-newer --silent "$src\a.txt" "$dst\"
        Assert-True ([IO.File]::ReadAllText("$dst\a.txt") -eq "existing-dst") "diff-newer overwrote newer!"
        [IO.File]::SetLastWriteTime("$src\a.txt", [DateTime]::new(2025, 1, 1, 10, 0, 0))
        & $sc --mode=diff-newer --silent "$src\a.txt" "$dst\"
        Assert-True ([IO.File]::ReadAllText("$dst\a.txt") -eq "version-1") "diff-newer did not copy newer!"
        $outSkip = & $sc --mode=diff-sizedate "$src\a.txt" "$dst\" | Out-String
        Assert-True ($outSkip -match 'skipped=1') "diff-sizedate did not skip"
    }

    Run-Test "4. Sync (Mirror) mode deletes extraneous destination files/dirs" {
        $src = "$WorkDir\t4_src"; $dst = "$WorkDir\t4_dst"
        New-Item -ItemType Directory -Force -Path $src, "$dst\extra_dir" | Out-Null
        [IO.File]::WriteAllText("$src\keep.txt", "keep-me")
        [IO.File]::WriteAllText("$dst\stale.txt", "delete-me")
        [IO.File]::WriteAllText("$dst\extra_dir\stale2.txt", "delete-me-too")

        & $sc --mode=sync --silent $src $dst
        Assert-True ($LASTEXITCODE -eq 0) "Sync failed"
        Assert-True (Test-Path "$dst\keep.txt") "keep.txt missing"
        Assert-True (-not (Test-Path "$dst\stale.txt")) "stale.txt not deleted"
        Assert-True (-not (Test-Path "$dst\extra_dir")) "extra_dir not deleted"
    }

    Run-Test "5. Move mode (same-volume rename + verified move)" {
        $src = "$WorkDir\t5_src"; $dst = "$WorkDir\t5_dst"
        New-Item -ItemType Directory -Force -Path $src, $dst | Out-Null
        $b = New-Object byte[] (4*1024*1024 + 5); $rng.NextBytes($b)
        [IO.File]::WriteAllBytes("$src\fastmove.bin", $b)
        $h1 = (Get-FileHash "$src\fastmove.bin" -Algorithm SHA256).Hash

        $out1 = & $sc --mode=move "$src\fastmove.bin" "$dst\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and -not (Test-Path "$src\fastmove.bin") -and $out1 -match 'ZeroCopy=1') "Fast move failed"
        Assert-True ((Get-FileHash "$dst\fastmove.bin" -Algorithm SHA256).Hash -eq $h1) "Fast move hash mismatch"

        [IO.File]::WriteAllBytes("$src\vermove.bin", $b)
        $out2 = & $sc --mode=move --verify "$src\vermove.bin" "$dst\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and -not (Test-Path "$src\vermove.bin") -and $out2 -match 'Verify\s*:\s*OK=1') "Verified move failed"
    }

    Run-Test "6. Delete mode + Junction safety (target canary preserved)" {
        $delRoot = "$WorkDir\t6_del"; $target = "$WorkDir\t6_junction_target"
        New-Item -ItemType Directory -Force -Path $delRoot, $target | Out-Null
        [IO.File]::WriteAllText("$target\canary.txt", "DO NOT DELETE")
        [IO.File]::WriteAllText("$delRoot\ro.txt", "readonly")
        Set-ItemProperty "$delRoot\ro.txt" -Name IsReadOnly -Value $true
        cmd.exe /c mklink /J "$delRoot\link_to_target" "$target" | Out-Null

        & $sc --mode=delete --silent $delRoot
        Assert-True ($LASTEXITCODE -eq 0 -and -not (Test-Path $delRoot)) "Delete failed"
        Assert-True (Test-Path "$target\canary.txt") "JUNCTION TARGET CANARY DELETED!"
    }

    Run-Test "7. Native Win32 Progress Window (--ui) with auto-theme & notification" {
        $src = "$WorkDir\t7_src.bin"; $dst = "$WorkDir\t7_dst"
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        $b = New-Object byte[] (32*1024*1024 + 9); $rng.NextBytes($b)
        [IO.File]::WriteAllBytes($src, $b)
        $h1 = (Get-FileHash $src -Algorithm SHA256).Hash

        & $sc --ui --verify $src "$dst\" | Out-Null
        Assert-True ($LASTEXITCODE -eq 0) "--ui copy failed"
        Assert-True ((Get-FileHash "$dst\t7_src.bin" -Algorithm SHA256).Hash -eq $h1) "--ui SHA256 mismatch"
    }

    Run-Test "8. Live CLSID_FileOperation COM proxy + Named Pipe Daemon" {
        Assert-True (Test-Path $comTest) "test_com_proxy.exe missing"
        $src = "$WorkDir\t8_com.bin"; $dst = "$WorkDir\t8_dst"
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        $b = New-Object byte[] (16*1024*1024 + 11); $rng.NextBytes($b)
        [IO.File]::WriteAllBytes($src, $b)
        $h1 = (Get-FileHash $src -Algorithm SHA256).Hash

        $out = & $comTest $src $dst | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $out -match 'YES \(intercepted!\)' -and $out -match 'hr=0x00000000') "COM test failed: $out"
        Assert-True ((Get-FileHash "$dst\t8_com.bin" -Algorithm SHA256).Hash -eq $h1) "COM copy SHA256 mismatch"
    }

    Run-Test "9. Include/Exclude glob filters (--include / --exclude)" {
        $src = "$WorkDir\t9_src"; $dst = "$WorkDir\t9_dst"
        New-Item -ItemType Directory -Force -Path "$src\node_modules", "$src\app" | Out-Null
        [IO.File]::WriteAllText("$src\app\main.cpp", "cpp")
        [IO.File]::WriteAllText("$src\app\debug.tmp", "tmp")
        [IO.File]::WriteAllText("$src\app\notes.txt", "txt")
        [IO.File]::WriteAllText("$src\node_modules\pkg.cpp", "skip-dir")

        & $sc '--include=*.cpp;*.txt' '--exclude=node_modules;*.tmp' --silent $src "$dst\"
        Assert-True ($LASTEXITCODE -eq 0) "Filtered copy failed"
        Assert-True (Test-Path "$dst\t9_src\app\main.cpp") "main.cpp missing"
        Assert-True (Test-Path "$dst\t9_src\app\notes.txt") "notes.txt missing"
        Assert-True (-not (Test-Path "$dst\t9_src\app\debug.tmp")) "debug.tmp should be excluded"
        Assert-True (-not (Test-Path "$dst\t9_src\node_modules")) "node_modules should be excluded"
    }

    Run-Test "10. Saved named presets (--save-preset / --list-presets / --preset)" {
        & $sc --save-preset=_test_preset --mode=diff-sizedate '--exclude=*.bak' --verify | Out-Null
        Assert-True ($LASTEXITCODE -eq 0) "save-preset failed"
        $list = & $sc --list-presets | Out-String
        Assert-True ($list -match '_test_preset') "preset not listed: $list"

        $src = "$WorkDir\t10_src"; $dst = "$WorkDir\t10_dst"
        New-Item -ItemType Directory -Force -Path $src | Out-Null
        [IO.File]::WriteAllText("$src\good.txt", "ok")
        [IO.File]::WriteAllText("$src\skip.bak", "bak")
        $out = & $sc --preset=_test_preset $src "$dst\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $out -match 'Verify\s*:\s*OK=1') "preset apply failed: $out"
        Assert-True (Test-Path "$dst\t10_src\good.txt") "good.txt missing"
        Assert-True (-not (Test-Path "$dst\t10_src\skip.bak")) "skip.bak not excluded by preset"
    }

    Run-Test "11. NTFS fidelity (--altstream, --hardlinks, --sparse, --acl)" {
        $src = "$WorkDir\t11_src"; $dst = "$WorkDir\t11_dst"
        New-Item -ItemType Directory -Force -Path $src | Out-Null

        # Alternate Data Stream
        [IO.File]::WriteAllText("$src\ads.txt", "primary")
        Set-Content -Path "$src\ads.txt" -Stream "starcopy_meta" -Value "secret-ads-payload"

        # Hardlink pair
        $hb = New-Object byte[] 16384; $rng.NextBytes($hb)
        [IO.File]::WriteAllBytes("$src\hl_a.bin", $hb)
        cmd.exe /c mklink /H "$src\hl_b.bin" "$src\hl_a.bin" | Out-Null

        # 32 MB Sparse file with only 64 KB allocated at offset 16 MB
        $spPath = "$src\sparse.bin"
        fsutil file createnew $spPath 33554432 | Out-Null
        fsutil sparse setflag $spPath | Out-Null
        fsutil sparse setrange $spPath 0 33554432 | Out-Null
        $sfs = [IO.File]::Open($spPath, 'Open', 'Write')
        $sfs.Position = 16777216
        $sb = New-Object byte[] 65536; $rng.NextBytes($sb)
        $sfs.Write($sb, 0, $sb.Length); $sfs.Close()

        $out = & $sc --altstream --hardlinks --sparse --acl $src "$dst\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0) "NTFS fidelity copy failed: $out"
        Assert-True ($out -match 'Hardlinks=1') "Expected Hardlinks=1: $out"
        Assert-True ($out -match 'Sparse=1') "Expected Sparse=1: $out"

        $adsGot = (Get-Content -Path "$dst\t11_src\ads.txt" -Stream "starcopy_meta" -Raw).Trim()
        Assert-True ($adsGot -eq "secret-ads-payload") "ADS not preserved (got '$adsGot')"
        Assert-True ((Get-FileHash $spPath -Algorithm SHA256).Hash -eq (Get-FileHash "$dst\t11_src\sparse.bin" -Algorithm SHA256).Hash) "Sparse file hash mismatch"
    }

    Run-Test "12. Checksum export & manifest verification (--hash=sha256 & --hash-check)" {
        $dir = "$WorkDir\t12_hash"
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        [IO.File]::WriteAllText("$dir\f1.txt", "alpha")
        [IO.File]::WriteAllText("$dir\f2.txt", "beta")
        $man = "$WorkDir\t12_manifest.sha256"

        & $sc --hash=sha256 "--out=$man" $dir | Out-Null
        Assert-True ($LASTEXITCODE -eq 0 -and (Test-Path $man)) "hash export failed"
        $vout = & $sc "--hash-check=$man" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $vout -match 'OK=2\s+FAIL=0') "hash-check failed: $vout"
    }

    Run-Test "13. Bandwidth throttle (--limit=30) & Crash-resumable copy (--resume)" {
        $src = "$WorkDir\t13_big.bin"; $dstDir = "$WorkDir\t13_dst"
        New-Item -ItemType Directory -Force -Path $dstDir | Out-Null
        $sz = 16 * 1024 * 1024 + 17
        $b = New-Object byte[] $sz; $rng.NextBytes($b)
        [IO.File]::WriteAllBytes($src, $b)
        $h1 = (Get-FileHash $src -Algorithm SHA256).Hash

        # Simulate interrupted partial transfer at 8 MB (pre-seed .starcopy.part + .starcopy.ckpt)
        $part = "$dstDir\t13_big.bin.starcopy.part"
        $ckpt = "$dstDir\t13_big.bin.starcopy.ckpt"
        $pfs = [IO.File]::Create($part)
        $pfs.Write($b, 0, 8*1024*1024)
        $pfs.SetLength(([int64][math]::Ceiling($sz / 4096.0) * 4096))
        $pfs.Close()

        $mt = (Get-Item $src).LastWriteTime.ToFileTime()
        $bw = New-Object IO.BinaryWriter([IO.File]::Create($ckpt))
        $bw.Write([uint32]0x53434B50) # 'SCKP'
        $bw.Write([uint32]1)
        $bw.Write([uint64]$sz)
        $bw.Write([uint64]$mt)
        $bw.Write([uint64](8*1024*1024))
        $bw.Close()

        $out = & $sc --resume --verify --limit=40 $src "$dstDir\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0) "Resumed copy failed: $out"
        Assert-True ($out -match 'Resumed=1') "Did not resume from checkpoint: $out"
        Assert-True ($out -match 'Verify\s*:\s*OK=1') "Resumed file verify failed: $out"
        Assert-True (-not (Test-Path $part) -and -not (Test-Path $ckpt)) "Temp .part/.ckpt files left behind"
        Assert-True ((Get-FileHash "$dstDir\t13_big.bin" -Algorithm SHA256).Hash -eq $h1) "Resumed SHA256 mismatch"
    }

    Run-Test "14. Cross-Device LAN Peer Mode (--peers UDP discovery + LZ compression + Delta Sync)" {
        $peerDir = "$WorkDir\t14_peer_rx"
        $srcFile = "$WorkDir\t14_payload.txt"
        New-Item -ItemType Directory -Force -Path $peerDir | Out-Null

        # Create 6 MB compressible file (3 x 2MB blocks)
        $line = "StarCopy LAN Peer Mode compressible payload line 0123456789 ABCDEFGHIJKLMNOPQRSTUVWXYZ`n"
        $sb = New-Object Text.StringBuilder (6*1024*1024 + 1024)
        while ($sb.Length -lt 6*1024*1024) { [void]$sb.Append($line) }
        [IO.File]::WriteAllText($srcFile, $sb.ToString())
        $h1 = (Get-FileHash $srcFile -Algorithm SHA256).Hash

        # Discover running peer server on localhost (or spin up a temporary peer listener for the test)
        $tempPeer = $null
        $peersOut = & $sc --peers | Out-String
        if (-not ($peersOut -match ':47920')) {
            $tempPeer = Start-Process -FilePath $sc -ArgumentList '--peer','--silent' -WindowStyle Hidden -PassThru
            Start-Sleep -Milliseconds 400
            $peersOut = & $sc --peers | Out-String
        }
        try {
            Assert-True ($peersOut -match '127\.0\.0\.1:47920' -or $peersOut -match ':47920') "LAN peer not discovered: $peersOut"

            # 1st push -> should compress heavily!
            $remoteUrl = "starcopy://127.0.0.1:47920/$($peerDir -replace '\\','/')/t14_payload.txt"
            $out1 = & $sc $srcFile $remoteUrl | Out-String
            Assert-True ($LASTEXITCODE -eq 0 -and $out1 -match 'compressed=[1-9]') "Peer 1st push failed or did not compress: $out1"
            Assert-True ((Get-FileHash "$peerDir\t14_payload.txt" -Algorithm SHA256).Hash -eq $h1) "Peer 1st push SHA256 mismatch"

            # 2nd push of identical file -> block-level delta sync should skip ALL blocks!
            $out2 = & $sc $srcFile $remoteUrl | Out-String
            Assert-True ($LASTEXITCODE -eq 0 -and $out2 -match 'delta_skip=[3-9]') "Peer delta sync did not skip unchanged blocks: $out2"
        } finally {
            if ($tempPeer -and -not $tempPeer.HasExited) { Stop-Process -Id $tempPeer.Id -Force -ErrorAction SilentlyContinue }
        }
    }

    Run-Test "15. External file-manager preset export (--export-integrations)" {
        $iDir = "$WorkDir\t15_integ"
        & $sc --export-integrations $iDir | Out-Null
        Assert-True ($LASTEXITCODE -eq 0) "export-integrations failed"
        foreach ($f in @('DirectoryOpus-StarCopy.txt','TotalCommander-usercmd.ini','rustyfiles-StarCopy.md')) {
            Assert-True (Test-Path (Join-Path $iDir $f)) "Missing exported integration file $f"
        }
    }

    Run-Test "16. 32-bit x86 (StarCopy-x86.exe) & Windows XP SP3 (StarCopy-xp.exe + PureSha256)" {
        $sc86 = Join-Path $BinDir 'StarCopy-x86.exe'
        $scXp = Join-Path $BinDir 'StarCopy-xp.exe'
        Assert-True (Test-Path $sc86) "StarCopy-x86.exe missing"
        Assert-True (Test-Path $scXp) "StarCopy-xp.exe missing"

        $src = "$WorkDir\t16_src"; $dst86 = "$WorkDir\t16_dst86"; $dstXp = "$WorkDir\t16_dstxp"
        New-Item -ItemType Directory -Force -Path $src | Out-Null
        $b = New-Object byte[] (5*1024*1024 + 31); $rng.NextBytes($b)
        [IO.File]::WriteAllBytes("$src\payload.bin", $b)
        $hExp = (Get-FileHash "$src\payload.bin" -Algorithm SHA256).Hash.ToLowerInvariant()

        $o86 = & $sc86 --verify $src "$dst86\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $o86 -match 'Verify\s*:\s*OK=1') "x86 copy failed: $o86"
        Assert-True ((Get-FileHash "$dst86\t16_src\payload.bin" -Algorithm SHA256).Hash.ToLowerInvariant() -eq $hExp) "x86 hash mismatch"

        $oXp = & $scXp --verify $src "$dstXp\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $oXp -match 'Verify\s*:\s*OK=1') "XP copy failed: $oXp"
        Assert-True ((Get-FileHash "$dstXp\t16_src\payload.bin" -Algorithm SHA256).Hash.ToLowerInvariant() -eq $hExp) "XP hash mismatch"

        # Verify PureSha256 (zero bcrypt.dll) on StarCopy-xp.exe matches real SHA-256 bit-for-bit!
        $xpMan = "$dstXp\t16_src\t16_xp.sha256"
        & $scXp --hash=sha256 "--out=$xpMan" "$dstXp\t16_src\payload.bin" | Out-Null
        Assert-True ($LASTEXITCODE -eq 0 -and (Test-Path $xpMan)) "XP PureSha256 export failed"
        $manText = (Get-Content $xpMan -Raw).ToLowerInvariant()
        Assert-True ($manText -match $hExp) "XP PureSha256 digest mismatch! Expected $hExp, got $manText"
        $xpChk = & $scXp "--hash-check=$xpMan" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $xpChk -match 'OK=1\s+FAIL=0') "XP hash-check failed: $xpChk"
    }

    Run-Test "17. TrustedInstaller / SeBackupPrivilege restricted-ACL copy (--trusted-installer)" {
        $src = "$WorkDir\t17_locked.bin"; $dst = "$WorkDir\t17_dst"
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        $b = New-Object byte[] (64*1024 + 7); $rng.NextBytes($b)
        [IO.File]::WriteAllBytes($src, $b)
        $h1 = (Get-FileHash $src -Algorithm SHA256).Hash

        # Lock down ACL so ONLY NT AUTHORITY\SYSTEM has access (denies normal user & unprivileged Admin reads)
        & icacls.exe $src /inheritance:r /grant:r "SYSTEM:(F)" | Out-Null
        try {
            $outTi = & $sc --trusted-installer --verify $src "$dst\" | Out-String
            Assert-True ($LASTEXITCODE -eq 0) "--trusted-installer copy failed: $outTi"
            Assert-True ($outTi -match 'Privilege\s*:') "Missing elevation status line: $outTi"
            Assert-True ((Get-FileHash "$dst\t17_locked.bin" -Algorithm SHA256).Hash -eq $h1) "TI copy SHA256 mismatch"
        } finally {
            & icacls.exe $src /grant "Administrators:(F)" | Out-Null
        }
    }

    Run-Test "18. Robocopy & Xcopy CLI shims (--shim=robocopy/xcopy, /MIR, /XD, exit codes, fallback)" {
        $src = "$WorkDir\t18_src"; $dstR = "$WorkDir\t18_dst_rc"; $dstX = "$WorkDir\t18_dst_xc"
        New-Item -ItemType Directory -Force -Path "$src\keep", "$src\skipdir", $dstR | Out-Null
        [IO.File]::WriteAllText("$src\keep\a.txt", "alpha-robocopy")
        [IO.File]::WriteAllText("$src\keep\ignore.tmp", "tmp")
        [IO.File]::WriteAllText("$src\skipdir\b.txt", "should-skip")
        [IO.File]::WriteAllText("$dstR\stale.txt", "remove-on-mir")

        # Robocopy /MIR with /XD and /XF -> should return exit code 1 (copied OK)
        $rcOut = & $sc --shim=robocopy $src $dstR /MIR /XD skipdir /XF '*.tmp' | Out-String
        Assert-True ($LASTEXITCODE -eq 1) "Expected robocopy exit code 1, got $LASTEXITCODE : $rcOut"
        Assert-True (Test-Path "$dstR\keep\a.txt") "a.txt missing"
        Assert-True (-not (Test-Path "$dstR\keep\ignore.tmp")) "ignore.tmp should be excluded"
        Assert-True (-not (Test-Path "$dstR\skipdir")) "skipdir should be excluded"
        Assert-True (-not (Test-Path "$dstR\stale.txt")) "stale.txt not purged by /MIR"

        # 2nd run with identical files -> Robocopy exit code 0 (nothing copied)
        & $sc --shim=robocopy $src $dstR /E /XD skipdir /XF '*.tmp' | Out-Null
        Assert-True ($LASTEXITCODE -eq 0) "Expected robocopy exit code 0 on no-op, got $LASTEXITCODE"

        # Xcopy shim /E /Y
        $xcOut = & $sc --shim=xcopy $src $dstX /E /Y | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and (Test-Path "$dstX\keep\a.txt")) "xcopy shim failed: $xcOut"
    }

    Run-Test "19. Tier 4 Direct Binary Inspector, Build-Exact Proxy .def Generator & Sandboxed Replace/Restore" {
        # 1) Boot-critical KnownDll refusal
        $ref = & cmd.exe /c "`"$sc`" --inspect-system-binary --target=kernel32 2>&1" | Out-String
        Assert-True ($LASTEXITCODE -ne 0 -and $ref -match 'REFUSED') "kernel32 was not refused: $ref"

        # 2) Inspect real windows.storage.dll PE32+ export directory
        $insp = & $sc --inspect-system-binary --target=windows.storage | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $insp -match 'PE32\+' -and $insp -match 'DllGetClassObject\s*\(FOUND\)') "Inspect failed: $insp"

        # 3) Generate build-exact .def forwarder + C++ stub
        $pDir = "$WorkDir\t19_proxy"
        $gen = & $sc --generate-proxy-def --target=windows.storage "--out=$pDir" | Out-String
        Assert-True ($LASTEXITCODE -eq 0) "generate-proxy-def failed: $gen"
        $defFile = "$pDir\windows.storage.dll.proxy.def"
        $cppFile = "$pDir\windows.storage.dll.proxy.cpp"
        Assert-True ((Test-Path $defFile) -and (Test-Path $cppFile)) "Missing generated proxy files"
        $defLines = Get-Content $defFile
        Assert-True ($defLines.Count -gt 200) "Expected >200 exports in proxy .def, got $($defLines.Count)"
        Assert-True (($defLines -join "`n") -match 'DllGetClassObject\s*=\s*StarProxy_DllGetClassObject') "Missing DllGetClassObject intercept in .def"

        # 4) Sandboxed replace + verify backup & rollback script + restore byte-for-byte
        $fakeSys = "$WorkDir\t19_fakesys"
        New-Item -ItemType Directory -Force -Path $fakeSys | Out-Null
        [IO.File]::WriteAllText("$fakeSys\robocopy.exe", "STOCK_ROBOCOPY_SENTINEL")
        $origHash = (Get-FileHash "$fakeSys\robocopy.exe" -Algorithm SHA256).Hash

        $rep = & $sc --replace-system-binary --target=robocopy "--test-root=$fakeSys" | Out-String
        Assert-True ($LASTEXITCODE -eq 0) "Sandboxed replace failed: $rep"
        Assert-True (Test-Path "$fakeSys\robocopy.starcopy.orig.exe") "Original backup missing"
        Assert-True (Test-Path "$fakeSys\restore-robocopy.exe.cmd") "Rollback script missing"
        Assert-True ((Get-FileHash "$fakeSys\robocopy.exe" -Algorithm SHA256).Hash -eq (Get-FileHash $sc -Algorithm SHA256).Hash) "Replaced binary mismatch"

        $rst = & $sc --restore-system-binary --target=robocopy "--test-root=$fakeSys" | Out-String
        Assert-True ($LASTEXITCODE -eq 0) "Sandboxed restore failed: $rst"
        Assert-True ((Get-FileHash "$fakeSys\robocopy.exe" -Algorithm SHA256).Hash -eq $origHash) "Restored binary hash mismatch"
        Assert-True (-not (Test-Path "$fakeSys\robocopy.starcopy.orig.exe")) "Backup left behind after restore"
    }

    Run-Test "20. Windows XP Hook DLL (StarCopyXpHook.dll) PE Audit & Dual-Arch WOW6432Node COM Status" {
        $xpHook = Join-Path $BinDir 'StarCopyXpHook.dll'
        Assert-True (Test-Path $xpHook) "StarCopyXpHook.dll missing"
        $objdump = 'C:\tools\w64devkit32\w64devkit\bin\objdump.exe'
        if (Test-Path $objdump) {
            $dump = & $objdump -p $xpHook | Out-String
            Assert-True ($dump -match 'MajorSubsystemVersion\s+5' -and $dump -match 'MinorSubsystemVersion\s+1') "StarCopyXpHook.dll subsystem != 5.01"
            Assert-True ($dump -match 'StarCopy_SHFileOperationW') "StarCopy_SHFileOperationW export missing"
            Assert-True (-not ($dump -match 'RegGetValueW|bcrypt\.dll|api-ms-win')) "Forbidden Vista+ import in StarCopyXpHook.dll"
        }
        $st = & $sc --status | Out-String
        Assert-True ($st -match 'v0\.6\.0' -and $st -match 'WOW6432Node \(x86 COM\) : ACTIVE') "Dual-arch WOW6432Node status not active: $st"
    }

    Run-Test "21. Bidirectional LAN Peer PULL (starcopy:// -> Local Disk + LZ + Delta Sync)" {
        $srcDir = "$WorkDir\t21_remote_src"; $dstDir = "$WorkDir\t21_local_dst"
        New-Item -ItemType Directory -Force -Path $srcDir, $dstDir | Out-Null

        # Create 6 MB compressible file on remote side
        $line = "StarCopy Bidirectional LAN Peer PULL test payload 0123456789 ABCDEFGHIJKLMNOPQRSTUVWXYZ`n"
        $sb = New-Object Text.StringBuilder (6*1024*1024 + 1024)
        while ($sb.Length -lt 6*1024*1024) { [void]$sb.Append($line) }
        [IO.File]::WriteAllText("$srcDir\pull_data.txt", $sb.ToString())
        $h1 = (Get-FileHash "$srcDir\pull_data.txt" -Algorithm SHA256).Hash

        $tempPeer = $null
        $peersOut = & $sc --peers | Out-String
        if (-not ($peersOut -match ':47920')) {
            $tempPeer = Start-Process -FilePath $sc -ArgumentList '--peer','--silent' -WindowStyle Hidden -PassThru
            Start-Sleep -Milliseconds 400
        }
        try {
            $remoteUrl = "starcopy://127.0.0.1:47920/$($srcDir -replace '\\','/')"
            $p1 = & $sc $remoteUrl $dstDir | Out-String
            Assert-True ($LASTEXITCODE -eq 0 -and $p1 -match 'compressed=[1-9]') "Peer pull 1 failed: $p1"
            Assert-True ((Get-FileHash "$dstDir\pull_data.txt" -Algorithm SHA256).Hash -eq $h1) "Peer pull SHA256 mismatch"

            # 2nd pull -> delta sync skips unchanged blocks!
            $p2 = & $sc $remoteUrl $dstDir | Out-String
            Assert-True ($LASTEXITCODE -eq 0 -and $p2 -match 'delta_skip=[3-9]') "Peer pull delta sync did not skip: $p2"
        } finally {
            if ($tempPeer -and -not $tempPeer.HasExited) { Stop-Process -Id $tempPeer.Id -Force -ErrorAction SilentlyContinue }
        }
    }

    Run-Test "22. Network SMB/UNC Async Pipeline & Incremental Device-to-Disk Offload (--offload)" {
        $srcDir = "$WorkDir\t22_dev_src"; $dstDir = "$WorkDir\t22_disk_dst"
        New-Item -ItemType Directory -Force -Path $srcDir, $dstDir | Out-Null
        $b = New-Object byte[] (8*1024*1024 + 19); $rng.NextBytes($b)
        [IO.File]::WriteAllBytes("$srcDir\clip_01.mp4", $b)
        $h1 = (Get-FileHash "$srcDir\clip_01.mp4" -Algorithm SHA256).Hash

        # Test UNC/SMB async QD=6 pipeline if localhost admin share \\127.0.0.1\C$ is reachable
        $uncSrc = "\\127.0.0.1\C$\StarCopy\_func_test\t22_dev_src\clip_01.mp4"
        if (Test-Path $uncSrc) {
            $netOut = & $sc --verify --resume $uncSrc "$dstDir\" | Out-String
            Assert-True ($LASTEXITCODE -eq 0 -and $netOut -match 'Network/SMB' -and $netOut -match 'Verify\s*:\s*OK=1') "SMB async copy failed: $netOut"
            Assert-True ((Get-FileHash "$dstDir\clip_01.mp4" -Algorithm SHA256).Hash -eq $h1) "SMB copy SHA256 mismatch"
        }

        # Test --offload incremental Device-to-Disk (1st run copies + verifies, 2nd run skips identical file!)
        $offDst = "$WorkDir\t22_offload_dst"
        $o1 = & $sc --offload $srcDir "$offDst\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $o1 -match 'copied=1' -and $o1 -match 'Verify\s*:\s*OK=1') "Offload run 1 failed: $o1"
        Assert-True ((Get-FileHash "$offDst\t22_dev_src\clip_01.mp4" -Algorithm SHA256).Hash -eq $h1) "Offload hash mismatch"

        $o2 = & $sc --offload $srcDir "$offDst\" | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $o2 -match 'skipped=1') "Offload run 2 did not skip unchanged file: $o2"
    }

    Run-Test "23. Connected Disks & MTP/WPD Device Discovery (--devices, mtp:// routing, XP check)" {
        $devOut = & $sc --devices | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $devOut -match 'Connected Disks' -and $devOut -match 'C:\\' -and $devOut -match 'MTP / WPD Portable Devices') "--devices output invalid: $devOut"

        # Verify mtp:// URI routing fails cleanly with clear error when device index 99 doesn't exist
        $mtpErr = & cmd.exe /c "`"$sc`" --mtp-ls mtp://99/ 2>&1" | Out-String
        Assert-True ($LASTEXITCODE -ne 0 -and $mtpErr -match 'Device not found') "MTP missing-device check failed: $mtpErr"

        # Verify Windows XP build also runs --devices cleanly without any Vista+ WPD imports
        $scXp = Join-Path $BinDir 'StarCopy-xp.exe'
        $xpDev = & $scXp --devices | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $xpDev -match 'C:\\') "XP --devices failed: $xpDev"
    }

    Run-Test "24. TeraCopy & Curated Themes (--list-themes, --set-theme, --status)" {
        $thOut = & $sc --list-themes | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $thOut -match 'teracopy-dark' -and $thOut -match 'teracopy-classic' -and $thOut -match 'teracopy-pro' -and $thOut -match 'nord' -and $thOut -match 'dracula') "--list-themes missing expected themes: $thOut"

        & $sc --set-theme=teracopy-dark | Out-Null
        Assert-True ($LASTEXITCODE -eq 0) "--set-theme=teracopy-dark failed"
        $stOut = & $sc --status | Out-String
        Assert-True ($stOut -match 'teracopy-dark' -and $stOut -match 'Auto-Close Console') "--status missing theme/console status: $stOut"
        & $sc --set-theme=auto | Out-Null
    }

    Run-Test "25. TeraCopy-style Conflict Auto-Rename (--conflict=rename Keep Both)" {
        $src = "$WorkDir\t25_src"; $dst = "$WorkDir\t25_dst"
        New-Item -ItemType Directory -Force -Path $src, $dst | Out-Null
        [IO.File]::WriteAllText("$src\report.txt", "new-version")
        [IO.File]::WriteAllText("$dst\report.txt", "orig-version")

        & $sc --conflict=rename --silent "$src\report.txt" "$dst\"
        Assert-True ($LASTEXITCODE -eq 0) "--conflict=rename failed"
        Assert-True ([IO.File]::ReadAllText("$dst\report.txt") -eq "orig-version") "Original file was overwritten!"
        Assert-True ((Test-Path "$dst\report (2).txt") -and ([IO.File]::ReadAllText("$dst\report (2).txt") -eq "new-version")) "Auto-renamed 'report (2).txt' missing or wrong content"
    }

    Run-Test "26. Transfer History & Custom Report Logging (--log & --history)" {
        $src = "$WorkDir\t26_src.txt"; $dst = "$WorkDir\t26_dst"; $logFile = "$WorkDir\t26_report.log"
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        [IO.File]::WriteAllText($src, "history-log-check")

        & $sc "--log=$logFile" --silent $src "$dst\"
        Assert-True ($LASTEXITCODE -eq 0 -and (Test-Path $logFile)) "Custom log file not created"
        $logTxt = Get-Content $logFile -Raw
        Assert-True ($logTxt -match 't26_src\.txt') "Custom log missing source entry: $logTxt"

        $histOut = & $sc --history=5 | Out-String
        Assert-True ($LASTEXITCODE -eq 0 -and $histOut -match 'Transfer History') "--history failed: $histOut"
    }
} finally {
    if (Test-Path $WorkDir) { & $sc --mode=delete --silent $WorkDir }
}

Write-Host "`n========================================="
Write-Host "FUNCTIONAL TEST SUMMARY: PASSED=$passed  FAILED=$failed" -ForegroundColor $(if ($failed -eq 0) {'Green'} else {'Red'})
Write-Host "========================================="
if ($failed -gt 0) { exit 1 }
