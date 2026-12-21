# LarpOS

A native C++ macOS 27 (Golden Gate)-style desktop shell for Windows 11, written from scratch (Win32 + Direct2D + DirectWrite).
It replaces the Windows taskbar with a macOS-style menu bar and Dock, and adds Control Center, Notification Center, Spotlight, a Finder and Liquid Glass effects, all driving real Windows features (Wi-Fi, Bluetooth, volume, brightness, media sessions, notifications, startup apps).

![LarpOS Notification Center, light mode](docs/screenshots/notification-center-light.png)

| | |
|---|---|
| ![Desktop with the menu bar and Dock](docs/screenshots/desktop-dark.png) | ![Control Center and the pear menu](docs/screenshots/control-center-light.png) |
| ![Spotlight](docs/screenshots/spotlight-dark.png) | ![Bluetooth menu with accessory batteries](docs/screenshots/bluetooth-menu-light.png) |

**[See every feature with light and dark screenshots → docs/FEATURES.md](docs/FEATURES.md)**

## Install

Download from the repository's **Releases** page:

| File | What it is |
|---|---|
| `LarpOS-Setup.exe` | Installer. Installs for the current user only (no admin) into `%LOCALAPPDATA%\Programs\LarpOS`, adds LarpOS to Start, and registers it in Settings > Apps > Installed apps so it can be uninstalled there. `/S` installs silently, `/S /run` also starts it. |
| `LarpOS-<version>-portable.zip` | No install. Unzip anywhere and run `bin\LarpOS.exe`. |
| `SHA256SUMS.txt` | Checksums for both files. |

Requires Windows 11 on x64 (Liquid Glass needs build 22000 or newer with transparency effects on). The files are not code-signed yet, so SmartScreen may show "Windows protected your PC" the first time: choose More info, then Run anyway. If you use the portable zip, run `Unblock-File` on it (or tick Unblock in its Properties) before extracting, so the extracted exe isn't flagged as downloaded. Windows 11 with Smart App Control turned on blocks unsigned apps entirely, and company-managed PCs (AppLocker/WDAC) often block apps installed under `%LOCALAPPDATA%`.

**First run:** start LarpOS from Start (or `bin\LarpOS.exe`). It hides the Windows taskbar while it runs and puts it back when it quits. To quit, open the pear menu at the top left and choose **Quit LarpOS**, or run `LarpOS.exe --quit`. To start it at sign-in, turn on **Run on Startup** in the pear menu.

**Uninstall:** Settings > Apps > Installed apps > LarpOS > Uninstall, or run `uninstall.exe /S` from the install folder. The portable copy is removed by deleting its folder.

## Build from source

Needs Windows 11 x64, PowerShell and Node.js (only for the one-time toolchain download). No Visual Studio install or admin rights are needed: the scripts fetch a portable MSVC compiler and Windows SDK from Microsoft's Visual Studio manifest into `toolchain\`.

```powershell
node tools\fetch-msvc.js            # one-time: MSVC + Windows SDK from Microsoft's Visual Studio manifest (no admin)
powershell -File tools\extract-msvc.ps1
powershell -File build.ps1          # -> bin\LarpOS.exe
```

