<div align="center">

<img src="docs/icon.png" alt="StarCopy Icon" width="96" height="96" />

# StarCopy

**by ShternWare** — FastCopy-class native C++20/Win32 copy engine, Windows Shell drop-in, CLI shims & LAN Peer accelerator — from Windows XP SP3 through Windows 11.

![Version](https://img.shields.io/badge/version-0.6.0-22c55e?style=flat-square)
![Platform](https://img.shields.io/badge/Windows-XP%20SP3%20%E2%80%93%20Win11%20(x64%20%2F%20x86)-0ea5e9?style=flat-square)
![Language](https://img.shields.io/badge/C%2B%2B20-Win32%20Native-6366f1?style=flat-square)
![Dependencies](https://img.shields.io/badge/runtime%20deps-zero-10b981?style=flat-square)
![Tests](https://img.shields.io/badge/functional%20tests-23%2F23%20passing-22c55e?style=flat-square)

<br />

<img src="docs/screenshot.png" alt="StarCopy v0.5.0 Live Progress UI" width="620" />

</div>

---

## Why StarCopy?

Stock Windows Explorer copy throttles on small-file metadata overhead, single-threaded unbuffered queues, SMB latency, and inflexible error dialogs. **StarCopy** replaces the bottleneck with a zero-dependency native C++20 engine that adapts to the exact storage topology and Windows version—without patching `System32` by default.

| Workload (Local SATA SSD, Win11 24H2) | Stock Windows / `Robocopy` | **StarCopy v0.6.0** |
| :--- | :--- | :--- |
| **Large sequential files (`≥ 2 MB`)** | `201.5 MB/s` (`Robocopy /J`) | **`202.2 MB/s`** (Lock-free QD=4/8 IOCP unbuffered) |
| **Thousands of small files (`< 2 MB`)** | `~1,100 files/s` (`Robocopy /MT:8`) | **`3,000–3,374 files/s`** (2.6–3× faster via Win11 `IoRing`) |
| **SMB / UNC Network ↔ Disk** | Single-stream RTT-stalled | **QD=6 Async Overlapped + 8-thread small-file pool + 3× transient auto-retry** |
| **Cross-Device LAN Peer (Push & Pull)** | Raw SMB bytes | **Bidirectional `starcopy://`** (UDP discovery + LZ compression + 2 MB xxHash64 delta sync) |
| **Phone / Camera MTP ↔ Disk** | Explorer single-item WPD | **Direct WPD COM (`mtp://`)** optimal-buffer streaming + incremental `--offload` + `--verify` |

---

## Key Features

- **Adaptive Multi-Pipeline Engine:**
  - **QD=4/8 Unbuffered IOCP (`≥ 2 MB`):** `FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED` async pipeline + sequential RAM slab mode for HDDs.
  - **Windows 11 `IoRing` Small-File Pool (`< 2 MB`):** Batched `CreateIoRing` / `SubmitIoRing` workers with automatic fallback on Win10/7/XP.
  - **Zero-Copy Fast Path:** ReFS block cloning + SMB `CopyFile2` server-side offload.
- **Universal Architecture & Legacy OS Support:**
  - `StarCopy.exe` + `StarCopyShell.dll` — native **64-bit x64** (Windows 7–11).
  - `StarCopy-x86.exe` + `StarCopyShell-x86.dll` — native **32-bit x86** & `WOW6432Node` (Windows Vista–11).
  - `StarCopy-xp.exe` + `StarCopyXpHook.dll` — standalone **Windows XP SP3+ x86** (PE subsystem `5.01`, built-in FIPS-180-4 `PureSha256`, audited via `objdump -p` for **zero Vista+ PE imports**).
- **TrustedInstaller & Backup-Privilege Escalation (`--trusted-installer` / `--ti`):**
  - Explicit opt-in impersonation of `NT SERVICE\TrustedInstaller` across all I/O worker threads (with graceful fallback to elevated `SeBackupPrivilege` + `SeRestorePrivilege` when the service is disabled or on XP), plus ACL ownership recovery from the UI Error Drawer (**Retry as TrustedInstaller**).
- **Polished Native Win32 UI (`--ui`):**
  - Auto-followed Dark/Light theme, DWM dark title bar & Win11 rounded corners, per-monitor HiDPI scaling, live area speed graph, Taskbar `ITaskbarList3` progress bar, live bandwidth throttle & post-copy action dropdowns (`Open Folder`, `Safe Eject USB`, `Sleep`, `Hibernate`, `Shutdown`), queue override (`Run Now`), and an interactive **Restart Manager Error Drawer** (*Retry Failed* / *Unlock & Retry* / *Retry as TrustedInstaller* / *Copy Log*).
- **Full NTFS Fidelity, Reliability & Filters:**
  - `--verify` (unbuffered read-back xxHash64), `--resume` (`.starcopy.part` / `.ckpt` crash-resumable checkpoints), `--limit=<MB/s>`, `--include` / `--exclude` globs, saved presets (`--save-preset` / `--preset`), `--acl`, `--altstream`, `--sparse`, `--hardlinks`, long paths (`\\?\...` > 260 chars), junction-safe delete, and `--hash=sha256|xxh64` / `--hash-check` manifests.
- **Native MTP / WPD & Device-to-Disk Offload (`--devices`, `--mtp-ls`, `--offload`, `mtp://`):**
  - Lists all connected local/USB/SD/external/network drives AND connected Android/iOS/camera MTP devices (`--devices`), browses phone storage (`--mtp-ls mtp://0/...`), and streams directly via WPD COM (`IPortableDeviceResources::GetStream` / `CreateObjectWithPropertiesAndData`) with optimal buffer sizes, incremental skip (`--offload`), `--verify`, `--ui`, and optional `--after=eject`.
- **Network Transfer Accelerator (Bidirectional LAN Peer + Async SMB/UNC):**
  - Push **or** Pull (`starcopy://<host>/<path>`) across any two Windows machines (XP–Win11) with UDP auto-discovery (`--peers`), 4 MB TCP buffers, auto-skipping LZ compression, and 2 MB xxHash64 block-level delta sync.
  - SMB/UNC (`\\server\share\...` ↔ Local Disk) uses **QD=6 × 2 MB async overlapped IOCP pipelining**, 8 parallel small-file workers, `--resume` checkpoints, and automatic 3× retry on transient network drops.

---

## Windows Integration Tiers (XP SP3 → Win11)

| Tier | Mechanism | OS Coverage | Touches `System32`? | Command |
| :--- | :--- | :--- | :---: | :--- |
| **1. Shell COM Drop-In** | `HKCU`/`HKLM` `CLSID_FileOperation` (`x64` + `WOW6432Node x86`) + Drag-Drop + Explorer `Ctrl+V` hook | Vista → Win11 | No | `--install-shell` / `--install-hook` |
| **2. CLI Shims** | Multi-call `robocopy.exe` & `xcopy.exe` PATH shims with automatic fallback on exotic flags | XP SP3 → Win11 | No | `--install-cli-shims` |
| **3. In-Memory Explorer Hook** | `StarCopyXpHook.dll` & `StarCopyShell.dll` IAT hook on `shell32.dll!SHFileOperationW` | XP SP3 → Win11 | No | `--install-shell` |
| **4. Direct System Binary Replacement** | Expert opt-in PE export inspector, build-exact `.def` forwarder generator, HVCI pre-flight gate, atomic `.orig` backup & WinRE rollback script | XP SP3 → Win11 | Opt-in | `--inspect-system-binary` / `--generate-proxy-def` / `--replace-system-binary` |

---

## Quick CLI Examples

```powershell
# Verified copy with polished UI, crash-resumable checkpoints, and safe USB eject
StarCopy.exe --ui --verify --resume --after=eject C:\Images\Win11.iso E:\

# Copy protected/ACL-locked files using TrustedInstaller + SeBackupPrivilege
StarCopy.exe --trusted-installer --verify C:\Protected\file.dat D:\Backup\

# Mirror a project directory excluding build artifacts
StarCopy.exe --mode=sync --exclude="node_modules;.git;*.tmp" C:\Proj D:\Backup

# Drop-in robocopy syntax (with automatic fallback for unsupported flags)
StarCopy.exe --shim=robocopy C:\Src D:\Dst /MIR /XD node_modules .git /XF *.tmp

# Discover connected USB/SD/network disks & MTP phones/cameras, then offload incrementally!
StarCopy.exe --devices
StarCopy.exe --mtp-ls "mtp://0/Internal shared storage/DCIM"
StarCopy.exe --offload --ui "mtp://0/Internal shared storage/DCIM" D:\PhoneBackup\
StarCopy.exe --offload --ui --after=eject E:\DCIM D:\SDCardBackup\

# Bidirectional LAN Peer (Push Disk -> Peer, OR Pull Peer -> Disk with LZ + delta sync!)
StarCopy.exe --peers
StarCopy.exe --ui C:\Folder starcopy://192.168.1.50/D:/Inbox/
StarCopy.exe --ui starcopy://192.168.1.50/D:/Inbox/ C:\LocalDisk\

# Fast SMB/UNC Network Share <-> Local Disk (QD=6 async pipeline + resumable checkpoints)
StarCopy.exe --ui --resume --verify \\NAS\Media\4KMovie.mkv D:\Videos\

# Export and verify SHA-256 checksum manifest (CNG on Vista+, PureSha256 on XP)
StarCopy.exe --hash=sha256 --out=checksums.sha256 C:\Release
StarCopy.exe --hash-check=checksums.sha256

# Tier 4: Inspect windows.storage.dll exports & generate a build-exact forwarder .def
StarCopy.exe --inspect-system-binary --target=windows.storage
StarCopy.exe --generate-proxy-def --target=windows.storage --out=C:\StarCopy\proxy_gen
```

---

## Building from Source & Unified Installer

Requires `w64devkit` (64-bit & 32-bit MinGW-w64 GCC) and Inno Setup 6 (`ISCC.exe`):

```powershell
# Build x64, x86, Windows XP SP3+ (StarCopy-xp.exe + StarCopyXpHook.dll),
# run automated XP PE import audits, and compile bin\StarCopySetup-v0.6.0.exe:
.\build.ps1 -WithTests -UnifiedInstaller

# Run the full 23-part automated functional test suite:
.\bench\functional_test.ps1
```

## License

MIT
