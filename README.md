# GpuThermalGuard

English | [繁體中文](README.zh-TW.md)

**A lightweight Windows GPU thermal protection and real-time monitoring utility for NVIDIA GPUs, powered by NVML -- now with an in-game overlay.**

GpuThermalGuard watches GPU telemetry in real time and applies a preconfigured lower power limit when a dangerous temperature or a rapidly rising thermal trend is detected. It is a small native C++/Win32 application designed to remain useful precisely when GPU stability is in question.

> [!WARNING]
> This is an independent mitigation tool, not an NVIDIA product and not a firmware, driver, cooling, or hardware repair. It cannot guarantee prevention of every TDR. A defective or affected board may still require an official SKU-matched VBIOS update or RMA.

![The GTG dashboard drawn inside a Direct3D 12 game at 4K: temperature, power, VRAM, GPU, CPU, RAM, network and FPS, with the wall clock in the header and 19 minutes of play time on the FPS card](docs/images/overlay-dx12-4k.jpg)

## What's new in 1.3.17

The next release here after 1.3.0. The versions between them were not released here; their changes are all in this one.

- **An alert when the GPU driver is reset, and lower power after it.** When Windows logs that the driver was reset (a TDR), GTG shows an alert that stays until you dismiss it, and holds the card at Safe Power until you restore it by hand. A driver error without a reset only alerts ([After a driver reset](#after-a-driver-reset)).
- **AI agents can use GTG, as far as you allow.** `gtg-mcp.exe` is an MCP server beside GTG: an agent can read GTG, try a power limit for a while, and save one. Everything is off until you tick it ([AI agents (MCP)](#ai-agents-mcp)).
- **End a process from Details**, when it holds the memory or the GPU you need ([Ending a process](#ending-a-process)).
- **Host View.** Double-click the Hosts record for one page per paired host: its link, health, version and every reading ([Host View](#host-view)).
- **GPU and VRAM without an NVIDIA GPU.** On AMD and Intel graphics, integrated ones included, the readings come from Windows. Monitoring only ([Without an NVIDIA GPU](#without-an-nvidia-gpu)).
- **OSD background**, from opaque to none ([OSD background](#osd-background)).
- **Update from another GTG** on your network, for a machine that should reach neither GitHub nor a share ([Updates](#updates)).
- **Corrected readings.** An app's RAM includes the files it has mapped, NET is the rate over the last second, and FPS reads 32-bit programs and programs with two windows drawing at once. A low frame rate no longer raises a warning.
- **At start, GTG lowers a card that is above your Working Limit** to that limit. It used to leave it until you applied it ([Protection behavior](#protection-behavior)).

## What 1.3.0 added

- **The Direct3D 12 overlay attaches again.** A Windows update brought a Direct3D 12 runtime (`D3D12Core.dll` 10.0.26100.9818) whose `Signal` begins with an instruction too short for the overlay's patch, and from then on the overlay refused every Direct3D 12 game on that machine. GTG now hooks `Signal` by swapping its pointer in the command queue's vtable instead ([Built on Splice](#built-on-splice)).
- **Details.** Double-click a record to see the ten apps behind it, with GPU, VRAM, CPU, RAM and network for each. Double-click an app to open the folder it works in ([Details](#details)).
- **A clearer overlay log.** The overlay's startup log names the game and the Direct3D 12 runtime it runs on, and tells a game that was closed from a failure.

## What 1.2 added

- **Updates from GitHub.** GTG checks this repository's releases once a day and tells you when a newer one is out. Nothing installs until you agree; then it updates itself at a moment that costs no protection, restarts, and goes back to the previous version if the new one does not come up. A share on your own network can take GitHub's place ([Updates](#updates)).
- **Hosts.** Pair GTGs on the same network with a one-time code, and each shows the others as a ninth record on its dashboard. The Hosts dialog can also update them, one after another ([Hosts](#hosts)).
- **The program behind a high load.** When GPU, VRAM, CPU or RAM stays high, the OSD names the program responsible over that record's curve ([Top-app names](#top-app-names)).
- **Tiny.** The compact OSD folds into one small cell of bars ([Tiny](#tiny)).
- **Cards.** The expanded OSD can draw each record as a card with its full reading and its own curve ([Cards](#cards)).
- **A violet dot on the tray icon** while a newer version is waiting.
- **Without an NVIDIA GPU, GTG monitors instead of restarting.** CPU, RAM, NET, FPS, the OSD, Hosts and updates work, and the status line says there is no protection. Before 1.2.6, such a machine saw GTG appear and vanish every few seconds.
- **Signed releases.** From 1.2.6 the executables carry the project's own certificate, and the updater installs from GitHub only what it signed. The certificate is self-signed, so Windows still shows an unknown publisher ([Updates](#updates)).

## What 1.1 added

- **The overlay reaches games that bring their own Direct3D 12 runtime.** Some games ship the Agility SDK's `D3D12Core.dll` in their own folder. GTG used to work out the overlay's Direct3D 12 entry point from the runtime in Windows, which is not the one those games run, and refused them with a red O. It now works it out from the runtime the game actually loaded ([how](#how-it-works)).
- **One attach, one pause.** On Direct3D 12 the overlay places seven hooks. They used to go in one at a time, each suspending the game's threads on its own; [Splice](https://github.com/allenk/splice) 1.2 installs them as one transaction, so the game's threads are suspended once and the seven go in together or not at all.
- **A failed attach says why.** `GpuThermalGuard-overlay-startup.log`, beside the EXE, now records the reason an attach was refused instead of a bare error number.
- **Fixed: the history timeline in the first hour after the computer starts.** Until the machine had been up for 55 minutes, the thumb of a chart following live sat part-way along the track, and a drag could move it only within a small part of it.

## What 1.0 added

- **In-game overlay.** The dashboard is drawn inside Direct3D 11 and Direct3D 12 games, so it stays visible in exclusive and borderless fullscreen where a desktop window cannot. Nothing is injected until you press the overlay hotkey with a game in front. Built on [Splice](https://github.com/allenk/splice).
- **Overlay hotkey.** `Alt`+`F10` by default, recorded the way PowerToys records shortcuts, checked against Windows for conflicts.
- **The overlay stands in for the desktop OSD.** With **Hide desktop OSD in game** checked (the default), the always-on-top OSD steps aside while a game with the overlay is in front, and comes back the moment you leave it.
- **The O.** A small ring beside the status dot shows the overlay's state and works like the hotkey: indigo, press to attach; yellow, the game in front has the overlay; turning, attaching; a brief red, that program cannot take one.
- **Drag from anywhere in the header**, its buttons included; the outline lights up while the OSD moves.
- **A new way of measuring FPS.** GTG now tells whether a game's frames are composed by Windows or flipped straight to the screen, and counts the right thing for each.
- **Wall clock and play time.** The OSD header shows the time when the pointer is away; the FPS card shows how long you have been playing.
- **Magnetic alignment.** The OSD snaps to screen and taskbar edges while you drag it.
- **Light and dark themes**, following Windows or chosen by hand, and a redesigned main window.

## Downloads

Each release has two packages. The programs in both are the same files; the overlay is the DLL beside them.

| Package | Contents | For |
| --- | --- | --- |
| `GpuThermalGuard-<version>-windows-x64.zip` **(recommended)** | `GpuThermalGuard.exe`, `gtg_overlay.dll`, `gtg-mcp.exe` | everyone; the only way the dashboard is visible in fullscreen games |
| `GpuThermalGuard-<version>-no-overlay-windows-x64.zip` | `GpuThermalGuard.exe`, `gtg-mcp.exe` | machines that never need the in-game overlay |

Without `gtg_overlay.dll` beside the EXE, the overlay controls are not shown and no hotkey is registered. Add the DLL and restart GTG to enable it.

`gtg-mcp.exe` is for [AI agents](#ai-agents-mcp). It does nothing unless an agent's client starts it, and GTG works without it.

From 1.2.5 each release also carries `gtg-update.json`, `GpuThermalGuard.exe` and `gtg_overlay.dll`, and from 1.3.17 `gtg-mcp.exe`, as separate files. Those are what GTG's updater reads; to install by hand, take a ZIP. 1.1.0 has no updater, so moving from it to 1.2.5 is by hand, once.

## Screenshots

| Light | Dark |
| --- | --- |
| ![The main window in the light theme](docs/images/main-light.png) | ![The main window in the dark theme](docs/images/main-dark.png) |

Screenshots show one workstation's settings, not recommended limits for every GPU.

## In-game overlay

| Direct3D 12 | Direct3D 11 |
| --- | --- |
| <img src="docs/images/overlay-dx12.gif" alt="The overlay in a Direct3D 12 game, updating twice a second with the clock in its header and play time on the FPS card" width="240"> | <img src="docs/images/overlay-dx11.gif" alt="The overlay in a Direct3D 11 game, reading 229 FPS with one minute of play time" width="220"> |

A desktop OSD is a window, and a game in exclusive fullscreen -- or one that keeps itself on top -- simply covers it. The overlay draws the same dashboard **inside the game's own frame**: GTG renders it, and a small DLL in the game uploads the picture and draws it just before the game presents. Same records, same arrangement, same size, placed where the desktop OSD sits on its screen.

### How it works

1. **Overlay** in the main window is checked by default. It registers the hotkey; it injects nothing.
2. Bring a game to the front and press the hotkey (or click the O on the desktop OSD). GTG starts a short-lived helper (the same EXE), which checks the target -- a native 64-bit process in your session, not a system or critical process, not under the Windows directory, not GTG itself -- works out the Direct3D entry points **in its own process** without touching the game, and only then loads `gtg_overlay.dll` into the game. In our tests the dashboard appears in well under a second.

   A game that carries its own Direct3D 12 runtime gets one more step. The helper finds the `D3D12Core.dll` the game loaded -- exactly one, or it refuses -- checks offline that Microsoft signed it, and loads it into **its own process only**, to work out the entry point from the same runtime the game runs. Nothing the game chose is changed, and a game without its own runtime takes the same path as before.
3. Press the hotkey again in that game to hide the overlay, and again to show it.
4. Up to **four games** can carry the overlay at the same time; each has its own session.
5. If the program in front cannot take the overlay, the O flashes red. That program is not tried again while it runs, and it does not use up one of the four places.

The DLL stays loaded until the game exits -- hiding the overlay or switching the feature off stops drawing, it does not unload code from a running game. The helper process lives as long as the game does and ends with it. Restart a game before replacing GTG's files.

### The O

| Clock | Buttons | Overlay live |
| --- | --- | --- |
| <img src="docs/images/compact-clock.png" alt="The compact dashboard as one column, its header showing the green status dot, an indigo O and the time" width="148"> | <img src="docs/images/compact-buttons.png" alt="The same header with the pointer over it: the indigo O, the lock and the chevron" width="148"> | <img src="docs/images/compact-overlay-live.png" alt="The same header while the game in front has the overlay: the O is yellow" width="148"> |

The ring beside the status dot is the overlay's state, and a button that does what the hotkey does:

- **Indigo** -- the program in front does not have the overlay; click to attach it, or to show it again.
- **Yellow** -- the program in front has the overlay; click to hide it. The overlay's own copy always shows a yellow O.
- **Turning** -- attaching. The ring turns and warms towards yellow until the overlay draws; clicks are ignored meanwhile. Some games take several seconds.
- **A brief red** -- that program cannot take the overlay. The hotkey gives the same signal, so a press is never silent.

The OSD never takes the keyboard focus, so a click on the O acts on the program you were using -- the same one the hotkey would.

### Hiding the desktop OSD in game

**Hide desktop OSD in game** (bottom left of the main window, checked by default) lets the overlay stand in for the desktop OSD: while a game with the overlay is in front, the always-on-top OSD is hidden, so nothing is drawn twice and Windows has no extra window to compose over the game.

The OSD comes back as soon as you leave the game -- `Alt`+`Tab`, the Start menu, Task Manager, `Ctrl`+`Alt`+`Del`, the hotkey, or the game exiting -- with its buttons showing instead of the clock, so you can move it straight away. Going back into the game hides it again after half a second, so a quick `Alt`+`Tab` does not make it flash. With several games carrying the overlay, whichever is in front decides. Uncheck the option to keep both.

### Overlay hotkey

<img src="docs/images/overlay-hotkey.png" alt="The overlay hotkey dialog showing Alt and F10 as keycaps" width="360">

Press the combination you want; it is shown as keycaps and checked as you type. A combination needs `Ctrl`, `Alt`, `Shift` or `Win`; `F12` is refused because Windows reserves it for debuggers; a combination another program already holds is reported instead of saved. While the dialog is open and in front, the keys you press go to it and nowhere else, so `Alt` opens no menu and `Win` no Start.

### Colour

**Auto SDR (skip prompt)** is checked by default: the overlay assumes the game is SDR and draws without asking. Unchecked, the first press in each game asks whether to interpret it as SDR or to stay strict. HDR output is not supported; an overlay on an HDR game may look too bright or washed out.

### What it supports, and what it does not

- **Supported:** native 64-bit Direct3D 11 and Direct3D 12 games, windowed, borderless or fullscreen.
- **Not supported:** Vulkan, OpenGL and Direct3D 9 games (the desktop OSD still works over them where it can be seen), 32-bit games, HDR.
- **Not a target:** programs that redraw only part of their window or present without a window of their own -- terminals, browsers, most desktop applications. The overlay is for games; on such a program the O turns for up to ten seconds and then flashes red.
- **Anti-cheat.** GTG does nothing to hide from anti-cheat: no hidden modules, no manual mapping, no unlinking. A game with anti-cheat may refuse the overlay or treat it as a cheat. **Do not use the overlay in protected or competitive online games.** Where a game refuses it, that game is unsupported.

### Built on Splice

The overlay hooks the game's present path with [Splice](https://github.com/allenk/splice), a cross-platform, type-safe C++ hooking library by the same author. Installing a hook into a process whose render thread may be executing the very bytes being replaced is the hardest case there is, and it shaped Splice: atomic five-byte installs through a nearby relay, strict exact-site installation, coordination of the threads caught inside the patch, and since 1.2 a set of hooks installed as one transaction -- one thread enumeration, one suspension, all or nothing. The [Splice 1.2 notes](https://github.com/allenk/splice#new-in-120) give the install times measured in this overlay's startup log, and the limits of those few samples.

Splice 1.3 added the other way to hook a method: replace its pointer in the object's vtable rather than patch its code. The overlay uses it for Direct3D 12's `Signal` alone, since a Windows runtime started that function with an instruction too short for a five-byte patch. The swap is a compare-and-swap, made only while the slot still holds the `Signal` the helper worked out from the game's own runtime; if another program has already replaced it, the game is refused rather than chained. `Present` keeps its in-place patch, because a vtable pointer can be taken over by any other overlay that writes the same slot. See the [Splice 1.3 notes](https://github.com/allenk/splice/blob/main/CHANGELOG.md#130---2026-11-15). Splice is a submodule of this repository, so the code that writes into the game is open for anyone to read.

## The desktop OSD

### OSD at a glance

<img src="docs/images/osd-guide.jpg" alt="A labelled guide to the compact OSD: the status dot, the O, the lock and the chevron in the header; the Temp, Power, VRAM, GPU, CPU, RAM, NET and FPS cards below; and the clock that takes the buttons' place when the pointer is away" width="760">

- **Status dot** -- the protection state.
- **The O** -- the in-game overlay; a click does what the hotkey does (see [The O](#the-o)).
- **Header** -- drag it to move the whole OSD.
- **Chevron** -- switch between the compact and the expanded OSD.
- **Lock** -- unlock to drag cards into a new order or a second row, then lock again.
- **Clock** -- when the pointer leaves, the lock and the chevron give their place to the time.
- **Cards** -- Temp, Power, VRAM, GPU and CPU; RAM (physical use is the number, virtual commit is drawn behind it); NET (receive ↓, transmit ↑, in MB/s); FPS (frame rate, graphics API, resolution and play time).

Locked, the OSD is for reading; unlocked, it is for arranging.

<img src="docs/images/overlay-arrange.gif" alt="Over a game at 4K: unlocking the compact dashboard, dragging its cards from two rows into one column, then double-clicking the RAM and NET cards" width="480">

A one-minute walkthrough of an earlier release, recorded over a game at 4K, is on [YouTube](https://www.youtube.com/watch?v=1urYDlP_he0).

### Expanded OSD

<img src="docs/images/osd-expanded.png" alt="The expanded OSD: a full-width curve for each record, with the frame rate's graphics API and resolution and play time on the FPS lane" width="560">

Each record gets a full-width curve of the last 30 seconds, with its value on the right.

When the screen is short, the rows get shorter rather than the OSD changing form on its own; earlier versions switched to a fixed set of cards there, without RAM, NET or curves.

### Cards

<img src="docs/images/osd-cards.png" alt="The expanded OSD as cards, two across: Temp, Power, GPU, VRAM, CPU and RAM each with its reading and curve, the highest value on Temp and VRAM; NET with both directions; Hosts with two paired PCs as bars; and FPS across the bottom with its graphics API and resolution" width="560">

**Cards**, beside the OSD size in the main window, draws the expanded OSD as cards instead of lanes: two across, in your order, each with the full reading, the highest value in the window, the frame source on FPS, and its own curve with its thresholds. Lanes and cards use the same window, so switching between them neither moves nor resizes the OSD. It is off by default.

Changing the OSD size keeps the OSD's top-right corner where it is, so an OSD docked on the right edge stays docked.

### OSD background

**OSD Background** in the main window sets how solid the panel behind the OSD is, from 100 % (opaque) to 0 %; 85 % is the default. Text, curves and alerts keep their full strength at every step. If the OSD sits over white windows most of the time, 90 % or more reads better. The in-game overlay uses the same setting.

### Compact OSD

![Compact OSD, one row of eight live metrics with 30-second miniature trends, the network card showing both directions and the FPS card its graphics API and resolution](docs/images/osd-compact.png)

Use the chevron in the OSD header to switch between the full charts and compact mode. Compact mode shows each record as a small card with a live value and a 30-second miniature trend. **RAM**, **NET** and **FPS** each add a card; unchecking one returns the layout to the records that remain. The chevron stays where you clicked it: the window grows and shrinks to its left, so clicking repeatedly expands and collapses in place.

By default every enabled record sits on one row. You can also arrange it into two rows:

![The same compact OSD arranged into two rows of four cards](docs/images/osd-compact-two-rows.png)

Or into a single column, which suits a screen edge:

<img src="docs/images/osd-compact-column.png" alt="The same eight records as one vertical column of cards" width="164">

Protection alerts and telemetry warnings remain visible in the header. Switching views does not pause monitoring or change protection settings. Each view reopens where you left it.

### Tiny

The compact OSD can fold into one small cell under its header: a bar for each record, in your order, with its initial underneath -- `T P G V C R F N`, and `H` for Hosts -- and no numbers. A bar brightens and pulses when its record needs a look: by the same rules as the [top-app names](#top-app-names), and by the protection state for temperature and power. The FPS bar shows how far the frame rate is from its recent median and never raises a warning.

The fold control is the small mark in the middle of the OSD's bottom edge, shown while the pointer is over the OSD. Folding and unfolding keep the top-right corner in place, and the choice is remembered. The in-game overlay shows the same form; the chevron still opens the expanded OSD.

### Arranging the compact OSD

![Unlocking the compact OSD, dragging cards to reorder them and into a second row, then locking it again](docs/images/osd-arrange.gif)

The lock control left of the chevron toggles between locked, where the cards ignore the pointer, and unlocked, where they do not. Locked is the resting state and is drawn quietly; unlocked turns amber, because an always-on-top window that accepts drags should say so.

Unlocked, press a card and release it where you want it:

- release it on the same row to reorder,
- release it below the row to move it into a second row,
- release it on the first row to bring it back up.

Any row can hold a single card, so the whole dashboard can be one column. The expanded OSD follows the same order. The arrangement is remembered between runs, and **Reset OSD layout** in the tray menu restores the default.

### Magnetic alignment

Dragging the OSD by its header pulls it onto the edges of the screen it is on -- the taskbar's edge and the screen's own edge both -- and onto the seam between two monitors. Drag past the edge and it lets go. Hold `Shift` to place it freely.

The whole header is a handle, its buttons included: a press that moves is a drag, a press that stays put is a click. While the OSD is moving, its outline lights up.

### Wall clock

Two seconds after the pointer leaves the OSD, the lock and the chevron give their place to the time, `23:59:59`; they come back the moment the pointer returns. The O stays. While the arrangement is unlocked the buttons stay too, because the amber lock is the one thing you must not miss. When the OSD comes back from behind the overlay, it shows its buttons until the pointer has been over it once. The in-game overlay cannot be clicked, so it always shows the clock.

### Play time

The FPS card carries how long you have been playing, in yellow in the corner of its curve: `42 min`, then `7.2 hr`, up to `99.9 hr`. It counts only while a game has a steady frame rate, so `Alt`+`Tab`, menus and loading screens pause it rather than reset it. A restarted game carries on. When the game being counted has had no frame rate for three minutes -- you moved to another game, or stopped -- the count goes to whatever is playing now, with the time it earned in those three minutes added back. It is kept in memory and starts again with GTG.

### Top-app names

When GPU, VRAM, CPU or RAM stays high, the name of the program responsible appears over that record's curve, in the compact cell and in the expanded lane. A record counts as high after eight seconds above its threshold and stops ten seconds after it falls below the lower one:

| Record | Above | Below |
| --- | --- | --- |
| GPU | 70 % | 55 % |
| VRAM | 70 % | 60 % |
| CPU | 80 % | 60 % |
| RAM | 85 % | 75 % |

At ordinary load nothing is shown. The name is the program's own description in the Windows display language, or its file name, shortened -- version numbers and build suffixes such as `-Win64-Shipping` dropped -- to at most 20 letters. The processes of one program are added together, each `svchost` is named after its services, WSL and other virtual machines are named as such, and a process GTG cannot identify is never named. With two NVIDIA adapters, GPU and VRAM stay silent rather than guess. A name too long for its place scrolls on the desktop OSD and turns pages every two seconds in the overlay.

**Top app** in the main window turns it on and off (on by default). The process list is read once a second on a low-priority thread that never touches NVML or the protection loop, and that thread pauses itself for a minute if it uses more CPU than it is allowed. The names shown are written to the diagnostic log.

### Details

A name over a curve says who is on top. **Details** shows the rest: double-click GPU, VRAM, CPU or RAM on the expanded OSD, a lane or a card, and the same window shows the top ten apps under the same header, the way Task Manager would list them -- one row per app with its number of processes, and GPU, VRAM, CPU, RAM and NET columns, each tinted by its share of the whole. It opens sorted by the record you double-clicked; click a column heading to sort by another. Only apps that use something are listed.

<img src="docs/images/osd-details.png" alt="Details opened on RAM: the top ten apps sorted by RAM, each with its number of processes and GPU, VRAM, CPU, RAM and NET columns tinted by share, Reclaim at the top right, and 906 processes read every second at the bottom" width="560">

- **From the compact OSD** every cell opens it too, except RAM and NET, which keep their own double-click actions, and Hosts, which opens [Host View](#host-view). The list button left of the chevron on the expanded header opens it on GPU, or on CPU where there is no GPU column (more than one NVIDIA GPU, or no GPU Windows can read).
- **Which process it is.** One app can be several processes; the same `python.exe` may be two unrelated servers. For each row and column Details keeps the process that uses the most. Click the **App** heading to show where that process works -- the last folder of its working directory -- and click again for its process ID.
- **Open the folder it works in.** `Python (4)` holding 40 GiB of VRAM does not say which project it is. Hover the row and the bottom line shows `PID · path` for that process; double-click it and Explorer opens its working directory. Local drives only, never a network path. GTG reads the working directory of 64-bit processes only, only while Details is open, and never reads a command line, which can carry keys.
- **What RAM counts.** The memory an app's processes hold for themselves, plus the files mapped by the one that maps the most. A model server that maps its weights instead of loading them is counted with them; Task Manager's Processes page leaves them out.
- **Network per app.** The NET column, in MB/s, comes from a Kernel-Network ETW trace that runs only while Details is open and needs Administrator rights; without them the column says so. It counts traffic where Windows attributes it: SMB serving another machine counts as System, traffic WSL sends out through its NAT is not seen at all, and traffic between Windows and WSL counts on the Windows side.
- **Actions.** Sorted by RAM, the top right holds **Reclaim** ([releasing host memory](#releasing-host-memory)); sorted by NET, **Latency** ([a verdict on the network path](#a-verdict-on-the-network-path)).

`‹` goes back to the lanes or cards. Collapsing or hiding the OSD closes Details, and the in-game overlay never shows it. The table comes from the same low-priority sampler as the top-app names, which does the extra work only while Details is open, and runs for Details even with **Top app** off.

#### Ending a process

When a program has taken the memory or the GPU, Task Manager can be slow to open and slow to search. In Details, click a row to select the process behind it, the one the bottom line names with its PID, and the control at the top right becomes **End**. Press it, then press it again within three seconds, while it says **Sure?**.

GTG asks the program to close, as its own X would, and waits five seconds. If the program answers but stays open, perhaps asking about unsaved work, GTG stops there and offers **Force**, with the same two presses. A program that is not responding or has no window is ended by force.

- It ends one process, not the row: for `Python (4)`, the one that uses the most of the sorted column.
- What a program had not saved is lost when it is ended by force.
- GTG refuses to end itself, a process Windows cannot run without, the kernel's own processes and the desktop shell. Anything else it can open it will end, services and virtual machines included, and it runs as administrator. Read the name before the second press.

### Optional host RAM

**RAM** is checked by default and adds a host memory record to the dashboard, the expanded OSD and the compact OSD. Physical memory usage is the foreground reading; virtual commit is drawn behind it in a second accent, so you can see both without one competing with the other.

Virtual commit is measured against the system commit limit, which is larger than installed physical memory, so the commit curve normally sits below the physical one. Turning the record off clears its history immediately.

The reading comes from a single `GlobalMemoryStatusEx` call on the existing display tick. It adds no dependency, is never read on the 200 ms protection path, and is not written to the log.

### Releasing host memory

![Double-clicking the RAM card: the card fills with falling blocks while the work runs, then reports the memory released](docs/images/osd-ram-reclaim.gif)

Double-clicking the RAM card on a locked compact dashboard asks Windows to trim working sets and release the standby list, then reports how much host memory came back. The card animates while the work runs on its own thread -- the animation is not a progress bar, because how long a trim takes is set by the processes being trimmed, and it is there to show that the message loop is not blocked.

Nothing pops up and nothing takes focus, so it is safe to use with a game in front. If the machine moved less than the noise floor, the card says so rather than claiming a gain. The action requires the dashboard to be locked: unlocked is arrange mode, and a drag and an action must not compete for the same gesture.

This is a user-initiated action on other processes, so each run is written to the log.

### Optional network throughput

**NET** is checked by default and adds a network record. One card carries both directions as two curves with a translucent fill: receive above, transmit below.

The interface is the one the default route uses, re-checked every three seconds, so a VPN coming up or a cable being unplugged follows the traffic rather than a name chosen at startup. The number is the rate over the last second, for the whole interface and not for one program. Counters come from `GetIfEntry2` on the existing display tick, and a reading is refused rather than guessed whenever it cannot be trusted: a counter that went backwards, a gap longer than five seconds, an interface that changed underneath, or a rate above what the link can carry.

Both directions are shown in **MB/s** at every magnitude. A unit that changes with the value is unreadable at this size -- the eye reads the number, not the suffix, and 800 KB/s beside 12 MB/s looks larger than it is.

### A verdict on the network path

![Double-clicking the NET card: the card fills with falling blocks while the measurement runs, then reports what it found](docs/images/osd-net-verdict.gif)

Double-clicking the NET card measures the foreground program's TCP connections and reports a verdict: a latency in milliseconds, a colour, and a three-bar mark.

The recording above is a real run against a game, and it ends in `--` -- connections were watched, but none of them carried enough traffic during the window to measure. That is the honest outcome for a game that plays over UDP, and it is shown here rather than a flattering one, because the gesture is worth knowing about and the result is not guaranteed to be useful.

Every figure comes from counters the Windows TCP stack already keeps for those connections -- round-trip time, its variance, retransmissions, duplicate acknowledgements, timeouts. Nothing is sent, opened or resolved in order to time it, and the connections measured are only those belonging to the program in front of you.

**What it does not claim.** The action also discards the cached path state and re-resolves the next hop. That was measured against a control and found to be below the noise, so it is offered as an attempt and never reported as an improvement. The verdict is the part that is promised: when nothing improves, you still learn something true about your connection.

Two limits worth knowing before you read a verdict:

- **TCP only.** Windows keeps no per-connection statistics for UDP, and many games use UDP for gameplay. Such a game will report `no TCP` rather than a verdict.
- **IPv4 only** in this release.

When there is no verdict the card says which reason: `no TCP` when the program holds no established IPv4 TCP connection, `no app` when there is nothing in the foreground to ask about, `denied` when the statistics were refused, `--` when connections were watched but none carried enough traffic to measure.

The verdict is the worst of the connections measured, never the average -- a game with one healthy connection and one that is timing out is not half fine. That rule is right for a game, which holds a few connections all to its server, and pessimistic for a browser holding a crowd of unrelated ones.

## Frame rate

**FPS** is checked by default and adds an FPS history lane to the dashboard and a card to the OSD. It follows the foreground program and is read from Windows' own event tracing -- nothing is injected to measure it, and it works with or without the overlay. The FPS collector is outside the independent 200 ms protection loop.

**What is counted depends on how the frames reach the screen**, and GTG now tells the two apart:

- **Composed** -- Windows' compositor (DWM) puts the game's frame on screen. GTG counts the frames that actually reached the display, so a game rendering 240 frames a second on a 120 Hz monitor reads 120.
- **Independent flip** -- the frames bypass the compositor and go straight to the screen, which is what most fullscreen and borderless games do when nothing is laid over them. Windows reports no per-frame display confirmation for this path, so GTG counts the frames the game presented, in the graphics kernel.

A game can move between the two while it runs -- an overlay or a notification laid over it makes Windows compose it -- and the reading follows. Earlier versions counted only the composed path and, for a game on independent flip, could show a fraction of its real rate or nothing at all; 1.0 fixes both.

For Vulkan and OpenGL, which produce no composition token, the reading is the presented rate, as it has been since 0.13.

The card names what produced the number when that can be established: `D9`, `D11`, `D12`, `VK` or `GL`, and the resolution the program actually presented. If either cannot be identified it is left out -- nothing is guessed. The resolution is the swapchain the program put up, which for a game upscaling with DLSS or FSR is its full output size.

32-bit programs are read too (the in-game overlay still takes 64-bit games only). When a program has two windows drawing at about the same rate, GTG reads the one in front.

It shows `-` during warm-up, across focus changes, and whenever the foreground program is presenting nothing -- an idle program has no frame rate. Dark curve sections are visual continuity, **not measured FPS**.

## Hosts

**Hosts** lets the GTGs on one local network show each other. Every machine you pair with appears in a ninth record, **Hosts**, which you can place like the others: in the compact OSD as a cell with up to four hosts, each with bars for temperature, VRAM, GPU and CPU, and `4/6` when more are paired; in the expanded OSD as a lane of its own; in Tiny as the `H` bar. Hosts in alert come first.

Hosts is off by default. Open **Hosts...** in the main window or the tray menu, check **Hosts**, and pair two machines:

1. On one, choose **Create code**. It shows a code beginning `GTG-` and the same code as a QR code. A code works once, for ten minutes.
2. On the other, paste it under **Paste a code from another GTG** and choose **Join**.

<img src="docs/images/hosts.png" alt="The Hosts dialog after Update all: two paired hosts online at 1.2.5 and marked Updated, this machine's update source and the update buttons, and below them a pairing code with its QR code" width="495">

*Host names, addresses and the pairing code in this screenshot are examples.*

The code carries the first machine's address, port and a one-time secret; from it the two agree on a key for that pair (ECDH P-256), kept under DPAPI. Small typing slips -- case, spaces, dashes, `O` for `0` -- are forgiven, and a checksum catches a wrong character. Up to 16 hosts can be paired. Pairs are one to one: if A pairs with B and with C, B and C see each other only once they pair too.

**What crosses the network.** Once a second, each machine sends each paired host a UDP datagram with what its own dashboard shows -- each record's reading and bar, the protection state, its name and version -- sealed with AES-256-GCM and checked before anything in it is read. Nothing a host receives can change a setting, a power limit or the protection state, and nothing passes through a server. Only the machine that created a code listens on a fixed port, **29480** by default (1024--65535 in the dialog), so it is the one that may see a Windows Firewall prompt. A host that exits, signs out or goes to sleep says so and is shown as offline; ten seconds of silence shows it as lost, which is an alert.

### Host View

The Hosts record has room for four hosts. Double-click it -- the cell on a locked compact OSD, the lane or the card -- and the same window shows one page per paired host, all of them:

- **Link** -- online, late, lost or offline, for how long, its address, and when it was last heard.
- **Health** -- what that host concluded about itself: protection armed, held at safe power, a sustained load, near its trigger temperature, monitoring only. GTG shows the reasons as they were sent and does not judge again from the numbers.
- **Version** -- against this machine's, and whether its source has a newer one.
- **Readings** -- a bar for each record on your OSD.

The pager at the top steps through the hosts, and the chips under it jump to one; their colour is that host's health. For a host that is lost or offline the page keeps the last readings it sent, in grey, with the time they arrived. `‹` goes back to where you were.

### Updating paired hosts

The Hosts dialog shows each host's version and what its updater is doing, and can ask a host to update to the release this machine's source names:

- **Update** asks one host; **Force update** also reinstalls the same version or goes back to an older one (never below 1.2.0).
- **Update all** asks one host at a time, waits until it is back with the new version, and stops at the first that is not.

The host installs from its own source, after its own checks, exactly as if its own user had agreed. It takes requests only while **Let other hosts ask this machine to update** is checked there -- checked by default; uncheck it on a machine that should only ever be updated by hand. An ordinary request is acted on at most once in 30 minutes; a forced one is not held off. A request names a release and nothing else: the code always comes from the host's own source.

### Hosts log

**Write Hosts Log** in the tray menu (off by default) writes `GpuThermalGuard-hosts.log` beside the diagnostic log: one JSON line every five seconds with this machine's Hosts status and every paired host's readings, for another program on the same machine to read. It is kept to 1 MiB plus one older file, and contains no address, port, key or pairing code.

## AI agents (MCP)

`gtg-mcp.exe`, beside GTG, is a server for the [Model Context Protocol](https://modelcontextprotocol.io). An agent's client starts it and talks to it over standard input and output; it runs with ordinary rights and opens no network port. It passes the agent's requests to the running GTG, and GTG decides.

One use for it is finding the right power limit for a job: the agent tries a limit, runs the job, measures the energy it took and the clocks it held, and compares.

### What you allow

Nothing is open until you open it. Right-click the tray icon, choose **Agent Access...**, and tick what agents may do:

| Tick | It allows | What to know |
| --- | --- | --- |
| **Read** | protection state and readings, the apps behind the load, paired hosts, events | the answers carry program names and your hosts' names |
| **Tune power** | trying a working limit for 1 to 60 minutes, and saving one, inside the range you set | a trial ends by itself at the saved limit; a saved limit stays, as with **Save & Apply** |
| **Change protection** | Safe Power, trigger temperature, Auto Restore | it can weaken protection, for example with a higher trigger temperature |
| **Release a hold** | **Restore** after an overheating trip, once the card has cooled | never after a driver reset: only you can end that hold |

- **Whatever you tick, any program running as you can then do**, not only the agent. GTG checks which user is asking; it cannot tell an agent from another program.
- **An agent cannot tick a box**, and it cannot set anything the window would refuse.
- **Protection keeps running and comes first.** If the card overheats during a trial, the trial ends and the card goes to Safe Power.
- **Every change and every refusal is written to the diagnostic log.**
- With nothing ticked, GTG opens no channel at all. Unticking a box closes it at once and ends a running trial.

### Setting it up

```powershell
.\gtg-mcp.exe --setup
```

prints the instructions with the paths of your machine. The same text is in `gtg-mcp-README.md`, which GTG writes beside itself, and behind **Copy setup guide** in **Agent Access...**. Give it to your agent, or add the server to your client yourself: the command is the full path of `gtg-mcp.exe`, with no arguments. GTG does not change any client's configuration.

| Tool | What it does |
| --- | --- |
| `gtg_status` | protection state, readings, settings, what you allow, a trial that is running |
| `gtg_top_apps`, `gtg_hosts`, `gtg_events` | the apps behind the load; paired hosts and their readings; trips, changes and driver events |
| `gtg_measure` | watches the card for a while: energy, average and peak power, clocks, what held them down. It reads the card itself, changes nothing, and does not need GTG |
| `gtg_try`, `gtg_apply` | a working limit for a while; settings that stay |
| `gtg_revert`, `gtg_restore` | ends the trial or undoes agents' changes; releases a hold |

A program without MCP can use the same tools from a command line: `gtg-mcp.exe --list`, `gtg-mcp.exe --json gtg_status`.

The agent interface is new. Start with **Read**, and tick more when a job needs it.

## Themes

The **Theme** list offers **Auto** (follows the Windows app mode, and switches with it while GTG runs), **Dark** and **Light**. Light is the classic Windows look. High-contrast mode always gets the system's own colours, and a Windows build that cannot draw the dark controls falls back to light rather than half-dark. The dark theme is drawn with [darkmodelib](https://github.com/ozone10/darkmodelib), compiled into the EXE.

## How it started

This project started with an RTX PRO 6000 Blackwell Workstation Edition used for sustained AI inference. Under long-running workloads, Windows would occasionally report a TDR or lose the GPU. The recurring incident pattern was difficult to ignore:

- the GPU fan suddenly went to 100%;
- telemetry around the incident commonly showed approximately 88–93 °C;
- the driver/GPU did not always recover cleanly after the reset;
- unattended inference jobs were therefore unsafe to leave running.

Reducing the board power limit from 600 W to 350 W made the machine substantially more usable, but a permanent static cap was a blunt workaround. What I wanted was a small guard that could watch temperature continuously, react before the firmware/driver protection path became unreliable, preserve evidence of the incident, and keep the safer limit latched until recovery was explicitly allowed.

The usual gaming-oriented tuning and fan-control applications did not support this workstation board or did not provide the required temperature-to-power-limit safety policy. NVIDIA App exposed useful telemetry, but not the control needed for this workflow. NVML did expose a supported power-limit path, so GpuThermalGuard was built around that narrow, verifiable mechanism.

## The VBIOS and RMA context

This project does not claim that every black screen or TDR has the same cause. However, the RTX PRO 6000 Blackwell investigation uncovered relevant reports around early VBIOS versions:

- In one [RTX PRO 6000 black-screen report](https://forums.developer.nvidia.com/t/nvidia-rtx-6000-pro-blackwell-workstation-screens-keep-going-black/351107), the affected card was replaced and returned with a newer VBIOS; the reporter stated that the problem was resolved.
- NVIDIA forum guidance for the [RTX PRO 6000 VBIOS update path](https://forums.developer.nvidia.com/t/rtx-pro-6k-bwe-vbios-how-to-obtain/366329) explains that channel partners may have SKU-specific VBIOS customization and that the correct field updater or RMA must be obtained through the reseller/distributor chain.
- A later [firmware-channel discussion](https://forums.developer.nvidia.com/t/rtx-pro-6000-blackwell-workstation-edition-vbios-too-old-for-mig-98-02-52-00-02-how-to-obtain-update/374970) reiterates that subsystem IDs alone do not identify the support channel and recommends serial-number verification with the reseller or distributor.

Do not cross-flash a ROM downloaded for a different board or channel SKU. GpuThermalGuard is intended to reduce risk while an official firmware/support resolution is pursued; it is not a substitute for that resolution.

## Design principles

- **Native and small** — C++20, Win32, WTL, GDI/GDI+; no browser runtime and no GPU rendering backend in the main application.
- **Independent protection loop** — a dedicated high-priority worker targets a 200 ms cadence; UI repaint, the OSD, FPS and the overlay do not schedule protection. Driver calls can still stall, so this is not a hard real-time guarantee.
- **Fail-safe state model** — a hard temperature crossing is never hidden by debounce or smoothing.
- **Verified writes** — a power-limit change is not reported as successful until it is read back.
- **Safe latch** — after a trip, safe power remains active until stable cooling permits manual or explicitly enabled automatic restore.
- **Immediately rearmed** — automatic restore never relaxes monitoring; a renewed over-temperature condition can trip again immediately.
- **Incident evidence** — rolling telemetry, logs, trip count and a trip marker on the temperature history, wall time, and automatic/manual PNG snapshots.
- **Opt-in injection** — the desktop OSD and FPS use no injection or hook. Only the overlay writes into a game, only into the game in front, and only when you press the hotkey.
- **Standalone deployment** — static MSVC runtime; no installer, no runtime to install. `GpuThermalGuard.exe` needs only Windows system DLLs and the NVIDIA driver's `nvml.dll`; `gtg_overlay.dll` and `gtg-mcp.exe` need only Windows system DLLs.
- **Little on the network** — a daily HTTPS check of this repository's releases, which you can turn off; only with Hosts on, UDP to the machines you paired; and only if you offer updates to other GTGs, a listener for the addresses you list. No telemetry, no account, no server of ours.

## What it monitors

- GPU model, VBIOS version, temperature, and firmware thermal thresholds
- board power draw and current/default power limits
- VRAM usage percentage and GiB
- GPU utilization
- CPU utilization
- optional host RAM usage, with virtual commit shown behind it
- optional network throughput on the default-route interface, both directions in one card
- optional foreground-game FPS: displayed frames when composed, presented frames on independent flip, Vulkan and OpenGL
- play time on the FPS card
- one hour of retained telemetry with a draggable five-minute dashboard view
- a compact, non-activating 30-second always-on-top OSD, and the same dashboard inside Direct3D 11/12 games
- the program behind a high GPU, VRAM, CPU or RAM load
- paired GTGs on the local network (Hosts)
- errors and resets that the GPU driver reports to Windows

### Without an NVIDIA GPU

There is nothing to protect then, and the status line says so. GPU and VRAM usage come from Windows, for the graphics adapter with the most memory of its own, and temperature where its driver reports one. Power is not shown, because Windows gives no figure in watts. Integrated graphics use system memory, and VRAM then counts all of what they use, as **GPU memory** in Task Manager does. Details and the top-app names work for the same adapter.

A record with nothing behind it is left out of the OSD; your arrangement keeps its place. A virtual machine with only Microsoft's basic display adapter shows no GPU records.

## Protection behavior

1. Read NVML telemetry every 200 ms.
2. Trip immediately at the configured temperature, or after the confirmed predictive-rise rule indicates an imminent crossing.
3. Apply the configured safe power limit and read it back.
4. Latch the protected state, persist the trip count, record the event, mark it on the temperature history, and capture a dashboard snapshot.
5. Continue enforcing safe power while cooling.
6. After the stable-cooling window, offer manual restore or perform it only when **Auto Restore** was explicitly enabled.
7. Verify normal power after restore and immediately rearm the protection loop.

The lifetime trip total persists across restarts, manual/automatic restore, and **Save & Apply**. Use **Reset** beside **Run trips** to begin a new test session without interrupting protection or changing the lifetime total.

**Working Limit (W)** is the operating power ceiling. **Save & Apply** requests that limit through the protection worker only when its safety checks permit it; a latched or hot GPU is not forced back to working power. Unapplied edits turn the button orange; inspect the displayed current limit and status for the verified result.

Starting GTG never raises a power limit. A restart or a driver reset can put the card back to its own default, though, so once protection is armed after a start, or after telemetry comes back, GTG compares the card with your saved **Working Limit** and lowers it to that limit if it is above. Before 1.3.17 the card stayed at its default until you applied the setting.

### After a driver reset

Temperature is not the only warning. When the GPU driver is reset (a TDR), Windows often keeps running for a while before it becomes unstable. In the four resets recorded on the workstation GTG started with, at least three minutes passed before the restart or the crash: time to save your work, if something tells you.

GTG listens to the Windows System log for what the GPU driver reports. It waits for the log's own signal and does not poll.

| What Windows logged | What GTG does |
| --- | --- |
| the driver was reset | shows an alert, sets Safe Power, and holds it until you restore normal power |
| the driver reported an error, without a reset | shows an alert; the power limit does not change |

The alert is a window, not a notification. It stays on top, takes no focus, sounds once and stays until you choose **Got it**. For a reset it says three things: save and back up your work, stop GPU jobs, restart Windows. Choose **Restart** and not **Shut down**, because with Fast Startup a shutdown keeps the driver as it was. After the restart the record comes back with what to check first, and a button that opens Event Viewer at those events. **Last Driver Event...** in the tray menu shows it again.

The hold is remembered across the restart, so GTG sets Safe Power first when it starts. **Auto Restore** does not end it. Once the card has cooled, **Restore Normal Power...** in the tray menu does.

What it does not do:

- **It cannot prevent the reset it reports.** After a reset the driver may not answer; the alert then says that Safe Power is not confirmed, and GTG keeps trying.
- **It needs a Safe Power below your Working Limit.** Without one, a reset only alerts.
- **It does not check which GPU was reset.** GTG counts Windows' general record of a display driver reset (`Display` event 4101) whichever driver it is about, so on a machine that also has AMD or Intel graphics, their reset holds the NVIDIA card at Safe Power as well. With two NVIDIA cards, a reset of either holds the one GTG protects. Restoring by hand ends it.
- **The alert has no off switch yet.** Reports less than a minute apart count as one alert, but on a machine whose driver logs errors often you will see it often.
- It alerts only, and lowers nothing, while the GTG Service controls the power limit. A game in exclusive fullscreen covers the window; the sound still plays.

### First run: monitoring only, until you choose otherwise

The initial power settings are read from the card instead of being constants. A 350 W default is unwritable on a 320 W board and is a 42% cut on a 600 W one, so on first run:

- **Working Limit** is the limit already in force. Deriving it from the card's default would *raise* the limit of anyone who had deliberately lowered it, without being asked.
- **Safe Power** is the lower of the card's default limit and its current one.
- **Trigger Temp** is one degree below the GPU's own slowdown threshold, as the driver reports it.

On a card nobody has touched, working and safe come out equal -- and equal limits mean there is nothing to drop to, so GpuThermalGuard **monitors and does not protect**. That is deliberate: the alternative is a tool that silently starts cutting power on a machine whose owner never chose a safe limit. A message on first run says so, and the status line reads *Monitoring at 200 ms; set a Safe Power to enable protection* until you set a safe power below your working limit and apply it.

Both values are clamped into the range the card itself reports, so a limit the hardware would reject cannot be entered.

Restore failures retain the latch and attempt a verified safe-power fallback. Automatic recovery is bounded to three attempts per latch, at least five seconds apart and still subject to fresh cooling checks; permanent errors stop retries early. The log records write/readback evidence. Manual restore remains available.

The OSD displays an **ALERT** while safe power is latched, including while waiting for restore. Delayed presentation samples are visually marked rather than silently presented as fresh measurements. Missing protection telemetry is handled separately by the protection core.

## Updates

GTG looks for new releases of this repository on GitHub two minutes after it starts and then once a day, or within the hour after a check that failed. A check is one HTTPS request for the latest release's `gtg-update.json`, sent with `GpuThermalGuard/<version>` as its user agent; nothing about the machine is sent. When a newer release is out, the tray shows a notice once and keeps a small violet dot on its icon until you update.

Nothing is installed until you choose **Update to <version>...** in the tray menu. Then GTG:

1. downloads the release's files and checks each against the SHA-256 listed in that release's `gtg-update.json`, keeping them in `_gtg_update` beside the EXE, a folder only administrators can write to;
2. waits for a moment that costs no protection -- protection armed, the GPU at least 15 °C below the trigger temperature, and no game carrying the overlay; without an NVIDIA GPU, only the overlay condition applies;
3. hands over to a short PowerShell script compiled into the EXE and exits; the script replaces the files and starts the new version, so protection pauses for a few seconds;
4. puts the previous version back if the new one does not come up.

An install from the no-overlay package stays without `gtg_overlay.dll`. `gtg-mcp.exe` is updated with GTG in both; an agent's client that has it open keeps the old one until it reconnects. **Check for Updates**, **Reinstall <version> from Source...** and **Cancel Update** are in the tray menu too.

**What an update trusts.** From 1.2.6, releases are signed with the project's own certificate, [`tools/update/public-release-signer.cer`](tools/update/public-release-signer.cer). Its SHA-256 is built into GTG: without a signer pin of your own, an update from GitHub is installed only if each file carries a valid signature by that certificate. Each file must also match the SHA-256 in the release's own manifest, downloaded over HTTPS from GitHub, with the certificate and its revocation checked by Windows and redirects followed only to GitHub's own hosts. The certificate is self-signed, not issued by a certificate authority, so Windows shows an unknown publisher: the signature is for GTG's updater to check, not an identity Windows vouches for. The build-provenance attestation covers these files as it covers the ZIPs.

**Update Settings...** in the tray menu changes, for the whole machine:

- **Update source.** Empty means GitHub. A UNC path such as `\\server\share\GTG` makes a share on your network the source instead; `tools/update/publish-update.ps1` publishes a build to one. GTG runs elevated and does not see mapped drive letters, so a share must be given as a UNC path. The address of another GTG, `http://192.168.0.x`, makes that GTG the source: a private IPv4 address, TCP port 29481 unless you add another.
- **Offer this build.** Lets the GTGs at the private addresses or ranges you list download the version this machine runs, for a machine that should reach neither the internet nor a share. Off by default; an empty list serves nobody. GTG does not change the firewall. A build you made yourself is not signed, and other GTGs refuse it.
- **Check automatically.** Unchecked, GTG checks only when you choose **Check for Updates**.
- **Signer pin.** The SHA-256 of a code-signing certificate. With a pin, only files signed by that certificate are installed, from any source; for GitHub it takes the place of the project's own certificate. It is meant for a share whose builds you sign yourself. With another GTG as the source a pin always applies, the project's own certificate when you set none, and an older version is never installed.

GTG does not update while the GTG Service is installed (an update does not replace the service yet), while Smart App Control is on (it would block the new version and the way back), or when it runs from a network folder. Paired hosts can be updated from the Hosts dialog ([Updating paired hosts](#updating-paired-hosts)).

## Language and settings

English is the first-run default. Traditional Chinese can be selected from the **Language** list. The choice is embedded in the EXE and persisted for the current user at:

```text
HKCU\SOFTWARE\GpuThermalGuard\UiLanguage
```

The theme, OSD placement, overlay and hotkey choices are stored beside it under `HKCU\SOFTWARE\GpuThermalGuard`. Protection settings and persistent protection state are stored under:

```text
HKLM\SOFTWARE\GpuThermalGuard
```

Update settings are machine-wide, under `HKLM\SOFTWARE\GpuThermalGuard\Update`, so only an administrator can change where GTG updates from. What agents may do is kept the same way, under `HKLM\SOFTWARE\GpuThermalGuard\Agent`.

The application requests administrator privileges because changing an NVIDIA power limit and writing machine-wide protection settings require elevation. The version is shown in the main window's title bar.

## Running

The default mode is the tray application:

```powershell
.\GpuThermalGuard.exe
.\GpuThermalGuard.exe --tray
```

Default/Tray launch uses an NVML-free supervisor and a monitored child, both from the same EXE. Unexpected child failure triggers bounded-backoff restart and conservative recovery checks; intentional Exit stops the application. This reduces outages but cannot guarantee uninterrupted protection during driver failure. No separate supervisor service or installer is required. While a game carries the overlay, a third process -- the overlay helper -- runs beside them and ends with the game. `gtg-mcp.exe` is started and ended by an agent's client, not by GTG.

The same executable also contains an SCM service entry point:

```text
GpuThermalGuard.exe --service
```

`--service` is intended to be launched by Windows Service Control Manager, not directly from an interactive console. No installer is shipped; tray mode is the recommended way to run it.

## Build from source

Requirements:

- Windows 10/11 x64
- Visual Studio 2022 with Desktop development with C++
- CMake 3.24+
- Ninja (included with Visual Studio CMake tools)
- [vcpkg](https://github.com/microsoft/vcpkg), with `VCPKG_ROOT` set (the overlay's Dear ImGui comes from `vcpkg.json`)
- an NVIDIA driver that provides NVML at runtime

```powershell
git clone --recurse-submodules https://github.com/allenk/GpuThermalGuard.git
```

From a Visual Studio 2022 Developer PowerShell:

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release --output-on-failure
```

Outputs:

```text
out\build\windows-x64-release\GpuThermalGuard.exe
out\build\windows-x64-release\gtg_overlay.dll
out\build\windows-x64-release\gtg-mcp.exe
out\build\windows-x64-release\GpuThermalGuardProbe.exe
```

`-DGTG_FEATURE_OVERLAY=OFF` builds without the overlay and needs neither vcpkg nor Splice. `-DGTG_FEATURE_UPDATE=OFF` builds without the updater, and `-DGTG_FEATURE_MCP=OFF` without the agent interface, which the presets turn on. `GTG_FEATURE_CKP` is off: it shows the jobs of a private program that is not released. `GpuThermalGuardProbe.exe` is a development tool, built from source only and not in the downloads; it is read-only and never calls an NVML setter.

## Logs and snapshots

When the executable directory is not writable, files are stored in standard per-user/per-machine locations:

```text
%LOCALAPPDATA%\GpuThermalGuard\logs
%LOCALAPPDATA%\GpuThermalGuard\snapshots
%PROGRAMDATA%\GpuThermalGuard\logs     (service)
```

Snapshots can be created from the main window or tray menu and are also captured after a thermal trigger. Hidden-window capture renders the dashboard client area without forcing the window to the foreground.

## Beyond the desktop: a private System Monitor experiment

Long-running inference jobs are not always watched from the workstation itself. A separate, private **System Monitor** explores a remote browser dashboard: GPU/CPU activity, physical memory and commit usage, disk capacity, and GTG protection events in one view.

GTG stays local and standalone. The companion collector reads GTG logs as one information source, collects additional host metrics, and sends updates to an access-controlled web application. Remote connectivity is not part of GTG's thermal decision loop. Log timestamps and stale-data indicators distinguish historical evidence from live state.

<img src="docs/images/remote-system-monitor.png" alt="Private System Monitor overview with GTG protection events and resource charts" width="760">

Metric cards open a detail view with selectable time ranges and chart scaling. The VRAM example also shows a private, fixed-action WSL workflow for stopping or launching an inference model; those actions belong to the companion, not to GTG's protection controller. The screenshot includes historical failures as well as a later successful action.

<details>
<summary>View the private VRAM detail and inference-workflow example</summary>

<img src="docs/images/remote-vram-detail.png" alt="Private VRAM detail with model selection, bounded WSL actions, and action history" width="760">

</details>

**Preview only:** System Monitor, its collector, backend, credentials, and remote controls are not open source or included in this repository or GTG releases. These screenshots illustrate a possible integration, not an available GTG feature or a hosted service offered to users. GTG requires no cloud account or network connection for local protection.

## Current limitations

- Windows only. Protection needs an NVIDIA GPU and the NVML its driver provides; without them, GTG monitors only.
- The current release protects one selected/default GPU; multi-GPU policy is not complete.
- No installer or service-management UI yet.
- No guarantee against every TDR, driver reset, sudden sensor failure, or hardware fault.
- The in-game overlay supports native 64-bit Direct3D 11 and 12 games only; not Vulkan, OpenGL, Direct3D 9, 32-bit games or HDR. Games with anti-cheat may refuse it.
- Hosts works on one local network, over IPv4.
- The response to a driver reset has been tested with recorded events. GTG has not yet been running through a real reset with it. What it cannot tell apart, and the missing off switch, are under [After a driver reset](#after-a-driver-reset).
- The agent interface is new. Its power changes have been tested against a stand-in for the card, and reading on a real one; no agent has yet changed the power of a real card with it.
- GPU readings without an NVIDIA GPU have been checked on integrated Intel graphics, not yet on a discrete AMD or Intel card.
- Updates are refused while the GTG Service is installed or Smart App Control is on.
- Releases are signed with the project's own certificate, not one a certificate authority issued, so Windows shows an unknown publisher.
- Hardware-specific safe power and temperature values must be chosen responsibly.

## Release integrity

Published releases are tag-driven. The release workflow validates version consistency, builds and tests on GitHub Actions, produces `SHA256SUMS.txt`, and publishes a build-provenance attestation for both packages and for the updater's files. The programs and the overlay DLL are signed with the project's own certificate and checked before packaging, and no release is published without it; 1.2.5 and earlier are not signed. Release notes are taken from [CHANGELOG.md](CHANGELOG.md).

After downloading a release archive, verify that its exact bytes were produced by this repository's GitHub Actions workflow:

```powershell
gh attestation verify .\GpuThermalGuard-<version>-windows-x64.zip -R allenk/GpuThermalGuard
```

This provenance check does not replace malware scanning, and the project's certificate is not a publisher identity Windows vouches for. Windows SmartScreen may still warn about a new download, and some antivirus products flag any program that loads a DLL into another process; the overlay does exactly that, by design and only on your hotkey.

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md) for development guidelines. Please report security-sensitive issues privately as described in [SECURITY.md](SECURITY.md).

## Author

**AllenK (kwyshell)** — [GitHub](https://github.com/allenk) · [Medium](https://medium.com/@allenkuo)

## License

GpuThermalGuard is released under the [MIT License](LICENSE). Third-party components keep their own terms: WTL (Microsoft Public License), the NVIDIA NVML header (NVIDIA's notice), darkmodelib (Mozilla Public License 2.0, with some code under MIT), Dear ImGui (MIT), Splice (MIT) and the QR Code generator library (MIT). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
