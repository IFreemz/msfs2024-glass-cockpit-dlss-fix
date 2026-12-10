# Glass Cockpit DLSS Fix for MSFS 2024 (DLSS, FSR and VR)

Removes **upscaler ghosting and smearing from glass cockpit displays** in Microsoft Flight Simulator 2024: speed and
altitude tapes, moving maps, ECAM pages and so on stay sharp and readable with **DLSS or FSR**, in every quality mode,
on a monitor and in VR.

It comes in two versions with the same fix inside; pick one:

- **ReShade add-on** (`glass-cockpit-dlss-fix.addon64`): for when you use ReShade anyway. Status and settings in a tab
  of the ReShade menu.
- **Standalone** (`dxgi.dll`): no ReShade needed, one file next to the sim. Status and settings in a small window of
  its own (**Ctrl+Shift+F6**, changeable).

![Fenix A320 PFD in DLSS Performance: 8 s of stock DLSS smearing the altitude readout, then 8 s with the fix](docs/comparison.webp)

*Fenix A320 at 4K, DLSS Performance (1080p internal, upscaled to 4K), climbing at about 6,700 ft/min.
[Watch in full quality on YouTube](https://www.youtube.com/watch?v=Hcz8hwFndoc).*

It works with every aircraft that uses the simulator's cockpit display shaders, so it should cover most glass
cockpits. See [Compatibility](#compatibility) for the tested aircraft, VR headsets and GPUs.

> Unofficial community mod. Not affiliated with Microsoft, Asobo, NVIDIA, AMD or any aircraft developer.
> Please report problems (see [Troubleshooting](#troubleshooting)). If one version gives you trouble, try the other
> one in the meantime.

**About this project:** Glass Cockpit DLSS Fix is developed by IFreemz. It was first released here on 11 October 2026
(v0.6.0), and every version since has been published from this repository. Official downloads: the
[GitHub releases](https://github.com/IFreemz/msfs2024-glass-cockpit-dlss-fix/releases) and the
[flightsim.to page](https://flightsim.to/addon/116678/glass-cockpit-dlss-fix-no-more-dlss-ghosting-on-pfd-nd). Other
packages, rebuilds or pages are unofficial; for those, please contact their authors.

## Contents

- [Requirements](#requirements)
- [Installation](#installation)
- [Settings](#settings)
- [Before you report a problem: what to try](#before-you-report-a-problem-what-to-try)
- [Compatibility](#compatibility)
- [Troubleshooting](#troubleshooting)
- [How the fix works](#how-the-fix-works)
- [Known limitations](#known-limitations)
- [Building from source](#building-from-source)
- [Credits](#credits)
- [License](#license)
- [Official downloads and redistribution](#official-downloads-and-redistribution)

## Requirements

- Microsoft Flight Simulator 2024, DirectX 12 (Steam or Microsoft Store / Xbox app). **MSFS 2020 is not supported**
  (see [Game versions](#game-versions)).
- **DLSS Super Resolution** (NVIDIA RTX) or **FSR** (any GPU) selected in the sim's graphics settings.
- ReShade add-on only: [ReShade](https://reshade.me) 6.7 or newer **with full add-on support** (the "with full add-on
  support" download)

## Installation

Install **one** of the two versions. If both are installed, the standalone version stays off.

The game folder is the one that contains `FlightSimulator2024.exe`:

- Steam: `...\steamapps\common\Microsoft Flight Simulator 2024\` (on some installs `...\steamapps\common\MSFS2024\`).
  To find it, right-click the game in Steam, then **Manage → Browse local files**.
- Microsoft Store / Xbox app: usually `C:\XboxGames\Microsoft Flight Simulator 2024\Content\`. To find it, open the
  Xbox app, right-click the game, then **Manage → Files → Browse**.

### ReShade add-on

Using [OptiShade](https://github.com/GamingWithGravy/OptiShade)? It already includes the add-on, see
[Other mods](#other-mods).

1. Install ReShade **with full add-on support** for MSFS 2024 (DirectX 10/11/12). You don't need any effects.
   In the ReShade setup, use **Browse...** and pick `FlightSimulator2024.exe` in the game folder.
   Microsoft Store / Xbox app: try `FlightSimulator2024.exe` first; if Windows refuses ("You don't have permission to
   open this file"), pick **`gamelaunchhelper.exe`** in the same folder instead: ReShade lands in the same place and
   loads with the sim. If setup says `dxgi.dll` already exists and doesn't belong to ReShade, another mod (e.g.
   OptiScaler or DLSS Enabler) is installed as `dxgi.dll`; see [Other mods](#other-mods) to load ReShade alongside it.
2. Download `glass-cockpit-dlss-fix.addon64` from the [latest release](../../releases/latest).
3. Copy it into the same folder as ReShade's DLL (the game folder).
4. Start the sim with DLSS or FSR selected and load a flight.

To check that it's working, open the ReShade menu (**Home** key) and go to the **Glass Cockpit DLSS Fix** tab: it
says "Working: fixing N screens" and shows a checklist. Or press **Ctrl+Shift+F11** in the cockpit: every screen it
fixes turns green-tinted. Press it again to turn the tint off.

**Update:** replace the `.addon64` file with the new one. **Uninstall:** delete `glass-cockpit-dlss-fix.addon64`
(and the `glass-cockpit-dlss-fix.*` files next to it).

### Standalone (no ReShade)

For one-click install and updates of the standalone, see WeSimGlide's installer under [Other mods](#other-mods).

1. Download `glass-cockpit-dlss-fix-standalone.zip` from the [latest release](../../releases/latest) and unzip it.
2. Copy `dxgi.dll` from it into the game folder.
3. Start the sim with DLSS or FSR selected and load a flight.

**Another mod already uses that name?** If Windows asks whether to replace an existing `dxgi.dll`, **don't**. The fix
works the same under three names, so give it one that's free:

| Already in the game folder | Install the fix as |
|---|---|
| ReShade or OptiScaler (`dxgi.dll`) | `version.dll` (or `winmm.dll`, with 1.1.1 or newer) |
| DLSS Enabler (`version.dll`, its default) | `winmm.dll` |
| dashdogy's RTX40MFG-Unlock (`winmm.dll`) | `version.dll` (its Backspace menu then works too) |

Install it only once, under one name (a second copy stays off). See also [Other mods](#other-mods).

To check that it's working, press **Ctrl+Shift+F6** in the sim: the settings window opens and says "Working: fixing N
screens". Or press **Ctrl+Shift+F11** in the cockpit: every screen it fixes turns green-tinted (press it again to turn
it off). The file `glass-cockpit-dlss-fix-status.txt` next to the DLL also shows a checklist.

**Switching from the add-on?** Delete `glass-cockpit-dlss-fix.addon64`, and uninstall ReShade too if you only used it
for the fix. Your settings carry over: both versions use the same `glass-cockpit-dlss-fix.ini`.

**Update:** replace the DLL with the new one, under the same name. **Uninstall:** delete it and the
`glass-cockpit-dlss-fix.*` files next to it.

## Settings

Settings are in the add-on's tab in the ReShade menu (**Home**), or in the standalone's settings window
(**Ctrl+Shift+F6**, or click its X to close it; hover over an option to see what it does). The window never takes the
keyboard or mouse from the sim; if a hotkey clashes with another mod, click it under **Hotkeys** and press a new one.
Everything is saved in `glass-cockpit-dlss-fix.ini` next to the add-on or DLL, which you can also edit with Notepad
while the sim runs (saved changes apply within a second).

| Setting (tab or window / `.ini`) | What it does |
|---|---|
| Fix enabled / `enabled` (Ctrl+Shift+F9) | Fix on/off, for comparison |
| Line smoothing / `line_smoothing` (0-50 %, default 35 %) | Smooths stair steps on thin slanted lines in the screens, like the upscaler did. 0 = sharpest, 50 = softest. In the tab, Ctrl+click to type a value. Tick **Extra** next to it (`extra_smoothing=1`) to go up to 100 % (blurs the whole screen; for screens with very jagged lines) |
| Green tint (Ctrl+Shift+F11) | Tints every screen the fix covers (for checking, not remembered) |
| Hotkeys / `fix_on_off`, `green_tint`, `settings_window` under `[hotkeys]` | The fix on/off (Ctrl+Shift+F9), the green tint (Ctrl+Shift+F11) and, in the standalone version, the settings window (Ctrl+Shift+F6). Click one under **Hotkeys** (in the add-on's tab, or in the window) and press the new keys: a key with any of Ctrl, Shift and Alt. Esc cancels, and Backspace leaves the fix on/off or the green tint without a hotkey (`None` in the `.ini`). A combination that is already another of the fix's hotkeys, or one of ReShade's, is not taken |

**Advanced** (only change these if asked to in a bug report; **Reset to defaults** puts them back):

| Setting (tab or window / `.ini`) | What it does |
|---|---|
| Flip jitter direction / `jitter_positive=0` | Only needed if the screen text shimmers when the camera is still |
| Glass layer / `glass_strength` (0-100 %, default 100 %) | How much of the sim's glass effects (dirt, glare, reflections, shadows) is kept on fixed screens. Lower values can help if quickly changing numbers leave a milky trail |

**Experimental fixes**, `[experimental]` in the `.ini`, for problems only some aircraft have (all off by default except
UV seam fix, Full-size sampling, Stable screen edges, Occlusion check and Painted screens; **Reset experimental fixes** puts
them back):

| Setting (tab or window / `.ini`) | What it does |
|---|---|
| Full-size sampling / `full_size_sampling` (on) | Reads the screens only from their full-size picture, with more samples where a screen is small on your monitor. Off: also from the smaller copies the GPU keeps for distant screens, which can shimmer when you zoom out |
| Stable screen edges / `stable_edges` (on) | Keeps the pixels along each screen's edge from shimmering: where a screen ends is learnt over a few frames instead of judged anew every frame. Turn it off if a screen's edge looks cut off or too wide |
| Occlusion check / `occlusion_check` (on) | Leaves the sim's own picture wherever something sits in front of a screen (a sidestick, a hand, the yoke), using the sim's depth buffer. Off: a screen can be drawn over things in front of it, e.g. the A380 EFB over the sidestick |
| Painted screens / `painted_screens` (on) | Also fixes readouts the sim shows through a virtual painting (`[VPainting]` in the aircraft's `panel.cfg`) drawn by a see-through material, e.g. the Fenix A320's FCU with **FCU readouts: New** in its EFB. Each such readout gets its own brightness match. They're lit by the sun like the panel around them, so the fix draws them only where their digits just changed and shows the sim's own picture elsewhere. Turn it off if something painted on the aircraft looks wrong |
| Calm glass at symbols / `calm_glass` (off) | Right next to symbols and digits, draws the glass effects (dirt, glare, reflections) without their finest detail, which can shimmer there. On some screens it can add shimmer instead, so it's off by default |
| Dark screen fix / `dark_screen_fix` (off) | Keeps very dark screens fixed in strong sunlight (e.g. the F/A-18E Super Hornet). Off by default because it can also let the fix draw over a screen whose picture it can't redraw |
| UV seam fix / `seam_fix` (on) | Removes thin dashed lines where a screen's picture meets a part of the same screen that uses another area of its image (FSS E-Jets: the line between the picture and its bezel band), and keeps those edges smooth on low DLSS modes. If a screen edge looks worse with it on, turn it off and please report the aircraft |
| Soft-edged line smoothing / `soft_smoothing` (off) | Line smoothing weighted towards each pixel's centre over a wider area: smoother screens with less shimmer while the view moves. Plain Line smoothing works well on most aircraft; this is an alternative if screens still shimmer while you move your head. A matter of taste; needs Line smoothing above 0 |
| Temporal anti-aliasing / `temporal_aa` (off) | Smooths screen text and lines over several frames, like the sim's own TAA, without the trails (the history is dropped wherever a screen's picture changes). Plain Line smoothing works well on most aircraft; this is an alternative if you want sharper text that still doesn't stair-step, with Line smoothing at 0-20. Uses about 100 MB more video memory at 4K. Not together with Soft-edged line smoothing |
| Edge trim / `edge_trim` (0-400) | The reverse of the edge stretcher: leaves the outer edge of every screen to the sim's own picture, in hundredths of a render pixel. For screens whose edge shows a sliver of something that isn't there, or jagged or flickering edges: **50 calms most flickering or shimmering screen edges**, up to 150 for aircraft with stronger edge problems. Within that band the upscaler's trails come back |
| Detail clamp / `detail_clamp` (0-100 %) | Keeps the fixed screens within the brightness the sim itself draws around each pixel. Hides texture detail too thin for the sim to show. **Can make screens flicker**, the more the lower the DLSS render resolution: almost none with DLAA and Quality, more with Balanced and Performance. Lower it if that bothers you, or if small text looks duller than with the fix off |
| Edge fade / `edge_fade` (0-250) | Fades screen edges into the sim's own picture, in hundredths of a render pixel (100 = 1 pixel). Can calm jaggy or crawling screen edges. Above about 200 it can flicker |
| Angle softening / `angle_softening` (0-100 %) | Draws screens seen at a steep angle softer, like the sim does. Screens seen straight on are unchanged |
| Edge stretcher / `edge_stretch` (0-400) | Extends screens outwards over their frame, in hundredths of a render pixel, continuing their picture. For screens that don't quite reach their frame |


## Before you report a problem: what to try

Most visual problems on a particular aircraft can be fixed with a setting. Please try the ones below before opening an
issue: it's quicker for you, and if none of them helps, your report tells me exactly what was already ruled out.

### How to try a setting

1. In the cockpit, open the ReShade menu (**Home** key) and go to the **Glass Cockpit DLSS Fix** tab, or with the
   standalone version press **Ctrl+Shift+F6** for its settings window.
2. Open **Experimental fixes** (or **Advanced**). Hover over any option to see what it does.
3. Change one thing at a time and look at the problem screen for a few seconds. Changes take effect immediately and
   are remembered between sessions.
4. To compare with stock DLSS/FSR, toggle the whole fix with **Ctrl+Shift+F9**. **Ctrl+Shift+F11** tints every screen
   the fix covers green, so you can see which screens it handles.
5. Made it worse? **Reset experimental fixes** (or **Reset to defaults** under Advanced) puts everything back.

### Which setting for which problem

| What you see | Try first | Then |
|---|---|---|
| Screen edges flicker, shimmer or crawl, especially while moving | **Edge trim** 50 | Edge trim up to 150; Edge fade 100 |
| A sliver of something that isn't there along a screen's edge, or the edge looks cut off or too wide | **Edge trim** 50 | Untick Stable screen edges |
| A thin dashed or light line where a screen's picture meets its frame | Keep **UV seam fix** ticked | Detail clamp 100 |
| A screen doesn't quite reach its frame (a gap at the edge) | **Edge stretcher** 100 | Up to 300 |
| A screen is drawn over something in front of it (sidestick, hand, yoke) | Keep **Occlusion check** ticked | Report it with a capture |
| Small screens shimmer when you zoom out or lean back | Keep **Full-size sampling** ticked | Line smoothing 40-50 |
| Digits or symbols shimmer or sparkle, mostly in sun glare | **Calm glass at symbols** | Glass layer 50-70 % |
| Quickly changing numbers leave a milky trail | **Glass layer** 50-70 % | Calm glass at symbols |
| Text and lines look too jagged | **Line smoothing** 40-50 | Soft-edged line smoothing, or Temporal anti-aliasing with Line smoothing 0-20 |
| Text and lines look too soft or blurry | **Line smoothing** 15-25 | Untick Soft-edged line smoothing and Temporal anti-aliasing |
| A very dark screen drops out of the fix (green tint goes away) in strong sun | **Dark screen fix** | |
| Screens seen from a steep angle look sharper than the rest of the cockpit | **Angle softening** 50 | |
| Screen text shimmers even when the camera is completely still | **Flip jitter direction** (Advanced) | |

If a screen is never fixed at all (no green tint), settings won't help: see [What to send with a bug report](#what-to-send-with-a-bug-report).


## Compatibility

### Aircraft

| Aircraft | Status |
|---|---|
| Fenix A320 family | Tested (the FCU with **FCU readouts: New** in its EFB from 1.1.0) |
| FSLabs A321neo | Tested (1.0.1 or newer: 1.0.0 crashed the sim while loading it) |
| iFly 737 MAX 8 | Tested (every screen: CDUs, radio panels, transponder, ADF, MCP digits and both EFB tablets) |
| iniBuilds A220 | Tested |
| iniBuilds A330 | Tested |
| iniBuilds A340 | Tested |
| iniBuilds A350 | Tested |
| iniBuilds A380 | Tested |
| PMDG 737 | Tested by the community (also in VR) |
| PMDG 777 | Tested by the community (also in VR) |
| TFDi MD-11F | Tested by the community |
| Bluebird 757-200 | Tested by the community |
| FlightFX C750 | Tested by the community (in VR from 1.1.0) |
| Default DA62 | Tested |
| Default Cessna 152 (BendixKing radios) | Tested |
| A2A Comanche 250 (radio displays) | Tested |
| A2A Legacy (radio displays) | Tested by the community (1.1.0 or newer) |
| Default Cessna Longitude | Tested by the community (in VR) |
| FSS E-Jets (ERJ-170/175/190/195) | Tested |
| Default A400M | Tested by the community (1.1.0 or newer) |
| Default F/A-18E Super Hornet | Tested (if its dark screens drop out of the fix in strong sun, turn on Dark screen fix, see [Settings](#settings)) |

Other glass cockpits should work too. If some screens of an aircraft don't turn green with Ctrl+Shift+F11, please
report it (see [Troubleshooting](#troubleshooting)).

### VR

No special install for VR: install either version exactly as for a monitor (for the add-on: ReShade for DirectX 12 with
full add-on support). The fix works inside the sim's own rendering, so it covers the headset views automatically.
ReShade's OpenXR / VR option is only for showing ReShade's own effects and menu in the headset and isn't needed.

| Headset | Status |
|---|---|
| Meta Quest 3 through Virtual Desktop | Tested with DLSS and FSR, foveated rendering on and off |
| Pimax Crystal Light | Tested by the community (DLSS) |

Other headsets and runtimes should work the same; reports welcome.

### GPUs and upscalers

| Setup | Status |
|---|---|
| NVIDIA RTX, DLSS Super Resolution | Tested, including DLSS Frame Generation up to 6x Multi Frame Generation |
| NVIDIA, FSR | Tested |
| AMD, FSR | Tested by the community on an RX 6800 XT and an RX 7800 XT |
| Intel, FSR | Untested, reports welcome |
| Any GPU, upscaler chosen in OptiScaler | Tested on NVIDIA with DLSS, FSR 2/3 and XeSS, and by the community on an AMD RX 9070 XT with DLSS selected and FSR 4 underneath, see [Other mods](#other-mods) |

### Game versions

Tested on the Microsoft Store / Xbox app (Game Pass) version and by the community on Steam. On Windows 11 26H1 the
standalone needs 1.0.4 or newer (tested by the community).

**MSFS 2020 is not supported.** The fix finds the cockpit screens by how MSFS 2024 draws them, and I don't have
2020 to test or port it. The source is open (GPL-3.0 from 1.0.0), so a 2020 port by someone who has it is welcome.

### Other mods

- **ReShade (presets and effects):** work as usual with the add-on. With the standalone version, keep ReShade as
  `dxgi.dll` and install the fix as `version.dll`.
- **OptiScaler:** works with any upscaler selected in it (DLSS, FSR 2/3/4, XeSS), including its DLSS 5 Neural
  Rendering, and on AMD/Intel with DLSS selected in the sim and FSR or XeSS underneath (tested by the community on an RX
  9070 XT with FSR 4). It's usually `dxgi.dll`: with the add-on, load ReShade through OptiScaler's `LoadReshade` option
  or an ASI loader; with the standalone, install the fix as `version.dll`.
- **DLSS Enabler:** tested with 3.01 and the standalone: DLSS Enabler as `version.dll` (its default), the fix as
  `winmm.dll`. Note that it replaces the sim's DLSS Frame Generation with FSR 3 Frame Generation (2x only).
- **[RTX40MFG-Unlock](https://github.com/dashdogy/RTX40MFG-Unlock) by dashdogy:** works with either version (tested with
  v1.6.0, 3x Frame Generation with every screen fixed). Rename `MFGUnlocker.dll` to `winmm.dll`; with the standalone,
  install the fix as `version.dll` and the unlocker's Backspace menu works too. **With OptiScaler**, don't use it as
  `winmm.dll` (the sim crashed at startup): install it as an OptiScaler plugin instead, as its README describes.
- **RenoDX add-ons:** the MFG unlock add-on works together with the fix. **Freeze warning** for the DLSS 5 add-on: with
  `renodx-dlss.addon64` installed, the sim can freeze when a Fenix aircraft loads, also without this fix; remove
  `renodx-dlss.addon64` if you get it (OptiScaler and OptiShade also offer Neural Rendering).
- **[OptiShade](https://github.com/GamingWithGravy/OptiShade)** by Gravy: bundles the official add-on. Use one or the
  other: with OptiShade, don't also install the `.addon64` or the DLL from here. Problems with OptiShade itself go to
  [OptiShade's issues](https://github.com/GamingWithGravy/OptiShade/issues), problems with the fixed screens come here.
- **Standalone DLSS Glass Cockpit Refresh** ([wesimglide.org](https://wesimglide.org/otherdata/tools/Standalone-DLSS-Glass-Cockpit-Refresh.html),
  [flightsim.to](https://flightsim.to/addon/116956/wsg-standalone-dlss-glass-cockpit-refresh-fix)): an unofficial
  installer and settings app by WeSimGlide. From its version 1.0.2.10 it installs the official standalone DLL from this
  page and keeps your `.ini`. Problems with the app go to WeSimGlide, problems with the fixed screens come here. Older
  versions installed their own build: don't add this fix on top of one of those (it would run twice).
- **NeuralHub** (DLSS Neural Rendering on AMD): works with either version from 1.0.4 (tested by the community on an
  RX 7900 XTX and an RX 9070 XT). Older versions could crash the sim at about 68% loading.
- **REX Atmos:** with Atmos' **Overall Light** at 0, fixed screens flickered in daylight (user report); the default (16)
  is fine.
- **ASUS GPU Tweak III:** older versions (1.9.5.8 in the report) crashed the sim at startup or when entering VR
  together with ReShade, also without this fix and with its OSD off or the sim on its blacklist. Updating GPU Tweak
  III (2.2.2.3) solved it (user report).
- **Extra DLSS passes:** if a mod or the sim runs a second DLSS pass, the fix stays on the sim's real upscale (the one
  with the largest output).
- **Standalone as an `.asi` through an ASI loader:** don't. It's usually loaded after the sim has set up its graphics,
  and the screens then stay unfixed (the log says so).

## Troubleshooting

First look at what the fix reports about itself: the add-on's tab in the ReShade menu, or the standalone's settings
window and `glass-cockpit-dlss-fix-status.txt` next to the DLL. They show what works and what doesn't (GPU, upscaler,
cockpit shader, screens recorded, fix drawn) and explain any problem in plain words. **Bug reports** in the tab or
window has Copy report, Open log folder, Capture screens and the Performance test.

For something you can *see* on fixed screens (flickering edges, shimmer, lines, blur, things drawn over), first try
the settings in [Before you report a problem: what to try](#before-you-report-a-problem-what-to-try).

### What to send with a bug report

| Problem | Send |
|---|---|
| The fix doesn't work at all, the tab or status file shows a problem, a screen is never fixed, a crash or freeze | **Both logs**: `glass-cockpit-dlss-fix.log` and `glass-cockpit-dlss-fix.old.log` (next to the add-on or DLL; **Open log folder** under Bug reports in the tab or the settings window). For screens that are never fixed, press **Screen probe** (under Bug reports) while looking at them first |
| Something you can see on fixed screens: wrong or changing colours, flicker, lines, jagged or blurry edges, trails | A **capture**: with the problem visible, press **Capture screens** (under Bug reports in the tab or the settings window), keep the screens in view for a few seconds, then attach the `glass-capture-....zip` that appears next to the logs. It already contains both logs |
| Lower frame rate, stutter, more load on the main thread with the fix | Look at the screens, keep the view still, press **Performance test** (under Bug reports in the tab or the settings window) and wait about 100 seconds: it switches the fix on and off in turn and measures the frame times. Then **both logs**. Switch off V-Sync and frame rate limits for it, or they hide any difference |

Always mention which version you use (add-on or standalone), the aircraft, your DLSS/FSR mode, Frame Generation on/off
and other mods (OptiScaler, ReShade, RenoDX, MFG unlocks, OptiShade...).

**Using OptiShade?** Report problems with the fixed screens here, and problems with OptiShade itself (installing, its
presets and effects, updates) on [OptiShade's issues page](https://github.com/GamingWithGravy/OptiShade/issues). Not sure which? If the problem goes
away when you toggle the fix off with **Ctrl+Shift+F9**, it belongs here.

The **logs** are written every session: `glass-cockpit-dlss-fix.log` next to the add-on or DLL, and the previous
session as `glass-cockpit-dlss-fix.old.log` (if the sim crashed or you restarted it, the problem is in the `.old.log`).
The **capture** saves a few frames as pictures, cropped to the cockpit screens: what the sim drew, the upscaled frame
before and after the fix, and the frames sent to your monitor, plus a summary. It is only made when you press it and
costs nothing otherwise; nothing is uploaded anywhere.

The log lists which version it is, your GPU, driver, ReShade version (add-on), the DLSS/FSR files the sim loaded and
other mods, followed by milestones in order:

1. `milestone DLSS runtime found` / `FSR runtime found`
2. `milestone cockpit display shader found`
3. `milestone first DLSS frame` / `milestone first FSR frame`
4. `milestone first cockpit screen recorded`
5. `milestone first overlay frame drawn (fix is active)`

In VR also `milestone VR cockpit display shader found`, `milestone first VR cockpit screen recorded` and
`vr view order` lines.

The first missing milestone shows where it stopped. Lines starting with `WARNING` or `ERROR` explain common
problems in plain words, e.g. no upscaler selected, or a sim update that changed the display shader.

| Problem | Try |
|---|---|
| Add-on: no "Glass Cockpit DLSS Fix" tab in the ReShade menu | The add-on isn't loaded. If the ReShade menu has no **Add-ons** tab, reinstall ReShade with the *full add-on support* download. Check that the file is next to the ReShade DLL, and that **Settings → Add-on search path** in the ReShade menu points to that folder. |
| Standalone: no `glass-cockpit-dlss-fix.log` appears | The DLL isn't loaded. Check that it is named `dxgi.dll`, `version.dll` or `winmm.dll` and is in the same folder as `FlightSimulator2024.exe` (Windows may hide the `.dll` extension: it must not be `dxgi.dll.dll`) |
| Standalone: not loaded as `version.dll` | Install it as `winmm.dll` instead, or untick **Disable fullscreen optimizations** in the Compatibility tab of `FlightSimulator2024.exe`'s properties: with it, Windows loads its own `version.dll` first |
| "Cockpit screens are drawn but could not be recorded" | Update to 1.1.1 or newer: older versions could not record screens with the add-on and the standalone both installed, or with the standalone as `winmm.dll` under ReShade. Install only one of the two |
| Standalone: log says "loaded after the sim created its graphics device" | The DLL was loaded too late, usually as an `.asi`. Install it as `dxgi.dll`, `version.dll` or `winmm.dll` next to `FlightSimulator2024.exe` |
| Nothing changes, no green tint | Check that DLSS or FSR is selected (add-on: that ReShade is the *full add-on support* build and the file is next to the ReShade DLL). Then read the tab or status file, and the log. |
| Sim crashes while an FSLabs aircraft loads | Update to 1.0.1 or newer (1.0.0 only) |
| A screen briefly flashes very bright and fades back over a second or so (seen on the iniBuilds A380 and Fenix) | Update to 1.0.2 or newer (1.0.0 and 1.0.1 only) |
| FPS drops sharply for 20-30 seconds when opening the GSX menu with Ctrl+Shift+F12 | Update to 1.0.3 or newer (older versions used Ctrl+Shift+F12 for a debug tool) |
| Standalone stays at "Waiting for a glass cockpit" on Windows 11 26H1 (the add-on works) | Update to 1.0.4 or newer |
| Sim crashes at about 68% loading with NeuralHub (DLSS on AMD) | Update to 1.0.4 or newer |
| Screens stop being fixed after about an hour of flying (AMD and Intel GPUs) until the sim is restarted | Update to 1.1.0 or newer |
| Dim screens drop out of the fix depending on the camera position or their brightness (seen on the default A400M and the A2A Legacy) | Update to 1.1.0 or newer. At their very lowest brightness a screen can still drop out for a few seconds |
| A screen flashes for a frame now and then (iniBuilds A380) | Update to 1.1.0 or newer |
| The Fenix A320's FCU isn't fixed with **FCU readouts: New** in its EFB | Update to 1.1.0 or newer, with Painted screens on (the default) |
| FlightFX C750 in VR: only the backup engine display is fixed | Update to 1.1.0 or newer |
| Standalone: the log shows only the integrated GPU on a PC that also has a graphics card | Update to 1.1.0 or newer |
| Lower FPS than with 0.8.3, most with Frame Generation or zoomed in on a screen | Update to 1.1.1 or newer (1.0.0 to 1.1.0 did too much GPU work, and all of it again for every generated frame) |
| A short freeze the moment the first cockpit screen appears | Update to 1.1.1 or newer |
| AMD and Intel GPUs: the frame rate falls slowly over a long flight, or is CPU-limited with the fix | Update to 1.1.1 or newer (following the screens took older versions more and more time and memory there) |
| Intel Arc: nothing is fixed, the log says `device_ignored ... descriptor_size=64` | Update to 1.1.1 or newer, and please say if it works there |
| A screen looks washed out or flickers in very bright light (seen on the Fenix A320's tablet with FSR) | Update to 1.1.1 or newer (older versions lost a screen's brightness match when the scene was very bright) |
| Fenix A320: the upper ECAM stops being fixed once you zoom out far enough | Update to 1.1.1 or newer |
| Sim freezes when a Fenix aircraft loads, with RenoDX's DLSS add-on installed | Remove `renodx-dlss.addon64`; see [Other mods](#other-mods) |
| "Only DLSS Frame Generation is running" | Frame Generation is on but Anti-Aliasing isn't DLSS or FSR (e.g. TAA). Set Anti-Aliasing to DLSS (any mode, DLAA too) or FSR; Frame Generation can stay on |
| Some screens of an aircraft stay normal | Look at those screens in the cockpit, press **Screen probe** under Bug reports (writes a short diagnostic to the log), then send both logs and the aircraft name |
| The log is called `glass-cockpit-dlss-fix-<number>.log` | Normal after flying some aircraft (e.g. Fenix): a helper program kept the usual log file open. Send the newest numbered log |
| Screens flicker in brightness (G-Sync / FreeSync monitor) | VRR flicker from a changing frame rate, most visible on dark screens. Turn on V-Sync, or cap the frame rate a few fps below your refresh rate |
| Crash at startup | Remove the add-on or the DLL, start once, put it back, then send both logs, and try the other version in the meantime |
| Ctrl+Shift+F9, F11 or (standalone) F6 clashes with another mod's hotkey or a binding in the sim (e.g. a DLSS 5 add-on, or a camera binding on Ctrl+Shift+F9) | Click the hotkey under **Hotkeys** in the add-on's tab or the settings window and press a new combination, or set `fix_on_off=`, `green_tint=` or `settings_window=` under `[hotkeys]` in the `.ini` (e.g. `Ctrl+Alt+G`; `None` for no hotkey, except the settings window's) |

## How the fix works

DLSS and FSR build each frame from the history of previous frames, guided by motion vectors. A cockpit screen does
not move, but its *content* does, so the upscaler keeps blending old numbers into new ones. The game's own hint for
this (the animated-texture mask) isn't enough, and no DLSS preset (J, K, M) fixes it.

The fix uses the same idea that DLSS mods for other games use for HUDs: **draw the screen content after the
upscaler**.

1. When the sim draws a cockpit screen, the fix draws the same mesh once more into a small private map that records
   which part of which screen image lands on each pixel.
2. Right after DLSS or FSR, it samples the sim's own clean screen image at full output resolution (with the frame's
   camera jitter removed) and writes it over the upscaled result, so the moving content never goes through the
   upscaler's history.
3. Brightness is matched to the sim every frame, so night lighting and the brightness knobs still work. Dirt, sun
   glare and shadows on the glass are taken from the upscaled image itself, limited to what this frame actually
   shows, so they stay sharp while trails of old screen content are removed.

In VR the sim draws every view (both eyes, plus the sharp centre views with foveated rendering) in one go and then
upscales them one by one; the fix records each view separately and learns from the sim which upscale belongs to which
view.

To see what the sim draws, the ReShade add-on (1.0.x) uses ReShade's add-on events. The standalone version hooks the
few Direct3D 12 functions it needs itself: device and pipeline creation, root signatures, views, the command list calls
that bind pipelines, descriptor tables and render targets, the draws, and the swapchain's present; everything else goes
straight to Windows. Windows loads it with the sim as `dxgi.dll`, `version.dll` or `winmm.dll` (it passes every call on to
Windows' own DLL of that name), early enough to see the device being created. The source in this repository already builds both versions on the
standalone's hooks; the add-on will move to them once the standalone has had more testing.

It works at any resolution and in any quality mode, and costs one extra draw per screen plus a few small GPU passes:
about 0.3 ms of GPU time per frame on an RTX 4090 (1440p to 4K, offline test), about 0.8 ms zoomed in on a large
display, and once per real frame with Frame Generation. To measure it on your PC, use the **Performance test** (under
Bug reports).

## Known limitations

- A screen whose picture the fix can't redraw is left to DLSS/FSR, so it looks like stock.
- A thin band at each screen's edge (about one render pixel) still comes from the upscaler (Edge fade and Edge
  stretcher under Experimental fixes can help on some aircraft).
- Anything that passes in front of a screen after the cockpit is drawn (e.g. hands in VR) is left to the upscaler by
  the Occlusion check (on by default); with it off, the screen is drawn over it.
- Standalone: not yet tested in VR. Its settings window opens on the desktop, not in the headset.
- Sim updates that change the cockpit display shader stop the fix (the sim then just looks like stock DLSS/FSR)
  until it is updated.

## Building from source

The full source is in this repository. See [BUILDING.md](BUILDING.md) to build both versions yourself.

## Credits

Glass Cockpit DLSS Fix by IFreemz. The standalone version (`dxgi.dll`) was built by
[Jason Tsorlinis](https://github.com/jtsorlinis). Thanks, Jason!

## License

From 1.0.0: GPL-3.0-only with additional attribution terms, see [NOTICE.md](NOTICE.md) and [LICENSE](LICENSE).
Versions up to 0.8.3 remain MIT. Third-party components are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Official downloads and redistribution

The only official downloads are the [GitHub releases](https://github.com/IFreemz/msfs2024-glass-cockpit-dlss-fix/releases)
(each release lists the SHA-256 checksums of its files) and the [flightsim.to page](https://flightsim.to/addon/116678/glass-cockpit-dlss-fix-no-more-dlss-ghosting-on-pfd-nd). OptiShade bundles the official add-on with explicit permission (see [NOTICE.md](NOTICE.md)).

You may redistribute and modify the add-on under the GPL-3 terms. In short, for builds that contain 1.0.0 or later code:

- Keep the licence, NOTICE.md and the credit "Glass Cockpit DLSS Fix by IFreemz" with the link to this repository.
- If you change the code or build it into another program, that program must be released under GPL-3 as a whole,
  with its source available.
- Mark modified or repackaged builds as unofficial, under a different name or version, and handle their support
  yourself.

Requests (not licence conditions): please also credit the project visibly on your own download page and in your
program's interface, link to the official releases, and let me know about your build so I can point people to the
right place for support.

If an antivirus flags a download, check that it came from the official releases and that its SHA-256 matches.

**Using AI agents or other automated tools to build on this project** (a wrapper, an installer, a bundle): see
[AGENTS.md](AGENTS.md) for the licence terms in short.
