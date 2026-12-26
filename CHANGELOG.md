# Changelog

All notable changes to this project will be documented in this file.

## [Unreleased]

## [1.3.17] - 2026-12-27

GpuThermalGuard 1.3.17: it warns when the GPU driver is reset and lowers the card's power, AI agents can use it as far as you allow, and GPU readings no longer need an NVIDIA card.

### Added

- **An alert when the GPU driver is reset, and Safe Power after it.** GTG listens to the Windows System log. When the driver was reset (a TDR), it shows an alert that stays on top until you dismiss it, sets Safe Power and holds it, across a restart too, until you choose **Restore Normal Power...** in the tray menu; Auto Restore does not end it. A driver error without a reset only alerts. The alert says what to do now -- save, stop GPU jobs, restart Windows -- and after the restart what to check first, with a button that opens Event Viewer at those events. **Last Driver Event...** in the tray menu shows it again. Without a Safe Power below the Working Limit, a reset only alerts.
- **AI agents can use GTG, over MCP.** `gtg-mcp.exe`, beside GTG, is a Model Context Protocol server that an agent's client starts over standard input and output, with ordinary rights and no network port. **Agent Access...** in the tray menu has four boxes, all unticked at first: read; tune power, inside a range you set; change protection; release a hold after an overheating trip. An agent can try a working limit for 1 to 60 minutes, which ends by itself, or save one, and measure the energy and clocks of a job. It cannot tick a box, cannot end the hold after a driver reset, and an overheating card ends its trial. What you tick, any program running as you can do. `gtg-mcp.exe --setup` prints how to add it to a client, and `--json` runs the same tools from a command line.
- **End a process from Details.** Click a row to select the process behind it and press **End** twice. GTG asks the program to close and waits five seconds; one that answers but stays open is left alone until you choose **Force**, and one that is not responding or has no window is ended by force. GTG refuses to end itself, critical and kernel processes, and the desktop shell.
- **Host View.** Double-click the Hosts record for one page per paired host, all of them and not only four: its link and when it was last heard, its own verdict with the reasons, its version against this machine's, and a bar for each record. A host that is lost or offline keeps its last readings, in grey.
- **GPU, VRAM and temperature without an NVIDIA GPU**, read from Windows for the adapter with the most memory of its own; temperature only where its driver reports one, and no power. Integrated graphics count all the memory they use, as Task Manager's GPU memory does. Details and the top-app names work for that adapter. There is still no protection without an NVIDIA GPU.
- **OSD background**: how solid the panel behind the OSD is, in nine steps from 100 % to 0 %. 85 % is the default and looks as before. Text, curves and alerts keep their full strength.
- **Update from another GTG.** The update source can be the address of a GTG on your network, `http://192.168.0.x`. That GTG offers the version it runs, to the private addresses you list and nobody else, and only once you turn it on. A signer pin always applies, and an older version is never installed this way.

### Changed

- **At start, GTG lowers a card that is above your Working Limit to that limit.** A restart or a driver reset puts a card back to its own default, and GTG used to leave it there until you applied the setting. It checks once protection is armed, after a start and after telemetry comes back; it only ever lowers, and does nothing while it only monitors.
- **A low frame rate no longer raises a warning**, in Tiny or for paired hosts.
- **A record with nothing behind it is left out of the OSD.** Without an NVIDIA GPU, Temperature, Power, GPU and VRAM used to stand empty. Your arrangement is kept.
- **`gtg-mcp.exe` is in both packages and among the updater's files.** GTG and it are always of one version, and an answer says so when they differ.

### Fixed

- **An app's RAM left out the files it had mapped.** A model server that mapped its weights showed almost nothing, and at 100 % RAM the OSD named another process. An app now counts what its processes hold for themselves plus the files mapped by the one that maps the most.
- **Without an NVIDIA GPU, the CPU record drew a curve and no number.**
- **NET jumped between nothing and the speed of the link** when traffic came in bursts. The number is now the rate over the last second.
- **FPS stayed `-` for 32-bit programs**, and for a program with two windows drawing at about the same rate, where GTG now reads the one in front.
- **A read of the update source that never came back stopped all updates** until GTG was restarted, and **Update all** waited forever for a host in that state. Both now have time limits and say where they stopped.
- **A press of Restore could do nothing** when it fell in the same millisecond as a temperature reading: the cooling time started over.

