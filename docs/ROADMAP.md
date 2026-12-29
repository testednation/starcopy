# StarCopy Feature Roadmap & Brainstorm

Ideas and planned milestones to make **StarCopy** the fastest, most customizable drop-in replacement for Windows Explorer Copy, TeraCopy, and FastCopy across Windows XP SP3 through Windows 11.

---

## Shipped in v0.7.0

- **TeraCopy & Curated Theme Engine (12 Themes + Auto):**
  - `teracopy-dark`, `teracopy-classic`, `teracopy-pro`, `teracopy-slate` (authentic glossy progress sheen + dual Current-File & Overall progress bars), plus `starcopy-dark`, `starcopy-light`, `fastcopy-classic`, `windows11-mica`, `nord`, `dracula`, `synthwave`, and `high-contrast`.
  - Live Theme selector dropdown directly inside the Progress Window, System Tray **UI Theme** submenu, `--list-themes`, `--set-theme=<id>`, `--theme=<id>`, and `--preview-theme`.
- **Auto-Close CMD Window on Startup:**
  - Automatically hides & frees the console window (`ShowWindow(SW_HIDE)` + `FreeConsole()`) at startup for `--daemon`, `--hook`, `--peer`, `--hide-console`, and standalone Explorer/GUI launches (with `--keep-console` opt-out for CLI debugging), plus a single-instance daemon guard.
- **TeraCopy-Style Conflict Resolution (`--conflict=overwrite|skip|newer|rename`):**
  - Auto-rename Keep-Both collision handling (`file (2).ext`, `file (3).ext`) alongside overwrite, skip, and newer-only policies.
- **Always-On-Top Pin & Compact Mini-Mode (`--topmost` / `--compact`):**
  - One-click **Pin Top** and **Compact / Full UI** toggles inside the Progress Window.
- **Transfer History & Custom Reports (`--history[=N]` / `--log=<file>`):**
  - Automatic timestamped transfer audit log at `%LOCALAPPDATA%\StarCopy\history.log` plus optional custom report files.

---

## Brainstormed Roadmap (v0.8.0 – v1.0.0)

### 1. TeraCopy-Style Interactive File List Drawer & Checksum Inspector (v0.8.0)
- Expandable live file table inside `ProgressWindow` (`More v` / `Less ^`) showing per-file status (`Queued`, `Copying`, `Verified OK`, `Skipped`, `Error`), size, speed, and live inline `xxHash64` / `SHA-256` / `CRC32` columns.
- Export transfer report as **HTML / CSV / `.sha256` / `.sfv`** right from the finished window.
- **Test / Verify-Only Mode (`--test`)**: drag-and-drop `.sha256`, `.md5`, or `.sfv` files onto StarCopy (or Explorer context menu *"Verify Checksum with StarCopy"*) to verify integrity without copying.

### 2. Visual Interactive Conflict Resolution Dialog (v0.8.0)
- When `--conflict=ask` (or Explorer paste collides), pop a clean themed side-by-side comparison card showing source vs. destination size, timestamps, quick partial hash match badge, and one-click buttons: **Overwrite**, **Skip**, **Keep Both (Rename)**, **Overwrite Older**, plus **"Apply to all remaining conflicts"**.

### 3. Custom User Themes Loader (`%LOCALAPPDATA%\StarCopy\themes\*.ini`) (v0.8.0)
- Drop a simple `.ini` color palette file into `%LOCALAPPDATA%\StarCopy\themes\` to add custom community themes (Catppuccin, Solarized, Gruvbox, Tokyo Night, Retro Win98/XP Luna) with zero recompilation.

### 4. Multi-Job Queue Manager & Smart Scheduling (v0.9.0)
- Dedicated **Transfer Queue** window listing all active and queued Explorer/CLI/LAN Peer transfers with drag-to-reorder priority, per-physical-drive concurrency limits, global Pause-All / Resume-All, and scheduled off-peak starts (`--start-at=23:00`).

### 5. Volume Shadow Copy (VSS) Fallback for Open Locked Files (v0.9.0)
- When a file is locked with exclusive write access (e.g., Outlook `.pst`, SQLite databases, VHDX images, browser profiles), optionally snapshot the volume via Windows VSS (`--vss`) to copy a crash-consistent image **without terminating the holding application**.

### 6. Smart Thermal, Battery & Game-Mode Auto-Throttle (v0.9.0)
- Automatically throttle background copies (e.g., to 50 MB/s or low I/O priority `IoPriorityHintVeryLow`) when running on laptop battery (`GetSystemPowerStatus`), when a fullscreen DirectX/Vulkan game is detected (`SHQueryUserNotificationState`), or when NVMe SMART temperature exceeds a threshold.

### 7. Explorer "Copy To..." / "Move To..." Favorites & Quick-Send Menu (v0.9.5)
- Right-click any files in Explorer -> **StarCopy To >** pinned favorite folders, recently used destinations, connected USB drives, or auto-discovered `starcopy://` LAN peers.

### 8. Pre-Copy Disk Space & FAT32/exFAT Compatibility Preflight (v0.9.5)
- Before copying begins, warn cleanly if destination free space is insufficient or if a `> 4 GB` file targets a FAT32 USB stick, with an option to split/skip or pick another destination.

### 9. Streaming Archive & Remote Protocol Targets (v1.0.0)
- Direct zero-temp-file copy into/out of `zip://`, `tar.zst://`, `sftp://`, and `webdav://` destinations using the same themed UI, verification, and resume checkpoints.

### 10. Real-Time Folder Watch / Live Mirror (`--watch`) (v1.0.0)
- Lightweight `ReadDirectoryChangesW` daemon mode that mirrors edits from a workspace or photo ingest folder to a backup drive or LAN peer within milliseconds.
