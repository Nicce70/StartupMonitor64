# StartupMonitor64 (v2.0.1.0)

**StartupMonitor64** is a modern, lightweight 64-bit Windows reimplementation and evolution of Mike Lin's classic *StartupMonitor* (2004).  
It runs silently in the background, monitors Windows autostart locations in real-time, and alerts you whenever a program registers, modifies, or re-enables a startup entry — letting you **Allow**, **Disable**, **Delete**, or **Revert** the change immediately.

---

## Features

- **Real-time monitoring** across Registry (`Run`, `RunOnce`, `Policies\Explorer\Run`), Startup folders, **Windows Task Scheduler**, **Microsoft Store / MSIX apps**, **Winlogon (`Userinit` & `Shell`)**, and **`StartupApproved` re-enable detection**.
- **Allow, Disable, Delete, or Revert:**
  - **Disable** uses Windows' built-in `StartupApproved` registry mechanism (for `Run` keys and Startup folders), native `put_Enabled(FALSE)` (for Task Scheduler), and `State = 1` (for Store/MSIX apps) — syncing directly with **Task Manager → Startup Apps** and **Windows Settings**.
  - **Winlogon (`Userinit` / `Shell`)** offers **Allow / Revert** so critical Windows logon values are never accidentally deleted.
- **Publisher & Digital Signature verification:** Displays the executable's verified digital signer (via `WinVerifyTrust`) or company name directly in the warning dialog, plus a clickable **"Open file location"** link to inspect the file in Explorer without closing the alert.
- **Re-enable protection (`Disabled → Enabled`):** Alerts you if a previously disabled startup entry is re-enabled later.
- **System Tray icon with 3 visual states:**
  - *Listening* (starting position), *Paused* (standing up), and *Alert detected* (running position).
  - Right-click menu with **Show New Detected Startups**, **Pause Monitoring**, **Silent Mode (Tray Only)**, **Start with Windows**, **Log** submenu, quick Startup folder shortcuts, **About**, and **Exit**.
- **Silent Mode (Tray Only):** Suppresses popups (except critical Winlogon alerts) and switches the tray icon to the running icon with a hover count (`X new startup(s)`). View all detected entries from the tray menu or left-click the icon.
- **History Log & Ignore List:**
  - Automatically logs all startup events and actions to `%LOCALAPPDATA%\StartupMonitor64\history.log` (UTF-8, automatic rotation at 1 MB).
  - Optional **"Ignore future updates"** checkbox on Store/MSIX apps and updated Registry/Task Scheduler entries, saved in `%LOCALAPPDATA%\StartupMonitor64\ignored_updates.txt`.
- **Smart UAC Elevation (`SM64_Delete.exe`):** Performs `HKCU` and user Startup folder actions directly without UAC, and only elevates via `SM64_Delete.exe` when administrator privileges are required (`HKLM`, All Users Startup, protected Scheduled Tasks, Winlogon revert).
- **Single-instance guard:** Prevents duplicate background instances and duplicate alerts.

---

## Companion App: StartupManager

**StartupMonitor64** works best when paired with its companion application, **[StartupManager](https://github.com/Nicce70/StartupManager)** (`StartupManager.exe`).

- **Left-clicking** the `StartupMonitor64` system tray icon automatically launches **`StartupManager.exe`** if it is placed in:
  1. The same folder as `StartupMonitor64.exe`, or
  2. `C:\Program Files\StartupManager\`
- If `StartupManager.exe` is not installed, left-clicking the tray icon opens **Windows Task Manager** directly on the **Startup Apps** tab instead.

Download **StartupManager** here: [https://github.com/Nicce70/StartupManager](https://github.com/Nicce70/StartupManager)

---

## Installation

1. Download the prebuilt executables from the `exe files` folder (or build `StartupMonitor64.sln` in Visual Studio as **Release | x64**):
   - `StartupMonitor64.exe`
   - `SM64_Delete.exe`
2. Place **both executables together** in the same folder, for example:  
   `C:\Program Files\StartupMonitor64\`
3. Run `StartupMonitor64.exe`.
4. Right-click the system tray icon and enable **Start with Windows** *(automatically checks for and offers to clean up any older manual startup shortcuts/entries so the app never starts twice)*.

---

## Command-Line Arguments

| Argument | Description |
|---|---|
| `--silent` *(or `/silent`, `-silent`)* | Starts in **Silent Mode (Tray Only)** — no startup popups (except Winlogon), tray icon switches to the alert icon instead. Overrides `--notray`. |
| `--notray` *(or `/notray`, `-notray`)* | Hides the system tray icon completely and runs invisibly in the background with popup alerts enabled. |

*(Without arguments, StartupMonitor64 remembers your last **Silent Mode** selection from the tray menu in `HKCU\Software\StartupMonitor64`.)*

---

## Monitored Startup Locations

### Registry (64-bit & 32-bit)
- `HKEY_CURRENT_USER\SOFTWARE\Microsoft\Windows\CurrentVersion\Run` *(Allow / Disable / Delete)*
- `HKEY_CURRENT_USER\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce` *(Allow / Delete)*
- `HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\Run` *(64-bit — Allow / Disable / Delete)*
- `HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce` *(64-bit — Allow / Delete)*
- `HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Run` *(32-bit — Allow / Disable / Delete)*
- `HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\RunOnce` *(32-bit — Allow / Delete)*
- `HKEY_CURRENT_USER\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\Explorer\Run` *(Allow / Delete)*
- `HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\Explorer\Run` *(Allow / Delete)*

### Startup Folders
- **All Users:** `C:\ProgramData\Microsoft\Windows\Start Menu\Programs\Startup` *(Allow / Disable / Delete)*
- **Current User:** `C:\Users\%USERNAME%\AppData\Roaming\Microsoft\Windows\Start Menu\Programs\Startup` *(Allow / Disable / Delete)*

### Windows Task Scheduler
- Monitors registered tasks with **At logon** (`TASK_TRIGGER_LOGON`) or **At startup** (`TASK_TRIGGER_BOOT`) triggers, excluding Windows internal `\Microsoft\Windows\...` tasks *(Allow / Disable / Delete)*.

### Microsoft Store / MSIX Apps (`StartupTask`)
- `HKEY_CURRENT_USER\Software\Classes\Local Settings\Software\Microsoft\Windows\CurrentVersion\AppModel\SystemAppData` *(Allow / Disable + optional Ignore future updates)*.

### Winlogon (Critical Logon Values)
- `HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon` — monitors **`Userinit`** and **`Shell`** only *(Allow / Revert — always alerts even in Silent Mode)*.

### Re-enable Monitoring (`StartupApproved`)
- Monitors `HKCU` and `HKLM` `StartupApproved\Run`, `Run32`, and `StartupFolder` for `Disabled → Enabled` changes.

---

## Notes

- Both `StartupMonitor64.exe` and `SM64_Delete.exe` must remain in the **same folder** for elevated actions (UAC) to work.
- History logs and the ignore list are stored in `%LOCALAPPDATA%\StartupMonitor64\` so no write permissions are needed in `Program Files`.
- This is **not the original software by Mike Lin**, but a modern 64-bit reimplementation for Windows 10/11.

---

## Credits

- Original concept: Mike Lin – *StartupMonitor* (2004)
- Updated and reimplemented for 64-bit Windows by Niklas Holmgren (Nicce Inc.).