### Notes

- 1.3.0 updates to 1.3.17 as to any release, and gets `gtg-mcp.exe` with it. Versions 1.3.1 to 1.3.16 were not released here; their changes are part of this one.
- **On a machine with other graphics too, a reset of theirs may lower your NVIDIA card.** GTG counts Windows' general record of a display driver reset whichever driver it is about. Restoring normal power by hand ends the hold. The driver alert has no off switch yet.
- The response to a driver reset has been tested with recorded events, not yet in a real reset.
- An agent's power changes have been tested against a stand-in for the card. On a real one, agents have only read so far.
- GPU readings without an NVIDIA GPU have been checked on integrated Intel graphics, not yet on a discrete AMD or Intel card.

## [1.3.0] - 2026-11-16

GpuThermalGuard 1.3: the Direct3D 12 overlay attaches again after a Windows update changed the runtime, and a double-click shows which apps are behind a record.

### Fixed

- **The overlay refused every Direct3D 12 game once Windows shipped `D3D12Core.dll` 10.0.26100.9818.** In that runtime, `ID3D12CommandQueue::Signal` begins with a three-byte instruction, and the overlay patches an entry only when the five bytes it writes fall inside the first instruction, so it refused. Direct3D 11 was not affected. `Signal` is now hooked by replacing its pointer in the command queue's vtable instead of patching its code. The store is a compare-and-swap: it happens only while the slot still holds the `Signal` the helper worked out from the game's runtime, and if another program has already replaced it, the game is refused rather than chained. Games that bring their own Direct3D 12 runtime take the same path, against the runtime they loaded.
- **`Present` is still patched in place, under the rule the patch actually needs:** the five bytes lie inside one aligned eight-byte block, so they are written in a single store, and inside the function's first instruction. The old rule also required the entry to start an eight-byte block, which refused entries the patch can take.
- **On older Windows, a RAM alert named no app.** Windows reports a process's private working set only from the September 2023 updates of Windows 10 22H2 and Windows 11 22H2. Earlier versions accept the request but leave that figure out, and GTG read it anyway, so every app held nothing and a sustained RAM load was never put to a name, as it should have been since 1.2.5. GTG now checks what Windows filled in and, where the private working set is missing, ranks apps by their commit charge, in the RAM alert and in Details alike.

### Added

- **Details: the top ten apps behind a record.** Double-click GPU, VRAM, CPU or RAM on the expanded OSD, a lane or a card, and the same window shows a table under the same header: one row per app with its number of processes, and GPU, VRAM, CPU, RAM and NET columns, each tinted by its share of the whole. It opens sorted by the record you double-clicked; click a column heading to sort by another. Up to ten rows, only apps that use something. On the compact OSD every cell opens it too, except RAM and NET, which keep their own double-click actions. The list button left of the chevron on the expanded header opens it on GPU, or on CPU where there is no GPU column (no NVIDIA GPU, or more than one). `‹` goes back; collapsing or hiding the OSD closes it, and the in-game overlay never shows it.
- **Per-app network in Details.** The NET column, in MB/s, comes from a Kernel-Network ETW trace that GTG runs only while Details is open, and it needs Administrator rights; without them the column says so. Traffic is counted where Windows attributes it: SMB serving another machine counts as System, traffic WSL sends out through its NAT is not seen at all, traffic between Windows and WSL counts on the Windows side, and WSL's localhost relay is counted as WSL. A trace that ends on its own is started again ten seconds later.
- **Which process it is.** For each row and column, Details keeps the process that uses the most. Click the App heading to show, instead of names, where that process works -- the last folder of its working directory -- and click again for its process ID; hover a row to see `PID · path` at the bottom. Where the folder says nothing, System32 or the program's own folder, the name is shown dimmed. Double-click a row to open that folder in Explorer: local drives only, never a network path. GTG reads the working directory of 64-bit processes only, only while Details is open, and never reads a command line, which can carry keys.
- **Actions in Details.** Sorted by RAM, the top right holds **Reclaim**, the same release of host memory as a double-click on the RAM card; sorted by NET, **Latency**, the same verdict as on the NET card.

### Changed