To build the release files (installer, portable zip and checksums) into `dist\`: `powershell -File build-installer.ps1`. Unit tests: `tests\run-tests.ps1` (see `tests\`).

## Run

| Command | What it does |
|---|---|
| `bin\LarpOS.exe` | Starts the shell and hides the Windows taskbar until it quits |
| `bin\LarpOS.exe --keep-taskbar` | Starts the shell and leaves the taskbar visible |
| `bin\LarpOS.exe --quit` | Quits a running shell cleanly (restores the taskbar, frees the menu-bar work area) |
| `bin\LarpOS.exe --snapshot out.png --scene N [--size W H] [--light/--dark]` | Renders a scene offscreen to PNG: 0 desktop, 1 Finder, 2 Spotlight, 3 Control Center + menu, 4 Finder + About, 5 Dock over Finder, 6 Wi-Fi menu, 7 Battery menu, 9 Finder list view (add `--finder-view 2` for column view), 10 Shut Down alert, 14 Now Playing source and output menu, 16 Notification Center, 17 volume pop-up and a banner, 18 an opened notification stack, 20 Mission Control |
| `bin\LarpOS.exe --wallpaper-file pic.jpg` | Uses this picture for the run in place of the Windows desktop background (for snapshots and tests) |
| `bin\LarpOS.exe --legacy-glass` | Any mode above with the v1 glass (blurred wallpaper only), for A/B comparison |
| `bin\LarpOS.exe --bench out.csv [--light/--dark]` | Offscreen frame timing of the Dock and Finder surfaces, v1 glass vs current glass, on the same hardware DC render target as live |

**Alt+Space** opens Spotlight (Win+Space belongs to Windows). **Ctrl+Up** opens Mission Control (also "Mission Control" in Spotlight). The emblem menu has **Quit LarpOS**.

**Full screen:** View > Enter Full Screen works for any app. LarpOS first sends the app's own full-screen key (F11, or Win+Shift+Enter for Store apps); if the window still doesn't cover its screen after 0.6 s, LarpOS takes off its frame and stretches it over the whole screen. Press **F11** to leave. The menu bar and Dock hide while any window covers the main screen. Quitting LarpOS puts every such window back, and so does the next start after a crash.
**The maximize button is full screen** on every screen, like macOS's green button: the window fills the whole
screen with its title bar kept, and that screen's menu bar (and the Dock, if it is there) hides. Rest the pointer on
the bottom edge to bring the Dock back. Press maximize again (or F11, or View > Exit Full Screen) to put the window back at its old size. Windows that
open maximized stay ordinary maximized windows. Start LarpOS with `--keep-maximize` to keep Windows' usual maximize,
which stops at the menu bar and Dock. Over View > Enter Full Screen (no title bar), the top edge brings the menu bar back.

**Minimize (genie):** a minimized window is sucked into its app's Dock icon, as on macOS (into the Trash end of the
Dock when its app has no icon). Restoring it from the Dock (clicking the icon, a window preview, or a window in the
icon's right-click menu) pours it back out. Hold **Shift** while minimizing for slow motion. Windows' own minimize and
maximize animation is off while LarpOS runs and comes back when it quits. Start LarpOS with `--keep-minimize` to keep
Windows' animation instead.

**The Dock follows the pointer** between screens, as on macOS. On a screen with nothing below it (the laptop), rest
the pointer on the bottom edge for a quarter second. On a screen whose bottom edge leads into another screen (an HP
monitor above the laptop), the pointer stops at that edge for a moment: stop there and the Dock comes over, or keep
pushing to cross as usual. Dragging with a button held is never stopped. Window previews and the genie follow the Dock:
a window on a screen below the Dock is sucked up across the screens into its icon and pours back down when restored.
The Dock goes back to the main screen when its screen is unplugged or LarpOS restarts. Start LarpOS with
`--keep-dock-on-main` to keep it on the main screen.

**Run on Startup** (pear menu): a switch that adds LarpOS to Windows' per-user startup list (`HKCU\...\CurrentVersion\Run`), the same list Settings > Apps > Startup and Task Manager show. Turning it off there shows the switch off; turning the switch on again clears that. The entry points at the copy of LarpOS that turned it on, and is repointed if that folder moves. At sign-in Windows starts it a few seconds after the desktop appears, so the taskbar shows briefly first.

## Features

Screenshots of each feature, in light and dark mode, are in [docs/FEATURES.md](docs/FEATURES.md).

- **Menu bar**: transparent bar whose text turns white or black to suit the wallpaper under it, emblem menu (About, Settings, Force Quit, Sleep, Restart and Shut Down behind a macOS-style confirmation with a 60 s countdown, Lock, a Run on Startup switch, Quit), live app name, File/Edit/View/Go/Window/Help menus that act on the front app or on LarpOS's own Finder, with shortcut labels in Windows key names (Ctrl+W, Alt+F4, Win+L) that work where they are shown, Wi-Fi and Battery flyouts (join saved networks, Wi-Fi on/off, charge and time left, Windows power mode), Spotlight, Control Center, clock. Clicking the menu bar briefly shows the real Windows taskbar so tray icons stay reachable. The menu bar and Dock are registered as AppBars so maximised windows fit between them.
- **Dock**: Liquid Glass pill, cosine magnification, hover labels, launch bounce, running dots, pinned apps kept apart from other open apps (right-click > Keep in Dock; pins saved in `%APPDATA%\LarpOS\dock-pins.txt`), right-click Open/Quit, Trash. Clicking the icon of the app in front minimizes its front window, as on the Windows taskbar; the next click restores it. Drop files on an app's icon to open them with it, or on the Trash to move them to the Recycle Bin.
- **Desktop icons**: the Desktop folder (and the Public desktop Windows merges in) on the main display, filling from the top right down each column as on macOS, with two-line white labels. Click to select (the desktop then takes the keyboard, like clicking the desktop makes Finder active on macOS), double-click or Enter to open, arrow keys, F2 rename, Delete to Trash, Ctrl+C / Ctrl+V, Ctrl+Shift+N, Alt+Enter. Drag an icon to another spot (it snaps to the nearest free grid slot), onto a folder or app icon, into Finder, onto the Dock or into any other app. Every item keeps its spot (`%APPDATA%\LarpOS\desktop-icons.txt`); new files take the next free slot, or the spot where they were dropped. Right-click the desktop for New Folder, Paste, Get Info, Change Wallpaper and Clean Up (by Name, Kind or Date Modified). The icons update by themselves when files are added, renamed or removed. To hide them, turn off **Show Desktop Icons** in the desktop's right-click menu or the Pear menu; the desktop is then plain wallpaper that takes no clicks, keys or drops, and the same switch brings the icons back in their spots. The choice is saved in `HKCU\Software\LarpOS\ShowDesktopIcons`; until you pick, LarpOS follows Windows' own desktop View > Show desktop icons.
- **Drag and drop** (`src/dragdrop.cpp`): drag files from Finder or the desktop into File Explorer, mail, chat or any app, and drop files from anywhere onto Finder (the open folder, a folder or app row/icon, or a sidebar location), the desktop or the Dock. Drops go to Windows' own drop handler for that folder or app, so moves within a drive, copies across drives, Ctrl to copy, Alt to make a shortcut, progress, name conflicts and Undo work as in Explorer.
- **Finder**: edge-to-edge glass sidebar (Favorites, Locations with Explorer-style drive names), back/forward, icon grid, list view (Name, Date Modified, Size, Kind) and column view with a preview column (Ctrl+1 / Ctrl+2 / Ctrl+3), right-click menus, New Folder (Ctrl+Shift+N), inline Rename (F2), Move to Trash (Delete, to the Recycle Bin), Copy/Paste in Explorer's clipboard format (Ctrl+C / Ctrl+V), Get Info (Alt+Enter), Ctrl+N / Ctrl+W / Ctrl+F, search filter, keyboard navigation, traffic lights (close/minimise/zoom), drag and resize.
- **Spotlight**: glass search bar, Start-menu app index, built-in commands, inline calculator.
- **Mission Control**: Ctrl+Up. The windows on the pointer's display fly out of place into a non-overlapping layout over the wallpaper (live DWM thumbnails, same scale for all, rows keep their on-screen order) with the Dock still up. Pointing at a window rings it in blue and shows its app icon and title; click it (or pick with the arrow keys and Enter) to bring it forward. Click the wallpaper, press Esc or Ctrl+Up again to put everything back. Minimized windows stay in the Dock, as on macOS.
- **Control Center**: Wi-Fi and Bluetooth flyouts, Nearby Share, Focus (turns Windows Do Not Disturb on and off), Dark Mode (live theme switch), Display and Sound sliders that set the real brightness and volume, follow the brightness and volume keys, and move 5% per mouse-wheel notch, Now Playing (the current Windows media session: title, artist, artwork, previous / play-pause / next; src/media.cpp). Clicking the artwork or title, or the speaker button on the Sound slider, opens Playing From (pick which app the controls drive; the pick holds until that app ends its media session) and Output (switch the playback device for every app).
- **Notification Center**: click the clock. A glass column slides in from the right with Windows notifications (stacked per app; click a stack to open it, hover for the close button) above Calendar, Clock and Battery widgets. New notifications also show as macOS-style banners at the top right for 5 s (not while Do Not Disturb is on). Notifications come from Windows' notification list (src/notify.cpp); where Windows or a Group Policy denies access, the column says so and shows only the widgets.
- **Accessory batteries**: connected Bluetooth devices that report a charge (the same number Settings › Bluetooth shows) appear as `77%` in the Bluetooth menu and as rings next to this PC's in the Battery widget (up to 3 devices). Each device gets a macOS-style icon (Magic Mouse, keyboard, trackpad, AirPods / AirPods Pro / AirPods Max, earbuds, headphones, microphone, speaker, iPhone, iPad, watch, game controller, pen) chosen from the Bluetooth Class of Device or LE Appearance Windows reads from the device, Apple's product id, then the name (src/quickcontrols.cpp `BtClassify`, src/devicons.cpp).
- **Volume and brightness pop-up**: the macOS 27 Sound / Display pop-up under the menu bar's right end. The volume keys step 1/16 like macOS and no longer show Windows' volume flyout (`--keep-volume-keys` gives them back to Windows); brightness keys show it too, but Windows' own brightness flyout still appears next to it.
- **About This PC**: chip, memory, display, Windows version.
- **Light and dark mode** follow Windows at start and can be switched live.
- Built-in apps map to Windows equivalents (Safari → Edge, Mail/Calendar → Outlook, Notes → Notepad, Terminal → Windows Terminal, and so on).

## Assets and licences

- UI font: **Inter** (SIL Open Font License, `assets/fonts/OFL.txt`) as the SF Pro look-alike; falls back to Segoe UI Variable.
- Glyphs: Segoe Fluent Icons (ships with Windows 11).
- App icons and the LarpOS emblem are original and drawn in code (`src/gfx.cpp`). No Apple artwork is used.
- LarpOS ships no wallpapers. The desktop shows your Windows background (Settings > Personalization > Background) with the same fit mode, including slideshow, Windows Spotlight and solid colours, and updates when you change it. Right-click the desktop and choose Change Wallpaper… to open that page.

## Known gaps (for review)

- Glass over other windows bends a Windows Graphics Capture copy of the display it sits on (one capture per display, rebuilt when a display is plugged in, removed or moved; `src/capture.cpp`, `src/backdrop.cpp`) and is committed through DirectComposition just before the surface updates, so it keeps up with the Dock's magnification. Where a capture isn't available (for about 0.1 s after start or a display change, or a display that refuses capture) it falls back to DWM's host backdrop blur (Windows 11 22000+ with transparency effects on), whose blur radius is fixed by Windows and which can still trail the Dock's magnification by a frame. With transparency effects off it falls back to the blurred wallpaper; toggling the setting needs a restart.
- Edge refraction (the lens band and rim highlight in `src/gfx.cpp`) shows in Finder and in snapshots. On some PCs Windows rejects the host backdrop as the lens input, and then the Dock, menus, Spotlight and Control Center show blur without the edge bending.
- Multiple monitors are supported (menu bar on each screen; the Dock follows the pointer). Changing the main display's scale while LarpOS runs re-lays out the menu bar, Dock and app icons without a restart. Each display is drawn at its own scale: a second display's menu bar, the Dock while it is there, and the menus, Control Center, Notification Center, Dock previews and Mission Control opened on it all use that display's scale, and a Finder window dragged across re-scales as it crosses. Tested offscreen and live with both displays at 100% (each surface reports its own display's scale); the mixed-scale case (for example the laptop at 175% and an external display at 100%) still needs a live check. App icons are cached at the main display's scale, so on a display with a higher scale they can look slightly soft.
- Mission Control shows the windows on the pointer's display only, with no Spaces bar. Desktop icons and Finder select one item at a time (no Shift/Ctrl multi-select or drag-to-select box yet), so a drag carries one item.
- Calendar events: Windows' calendar API is denied by Group Policy on managed PCs (AppPrivacy\LetAppsAccessCalendar = 2, as on Tesla laptops), so the Calendar widget says "Events managed by your organization" there. LarpOS reads no calendar elsewhere yet.
- Display brightness on external monitors uses DDC/CI (tested on an HP E242: set, read back and restored); monitors without DDC/CI keep their own brightness.