- **[Splice](https://github.com/allenk/splice) 1.3.0** ([notes](https://github.com/allenk/splice/blob/main/CHANGELOG.md#130---2026-11-15)): a vtable slot can be named by its address and swapped only while it holds the expected function, and a set of hooks that names one place twice is refused before anything is written.
- **The overlay's startup log says more.** `GpuThermalGuard-overlay-startup.log` now names the game's executable, the Direct3D 12 runtime it runs on and the SDK version used to read it, the shape of each entry point measured, and why a session ended. A game that was closed is recorded as closed rather than as a failure.

### Notes

- 1.2.6 updates to 1.3.0 as to any release. Versions 1.2.7 to 1.2.9 were not released here; their changes are part of this one.
- Not yet tried in games: the new `Signal` hook with the Direct3D 12 debug layer on, and in games built with Control Flow Guard.

## [1.2.6] - 2026-11-08

GpuThermalGuard 1.2.6 runs on machines without an NVIDIA GPU, and its releases are signed.

### Fixed

- **Without an NVIDIA GPU, GTG kept vanishing.** Its supervisor took the missing GPU for a failure and replaced GTG every 2 to 30 seconds, so the window appeared and disappeared and nothing else worked. When there is no `nvml.dll`, the NVIDIA driver is not loaded, or it reports no GPU, GTG now stays up and monitors: CPU, RAM, NET, FPS, the OSD, Hosts and updates work, the status line says **No NVIDIA GPU: monitoring only, no protection**, and the tray icon is the armed icon in grey. Paired hosts show the machine without a fault. GTG looks for a GPU again every five seconds and protects one that appears. A GPU that GTG protected and then lost, as in a driver reset, is still a fault and is recovered as before.

### Changed

- **Releases are signed with the project's own certificate**, `tools/update/public-release-signer.cer`. It is self-signed, not issued by a certificate authority, so Windows still shows an unknown publisher and SmartScreen may still warn about a new download. What changes is the updater: without a signer pin of its own, a machine that updates from GitHub installs only files this certificate signed; its SHA-256 is built into GTG. A signer pin set in **Update Settings...** still takes precedence, for any source.

### Notes

- On a machine without an NVIDIA GPU, 1.2.5 never stayed up long enough to check for updates. Install 1.2.6 there by hand, once.
- 1.2.5 updates to 1.2.6 as to any release. From 1.2.6 on, an update from GitHub must carry the signature.

## [1.2.5] - 2026-11-06

GpuThermalGuard 1.2: it updates itself from GitHub, shows the other GTGs on your network, and names the program behind a high load.

### Added

- **Updates from GitHub.** GTG checks this repository's releases two minutes after it starts and then once a day, and offers a newer release in the tray menu; it never installs one on its own. With your consent it downloads the release's `GpuThermalGuard.exe` and `gtg_overlay.dll`, checks each against the SHA-256 in the release's `gtg-update.json`, and waits for a moment that costs no protection -- protection armed, the GPU at least 15 °C below the trigger, no game carrying the overlay. It then hands over to a PowerShell script compiled into the EXE, which replaces the files, starts the new version and puts the previous one back if the new one does not come up. A check is one HTTPS request with a `GpuThermalGuard/<version>` user agent; nothing about the machine is sent. **Update Settings...** in the tray menu turns automatic checks off, points GTG at a UNC share instead (`tools/update/publish-update.ps1` publishes to one), and pins a signing certificate. An install without `gtg_overlay.dll` stays without it. Updates are refused while the GTG Service is installed, while Smart App Control is on, and when GTG runs from a network folder.
- **A violet dot on the tray icon** while a newer release is available or on its way, with a tooltip line naming the version.
- **Hosts: paired GTGs on the local network.** Off by default, in **Hosts...** in the main window and the tray menu. Two machines pair with a one-time code, also shown as a QR code, valid for ten minutes; the pair key comes from ECDH P-256 and is kept under DPAPI. Each paired host appears in a ninth record, **Hosts**: a compact cell with up to four hosts (temperature, VRAM, GPU and CPU bars), an expanded lane, and an `H` bar in Tiny. Once a second each machine sends its paired hosts what its dashboard shows, in UDP datagrams sealed with AES-256-GCM; nothing received can change a setting, a power limit or protection, and nothing passes through a server. Only the machine that created a code listens, on port 29480 by default. Up to 16 hosts; IPv4.
- **Updating paired hosts** from the Hosts dialog: **Update**, **Force update** and **Update all**, which asks one host at a time and stops at the first that does not come back updated. A host installs from its own source, after its own checks, and takes requests only while **Let other hosts ask this machine to update** is checked there (the default). An ordinary request is acted on at most once in 30 minutes; a forced one whenever it is asked.
- **Hosts log.** **Write Hosts Log** in the tray menu (off by default) writes `GpuThermalGuard-hosts.log` beside the diagnostic log, one JSON line every five seconds, for another program on the same machine to read. It holds no address, port, key or pairing code, and is kept to 1 MiB plus one older file.
- **Top-app names.** When GPU, VRAM, CPU or RAM stays high for eight seconds (70, 70, 80 and 85 %), the program responsible is named over that record's curve, in the compact cell and the expanded lane, until ten seconds after the load falls back. The name is the program's own description or file name, shortened to at most 20 letters; processes of one program are added together, `svchost` is named after its services, WSL and virtual machines are named as such, and a process GTG cannot identify is never named. **Top app** in the main window, on by default. It reads the process list once a second on a low-priority thread that stays off the protection path.
- **Tiny.** The compact OSD folds into one small cell of bars, one per record, with initials and no numbers; a bar brightens when its record needs a look. The fold control is the mark at the middle of the OSD's bottom edge, shown on hover. The overlay shows the same form.
- **Cards.** **Cards**, beside the OSD size, draws the expanded OSD as two columns of cards, each with its full reading, the highest value in the window, the frame source on FPS and its own curve with thresholds. Lanes and cards share one window, so switching never moves the OSD.

### Changed

- **The expanded OSD no longer changes into fixed cards on its own** when the screen is short. Its rows get shorter instead, so RAM, NET and the curves stay.
- **Changing the OSD size keeps its top-right corner in place**, so an OSD docked on the right edge stays docked.
- **The Overlay checkbox stays on when another program holds the hotkey.** It used to untick itself; the overlay now works from the O and GTG keeps asking for the hotkey, and the **Overlay Hotkey** button shows a red frame with a tooltip saying what to do.
- The compact arrangement is stored in a new value, to make room for Hosts. The old one is read once and converted, and is not written again, so going back to 1.1 shows the arrangement you had before updating.
- The QR Code generator library (Project Nayuki, MIT) is included to draw the pairing code.

### Fixed

- The play time on the expanded FPS lane was drawn smaller than on the compact card; it now scales with the display.
- The overlay hotkey dialog ignored keys sent by remote-control and key-remapping tools, so no combination could be recorded through them.
- After the OSD changed shape, the overlay kept showing the old shape for up to half a second.
- Lane labels were cut short when rows got shorter; the font now steps down to fit.

### Notes

- **1.2.5 is not Authenticode-signed.** Verify downloads with `SHA256SUMS.txt` and the build-provenance attestation. Without a signer pin, the updater trusts a release as far as GitHub's HTTPS and the hashes in its `gtg-update.json` -- the same trust as downloading the ZIP by hand.
- 1.1.0 has no updater: move from it to 1.2.5 by hand, once. Versions 1.2.0 to 1.2.4 were not released here.
- Unchanged from 1.1: the overlay hides nothing from anti-cheat, so do not use it in protected or competitive online games; Vulkan, OpenGL, Direct3D 9, 32-bit games and HDR are not supported.

## [1.1.0] - 2026-10-14

GpuThermalGuard 1.1: the overlay reaches games that bring their own Direct3D 12 runtime, and attaches in one step.

### Added

- **The overlay on games that ship their own Direct3D 12 runtime.** Some games carry the Agility SDK's `D3D12Core.dll` beside the system `d3d12.dll` loader. The helper used to work out the queue's entry point from the runtime in Windows, a different binary from the one such a game runs, so the check made before anything is loaded rightly refused the address and the O flashed red. The helper now uses the runtime the game loaded: exactly one `D3D12Core.dll` in the game or it refuses, a Microsoft signature checked offline before the file is loaded, and loaded into the helper's own process only. It changes nothing the game selected and submits no GPU work. A game without its own runtime takes the same path as before.
- **The reason a failed attach was refused**, written to `GpuThermalGuard-overlay-startup.log` beside the EXE, where there used to be a bare error number.

### Changed

- **The overlay's hooks are installed as one transaction**, through [Splice](https://github.com/allenk/splice) 1.2. On Direct3D 12 the seven hooks used to go in one at a time, each enumerating and suspending the game's threads on its own; now the threads are enumerated and suspended once, and the seven are written together or not at all. In the overlay's startup log the install stage took 125, 188 and 219 ms in three attaches, against 218 ms to 2.4 s in sixteen under 1.0 -- few samples, different games, not a controlled comparison.
- Splice 1.1 → 1.2, still included as a submodule.

### Fixed

- **The history timeline in the first hour after the computer starts.** Its range began at boot but was divided as if 55 minutes had already passed, so until then the thumb of a chart following live sat part-way along the track, and a drag could move it only within a small part of it. Presses were also measured against a track that began a few pixels left of the one drawn.
- **A game reached through two paths was refused.** One file can be reached through more than one path -- a package folder and a games library, for instance -- and the overlay compared paths as text, so it refused the very Direct3D runtime the helper had read as if it came from elsewhere. Files are now compared by identity.

### Notes

- **1.1.0 is not Authenticode-signed.** Verify downloads with `SHA256SUMS.txt` and the build-provenance attestation.
- Unchanged from 1.0: the overlay hides nothing from anti-cheat, so do not use it in protected or competitive online games; Vulkan, OpenGL, Direct3D 9, 32-bit games and HDR are not supported.

## [1.0.0] - 2026-10-08

GpuThermalGuard 1.0: the dashboard inside the game, and a frame rate that knows how the frame got to the screen.

### Added

- **In-game overlay** for native 64-bit Direct3D 11 and Direct3D 12 games, visible in exclusive and borderless fullscreen. GTG draws the dashboard; `gtg_overlay.dll`, loaded into the game only when you press the overlay hotkey with that game in front, draws the picture just before the game presents. A helper process (the same EXE) checks the target and works out the Direct3D entry points in its own process before anything is loaded. Up to four games at once; a further press hides or shows the overlay. Built on [Splice](https://github.com/allenk/splice) 1.1, included as a submodule.
- **Overlay hotkey**, `Alt`+`F10` by default, recorded as keycaps through a keyboard hook that exists only while the dialog is in front. A combination needs a modifier, `F12` is refused (Windows reserves it for debuggers), and one another program holds is reported instead of saved.
- **The overlay stands in for the desktop OSD** (**Hide desktop OSD in game**, on by default): while a game with the overlay is in front, the always-on-top OSD is hidden; it returns at once on `Alt`+`Tab`, the Start menu, Task Manager, `Ctrl`+`Alt`+`Del`, the hotkey or the game exiting, showing its buttons so it can be moved. Returning to the game hides it after half a second, so `Alt`+`Tab` does not flash it.
- **The O**, beside the status dot: the overlay's state and a button that does what the hotkey does. Indigo, attach; yellow, the program in front has the overlay (always yellow in the overlay's own copy); turning and warming towards yellow while attaching, with clicks ignored; a brief red when a program cannot take the overlay, for the hotkey too.
- **The OSD header is a handle end to end.** A press on its buttons that moves becomes a drag; one that stays is a click. The outline lights up while the OSD moves.
- **Two downloads with one EXE.** Without `gtg_overlay.dll` beside it the EXE hides the overlay controls and registers no hotkey.
- **Light and dark themes**: Auto (follows the Windows app mode, live), Dark and Light. High contrast keeps the system colours; a Windows build that cannot draw dark controls falls back to light. The main window is redesigned, and its title bar shows the version.
- **Wall clock** in the OSD header two seconds after the pointer leaves, in place of the lock and chevron; not while the arrangement is unlocked. The in-game overlay always shows it.
- **Play time** on the FPS card: counted only while a game has a steady frame rate, carried across a game restart, handed to the next game after three minutes without one, with the time it earned meanwhile added back.
- **Magnetic alignment**: dragging the OSD snaps to work-area edges, screen edges and monitor seams; `Shift` places freely.
- **Trip marker** on the main window's temperature history at the moment protection tripped.

### Changed

- **FPS distinguishes composed frames from independent flip.** When Windows composes a game, the displayed frames are counted; when the game flips straight to the screen, the frames it presented are counted. Previously a game on independent flip could read a fraction of its real rate -- about 26 instead of about 248 in one measured case -- or nothing at all.
- The chevron stays where you click it: expanding and collapsing grow and shrink the OSD to its left, and each view reopens where it was left.
- The main window's history chart draws into a retained bitmap that GDI+ writes directly, instead of round-tripping every curve through the kernel. With the window open behind a game, GTG's CPU use fell by a third and its page faults by 84 %.
- A program the overlay cannot attach to no longer holds one of the four overlay places until it exits, and is not tried again while it runs.
- Building from source now needs vcpkg (`VCPKG_ROOT`) for the overlay's Dear ImGui; `-DGTG_FEATURE_OVERLAY=OFF` does not.

### Fixed

- The compact OSD reopened with the right height but the wrong horizontal position when arranged as a single column near a screen's right edge.
- The status icon in the main window was upscaled from a 48-pixel image and looked soft at high DPI.
- **Save & Apply** looked different from the buttons beside it.
- The lock and chevron sat off-centre on their buttons in the OSD header.
- A dragged card's outline was clipped on its right and bottom edges.
- The FPS curve's ends slid left and right as the OSD redrew.

### Notes

- **1.0.0 is not Authenticode-signed.** Verify downloads with `SHA256SUMS.txt` and the build-provenance attestation.
- The overlay hides nothing from anti-cheat. Do not use it in protected or competitive online games; a game that refuses it is unsupported.
- Not supported by the overlay: Vulkan, OpenGL, Direct3D 9, 32-bit games, HDR.

## [0.13.0] - 2026-09-26

### Added

- Frame rate for every graphics API, not only DXGI. Where Windows can confirm a frame reached the screen, that is still what is counted. Where it cannot -- Vulkan and OpenGL produce no composition token, and the chain from a window to a composition surface was followed to its end and does not close -- the card reports the rate of presents the program submitted, counted in the graphics kernel. Vulkan, OpenGL, Direct3D 9, 11 and 12 all read a number now where three of them read `-`.
- The FPS card names what produced the number: `D9`, `D11`, `D12`, `VK` or `GL`, beside the presented resolution. Either is omitted when it cannot be established rather than guessed. The resolution is the swapchain the program put up, which for a game upscaling with DLSS or FSR is its full output size -- the internal render target never leaves the process.
- The network card shows which direction is which. An arrow follows each figure, in the record's own colour, where a separator used to sit and say nothing.

### Fixed

- The frame rate no longer cycles between a number and nothing on programs that present in bursts. Measured on a real application: forty flips inside 0.326 s at 120 FPS, then silence. The guard that held those back tested elapsed time when what it exists to prevent is a rate computed from too few samples, so a burst that was fast enough to finish quickly could never satisfy it. Either a long enough span or enough samples will now do; two frames still cannot produce a reading.
- A 4K resolution no longer prints as `3840...` in the compact card. The reading is fitted against the whole row as every other record is, and the annotation beside it steps down or is dropped -- a resolution with its digits cut off is a different resolution.

### Notes

- The project version is now declared once, in `version.cmake`, and written from there into the Windows resource and the application manifest at configure time. Four hand-synchronised declarations became one; `tools/prepare-release.ps1` checks that one number and that each template still derives from it.
- An in-game overlay for exclusive fullscreen is still not included, and desktop TOPMOST OSD visibility in exclusive fullscreen is still not guaranteed.

## [0.12.0] - 2026-09-25

### Added

- Optional, default-on network record. One card carries both directions as two curves with a translucent fill, on the interface the default route actually uses, re-checked every three seconds so a VPN or an unplugged cable follows the traffic rather than a name chosen at startup. Counters come from `GetIfEntry2` on the existing presentation tick.
- A verdict on the network path, on demand. Double-clicking the NET card measures the foreground program's TCP connections and reports a latency, a colour and a three-bar mark, built entirely from counters the Windows TCP stack already keeps -- round-trip time, its variance, retransmissions, duplicate acknowledgements, timeouts. Nothing is sent, opened or resolved in order to time it.
- Releasing host memory, on demand. Double-clicking the RAM card on a locked compact dashboard trims working sets and releases the standby list, then reports how much came back. It runs on its own thread, takes no focus and pops nothing up, so it is usable with a game in front.
- Device-derived initial power settings. Working Limit starts at the limit already in force, Safe Power at the lower of the card's default and current limits, and Trigger Temp one degree below the GPU's own slowdown threshold. Both power values are clamped into the range the card reports.
- Monitor-only state. Equal working and safe limits mean there is nothing to drop to, so the tool monitors without protecting and says so, rather than starting to cut power on a machine whose owner never chose a safe limit. A message on first run explains the setting that is needed.
- Single-column compact dashboard. Any row may hold one card, so the whole dashboard can be a vertical strip against a screen edge. At one column the logo gives way and the status dot moves left.
- The compact/expanded choice is remembered between runs.

### Improved

- Dropping a card between two vertically adjacent cards inserts a new row there, instead of only at the bottom.
- Dropping a card almost exactly onto another swaps the two, instead of inserting to its right.
- A lane's value box is no longer a constant scaled by a vertical ratio, so adding a record cannot narrow it. `349.5 W (350 W)` on a 350 W card used to be cut to `349.5 W (350...`; a figure that has been cut is a different figure.
- Both network directions are shown in a single fixed unit at every magnitude. A unit that changes with the value is unreadable in a card this size.
- The lock and chevron in the compact header sit closer together, and the drag strip is centred under them.
- A dragged NET card carries its label; it was blank.

### Notes

- The README shows the network action running against a real game and ending in `--`: connections were watched, none carried enough traffic in the window to measure. That is the honest outcome for a game that plays over UDP, and it is the one published, because the gesture is worth knowing about and the result is not guaranteed to be useful.
- **The verdict does not claim the attempt helped.** The action also discards the cached path state and re-resolves the next hop; that was measured against a control and found to be below the noise, so it is offered as an attempt and never reported as an improvement. What is promised is the reading.
- The path measurement is **TCP only** -- Windows keeps no per-connection statistics for UDP, so a game whose gameplay is UDP reports `no TCP` rather than a verdict -- and **IPv4 only** in this release. Extended TCP statistics require Administrator, which this application already runs as.
- Extended statistics are enabled only on the foreground program's own connections, only while a verdict is being taken, and are never disabled again, per Microsoft's guidance that disabling them would disrupt any other monitor watching the same connection.
- The verdict is the worst of the connections measured, never the average. That is right for a game, which holds a few connections all to its server, and pessimistic for a browser holding a crowd of unrelated ones.
- A network reading is refused rather than guessed whenever it cannot be trusted: a counter that went backwards, a gap longer than five seconds, an interface that changed underneath, or a rate above what the link can carry.
- `iphlpapi.dll` is resolved at run time like `nvml.dll`, so the single `/MT` EXE gains no sidecar dependency and no link-line change.

## [0.11.0-beta.1] - 2026-09-22

### Added

- Optional, default-on host RAM record in the Main UI history and the expanded and compact OSD. Physical memory is the foreground reading; virtual commit is drawn behind it in a second accent so both are legible at a glance without competing. Turning the record off clears its history immediately.
- Arrangeable compact OSD. A lock control in the compact header unlocks the metric cells: press a cell and release it where it belongs to reorder it, or to move it between the first and second row. The arrangement is remembered, and a tray-menu entry restores the default. The overlay still moves by its top bar whether locked or not.
- The compact OSD now defaults to a single row of every enabled record, so it grows sideways with the record count rather than wrapping. A second row is something you choose.
- A DPI legibility bench (`gtg_dpi_legibility_bench`) that renders the production history chart offscreen at a chosen DPI and reports base units, font sizes and lane heights.

### Improved

- History chart axis labels no longer truncate to an ellipsis at 100 % display scaling; the label gutter is measured rather than assumed.
- The Main UI history area is enlarged within the existing dialog, so seven records do not read as cramped. The dialog size is unchanged.
- RAM and FPS plots derive their geometry from the same lane definition as the thermal records, so every curve starts at the same left edge no matter how many records are shown.

### Notes

- Host memory is read with a single `GlobalMemoryStatusEx` call on the existing presentation tick. It adds no link-time dependency, is never read on the protection path, and is not written to the journal. Measured across 79,239 protection samples with the record enabled: no missed deadlines, no wake misses, no execution overruns.
- Virtual commit is measured against the commit limit, which is larger than installed physical memory, so the commit reading normally sits below the physical one.

## [0.10.0-beta.1] - 2026-09-20

### Added

- Optional, default-on FPS display in the Main UI history and expanded/compact OSD. Turning it off clears the separate FPS history and restores the original five-metric layout.
- Foreground-game Displayed FPS observation using a bounded Windows ETW correlator for validated DXGI presentation paths. No game injection, proxy DLL, PresentMon runtime, or dependency on the thermal protection worker.

### Improved

- FPS curves use the same area-fill treatment as other metrics. Dark visual connectors bridge unavailable intervals and app/surface switches without inventing measured samples; unavailable readings remain `-`.

### Limitations

- Native Vulkan FPS and in-game overlay rendering are not included. Unsupported, ambiguous, or unverified presentation paths show `-` rather than a submitted-frame estimate.

## [0.9.0-beta.2] - 2026-09-17

### Added

- Equal-width compact OSD with a fixed-position header toggle, five live metric cards, and 30-second miniature trends. Protection alerts and telemetry warnings remain visible without interrupting monitoring.
- Compact OSD screenshot and English/Traditional Chinese usage documentation.

## [0.9.0-beta.1] - 2026-09-15

### Added

- Dedicated high-priority protection scheduling, independent of the desktop message loop, with delay and telemetry-loss safety handling.
- Same-EXE supervisor for unexpected child failure, bounded restart backoff, and conservative driver-recovery checks.
- Persistent lifetime trip totals and an explicit per-run Reset action that does not interrupt monitoring.
- VBIOS display, pending-settings indication, and safety-checked application of the working power limit.
- OSD protection alerts, delayed-data visualization, and persisted, monitor-validated window positions.

### Improved

- Bounded automatic restore retries, power-write/readback diagnostics, and verified safe-power fallback after restore failure.
- Deferred bounded logging and OSD drawing/resource handling for long-running sessions.
- Non-activating OSD visibility repair after session/display changes and sustained ordinary-window obstruction.
- Updated English/Traditional Chinese documentation and screenshots, with a clearly separated preview of the unreleased private System Monitor integration.

## [0.8.0-beta.1] - 2026-09-03

### Added

- 200 ms NVML temperature, power, VRAM, GPU-utilization, and CPU-utilization monitoring.
- Hard-limit and confirmed predictive thermal protection with verified power-limit writes.
- Safe-power latch with manual restore and optional strictly monitored automatic restore.
- Persistent trip count, structured rotating logs, and trigger/manual dashboard snapshots.
- One-hour history with a draggable five-minute view and a compact 30-second OSD.
- Tray UI, Explorer restart recovery, single-instance activation, and SCM service mode.
- Standalone embedded English and Traditional Chinese UI with per-user language persistence.
- Static MSVC runtime and vendored WTL/NVML headers for a single-EXE deployment.

### Safety

- Automatic restore keeps the trip count, immediately rearms monitoring, and can re-trip on the first dangerous sample.
- A power-limit write is never reported as successful until the value is read back.
- Release automation signs and verifies executables when an Authenticode certificate is configured; otherwise it publishes only a clearly labeled unsigned prerelease with checksums and build provenance.

[Unreleased]: https://github.com/allenk/GpuThermalGuard/compare/v1.2.6...HEAD
[1.2.6]: https://github.com/allenk/GpuThermalGuard/compare/v1.2.5...v1.2.6
[1.2.5]: https://github.com/allenk/GpuThermalGuard/compare/v1.1.0...v1.2.5
[1.1.0]: https://github.com/allenk/GpuThermalGuard/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/allenk/GpuThermalGuard/compare/v0.13.0...v1.0.0
[0.13.0]: https://github.com/allenk/GpuThermalGuard/compare/v0.12.0...v0.13.0
[0.12.0]: https://github.com/allenk/GpuThermalGuard/compare/v0.11.0-beta.1...v0.12.0
[0.11.0-beta.1]: https://github.com/allenk/GpuThermalGuard/compare/v0.10.0-beta.1...v0.11.0-beta.1
[0.10.0-beta.1]: https://github.com/allenk/GpuThermalGuard/compare/v0.9.0-beta.2...v0.10.0-beta.1
[0.9.0-beta.2]: https://github.com/allenk/GpuThermalGuard/compare/v0.9.0-beta.1...v0.9.0-beta.2
[0.9.0-beta.1]: https://github.com/allenk/GpuThermalGuard/compare/v0.8.0-beta.1...v0.9.0-beta.1
[0.8.0-beta.1]: https://github.com/allenk/GpuThermalGuard/releases/tag/v0.8.0-beta.1
