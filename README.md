# Sons_of_Sparta_NX2

Experimental homebrew port/runner for **God of War: Sons of Sparta (PS4 — `CUSA57767`)** on the **Nintendo Switch 2**, built on top of the [bloodborne-ounce](https://github.com/cpypwn/bloodborne-ounce) PS4-to-Switch 2 architecture.

> **Disclaimer:** No copyrighted game files, firmware files, encryption keys, or recompiled game code are distributed in this repository. You must supply your own legally dumped, decrypted PS4 copy of *God of War: Sons of Sparta* (`CUSA57767`). This project is not affiliated with Sony Interactive Entertainment, Santa Monica Studio, Mega Cat Studios, or Nintendo.

## Status

**Latest Official Release (`v0.2.2`) — 38–52 FPS on Battery (`1700 MHz` Real!) & Plugged In, Clean Exit-to-Launcher (`+ / -`), & `VMOVNTPS/PD/DQ` AOT Support!**

<p align="center">
  <img src="docs/images/title-screen-switch2.jpg" alt="God of War: Sons of Sparta running on Nintendo Switch 2 (Title Screen at 40 fps)" width="760" />
  <br />
  <em>God of War: Sons of Sparta (<code>CUSA57767</code>) running on Nintendo Switch 2 hardware (Title Screen, 40 fps / 25.0 ms).</em>
</p>

- **Playable in-game on Nintendo Switch 2 hardware (`v0.2.2`):** *God of War: Sons of Sparta* (`CUSA57767`) boots cleanly through `eboot.bin`, Unity 2022 LTS, IL2CPP, and Vulkan 1.4 / OunceVK (NVK) past the Sony/studio intros and intro video into the **Title Screen**, **Main Menu**, **New Game**, **SaveData** (`GOWSOSSAVE0` / `GOWSOSSAVE999`), **FMOD/ATRAC9 music & voice acting**, the **opening cutscene**, **in-game map/touchpad menus (`-`)**, **active gameplay & combat**, and **clean Exit-to-Launcher (`+ / -`)**!
- **Full `1700 MHz` Real CPU Speed on Battery (`v0.2.1`–`v0.2.2`):**
  - On Nintendo Switch 2 battery power, the hardware halves CPU/GPU clocks whenever **GPU > `561 MHz`** or **Memory (EMC) > `2133 MHz`** (credit: `NaGaa95/Ounce-clk` documentation).
  - Automatically caps **GPU ≤ `561 MHz`** and **EMC ≤ `2133 MHz`** when unplugged so the hardware `/2` divider stays OFF and the CPU runs at a **full `1700 MHz` real on battery** (doubling handheld CPU speed, averaging **38–39 FPS** and peaking at **52.6 FPS** unplugged!) while automatically unlocking full **CPU `1702` / GPU `1389` / EMC `3750` MHz** when plugged in / docked.
- **Clean Exit-to-Launcher (`+ / -`) (`v0.2.2`):**
  - Fixed `sos_posix_sem_wait`, `sos_posix_sem_timedwait`, `sos_umtx_op`, `kernel_usleep`, and `posix_sleep` to wake in 100 ms slices with `bb_leave_skip_wait(0)`, cleanly stopping all 38+ Unity/IL2CPP/FMOD worker threads in ~484 ms (`0 thread(s) still running`), unloading `game.nro` (`ldrRoUnloadNro -> 0x0`), and relaunching the launcher in ~585 ms!
- **AOT Recompilation (`game.nro` via `ldrRoLoadNro`) + JIT optimizations (`v0.2.0`–`v0.2.2`):**
  - Supports an optional standalone AOT-recompiled `sdmc:/switch/sons-of-sparta-nx2/game.nro` loaded via kaiHEN's `ldrRoLoadNro` (and cleanly unloaded via `ldrRoUnloadNro` on exit), keeping the public `.nro` 100% free of game code, built locally on PC from your own `eboot.bin` with [recomp/build-game-nro.sh](recomp/build-game-nro.sh) + expanded `bbrecomp` vector support (`VTESTPD`, `VADDSUBPS`/`PD`, `VMAXSD`/`VMINSD`, `VMOVNTPS`/`PD`/`DQ`).
  - Enabled `BB_JIT_VEC_PLAIN=1` (removes unnecessary ARM64 `dmb ish`/`ishld` barriers on SSE/float loads and stores) and keeps JIT active alongside `game.nro` for non-recompiled PRX/cold functions.
  - **Performance (with PGO AOT `game.nro`, `frame_gen = off`):** **~38–39 FPS avg / 52.6 FPS peak** unplugged on battery (`1700 MHz` real) and **~37–51.6 FPS** plugged in / docked!
- **Experimental Frame Generation (`lsfg-vk` / `Lossless.dll` 2×) (`v0.2.0`, off by default):** Integrated `lsfg-vk` into `vk_swapchain.cpp` with a live **`Frame Gen (LSFG 2x)`** toggle in the launcher, `config.ini` (`frame_gen = off` recommended), and the **`+` and `-` in-game overlay menu** (optional; requires your own `Lossless.dll` in `/switch/sons-of-sparta-nx2/Lossless.dll`).
- **DualShock 4 Touchpad support (`v0.1.1`):** Press **`-` (Minus)** for a PS4 Touchpad click, use the **Switch 2 Touchscreen** directly for up to 2 simultaneous fingers (touches, swipes, and gestures mapped from `1280×720` to DS4 `1920×943`), or **touch the left/right side of the screen + press `-`** for directional left/right touchpad clicks.
- **Memory & GPU (`bb_switch_ps4mem.c` + OunceVK):** Expanded to **4608 MiB (4.5 GiB)** direct memory + 320 MiB low + 256 MiB flex (`v0.2.0`), plus PM4 `CB_SHADER_MASK (0x8f)` header recovery in `liverpool.cpp` to prevent trailing GPU-fence drops and ring-allocator leaks, and synthetic 1920×1080 `AvPlayer` stream handling for intro videos.
- **CPU / JIT (`bbcpu` + kaiHEN):** x86-64 → ARM64 JIT running on Switch 2 with staging-window branch patching (`a64_w()` fix for `jp`/`jnp`), plus SSE4.1/SSE4.2/SSSE3/AVX1 vector instruction coverage (`(V)PCMP*STR*`, `VTESTPD`, `(V)PMOVSX/ZX*`, `(V)PHMINPOSUW`, etc.).
- **OS / HLE (`runner/`):**
  - Automatic in-memory restoration of backport-patched PLT stubs (`scePthreadSem*`) in `Il2cppUserAssemblies.prx`.
  - Suffix-agnostic PS4 NID matching (`bb_nid_eq`), dynamic module/symbol lookup (`sceKernelLoadStartModule` / `sceKernelDlsym`), real `PT_GNU_EH_FRAME` unwind tables (`sceKernelGetModuleInfoForUnwind`), FreeBSD/PS4 `_umtx_op` via Horizon futex, `mmap`/`munmap`, refcounted `EventFlags` & `SosSem` pools, and `scePthreadOnce`.
  - Real FMOD/ATRAC9 audio output (`audren` + `AJM`), `SaveData2`, PS4 dialogs, offline `NpToolkit2`, `libScePad`/`libSceMove`, and async non-blocking diagnostic logging.
- **Built-in GitHub OTA Auto-Updater** right in the Switch 2 launcher (**Update → Beta / Official** channels) with HTTPS download, `NRO0` validation, and `envSetNextLoad` relaunch.

### Progress Checklist
- [x] Boot pipeline, Switch 2 launcher rebrand, original homebrew icon, & GitHub OTA Auto-Updater
- [x] Pre-linking core PS4 + IL2CPP PRXs (168+ MiB) & automatic PLT backport restoration
- [x] Unity Engine & IL2CPP startup (`boot.config`, `global-metadata.dat`, `globalgamemanagers`, worker threads)
- [x] Vulkan 1.4 / OunceVK 1920×1080 display & first real rendered frames (**Sony Interactive Entertainment** logo)
- [x] Pre-linking Unity native plugins (`Media/Plugins/*.prx`, `libSceNpToolkit2.prx`), FMOD/ATRAC9 audio, `SaveData2`, and async logging
- [x] Advance past splash screens & intro video into the **Title Screen**, **Main Menu**, **SaveData**, **Voice Acting**, and **Opening Cutscene** (`0.1.0-beta.77`–`beta.80`)
- [x] First playable in-game milestone & combat stability (**`v0.1.0`** Official Release)
- [x] Fix `-` (Touchpad menu) shader export crash & add Switch 2 Touchscreen → DualShock 4 Touchpad emulation (**`v0.1.1`**)
- [x] Dynamic standalone AOT `game.nro` loader (`ldrRoLoadNro`) + `BB_JIT_VEC_PLAIN=1` + `bbrecomp` vector ops (`VTESTPD`/`VADDSUBPS`/`VMAXSD`/`VMINSD`) reaching **45–50 FPS** docked (**`v0.2.0`**)
- [x] Expand PS4 direct memory to **4608 MiB**, fix PM4 `CB_SHADER_MASK` fence drop leak, and add live **`Frame Gen (LSFG 2x)`** toggle in `+ / -` overlay (**`v0.2.0`**)
- [x] Unlock **full `1700 MHz` real CPU speed on battery** by capping GPU ≤ `561 MHz` & EMC ≤ `2133 MHz` when unplugged (disabling the Switch 2 hardware `/2` divider, jumping to **27–40 FPS on battery**!) + `ldrRoUnloadNro` cleanup (**`v0.2.1`**)
- [x] Fix clean **Exit-to-Launcher (`+ / -`)** by waking Unity/IL2CPP/FMOD wait primitives on `bb_leave_requested()` (`0 thread(s) still running`, `ldrRoUnloadNro -> 0x0`, 585 ms relaunch) + add `VMOVNTPS/PD/DQ` to `bbrecomp` (**`v0.2.2`**)
- [ ] Switch 2 launcher settings cleanup (remove remaining Bloodborne-inherited options)

For the complete engineering journal, technical decisions, discoveries, and bring-up history through `v0.2.2`, see [docs/PORTING_LOG.md](docs/PORTING_LOG.md).

## Architecture

| Layer | Technology | Role |
|---|---|---|
| **CPU** | `bbcpu` + `kaihen-jit.o` (+ optional `bbrecomp` AOT) | Translates PS4 x86-64 code to Switch 2 ARM64 via kaiHEN RO code mapping |
| **GPU** | `renderer/` (shadPS4 video core + shader recompiler) + **OunceVK** | Translates PS4 GCN commands & shaders to SPIR-V / Vulkan 1.4 on Switch 2 |
| **OS / HLE** | `runner/` (`libSce*` on `libounce`) | PS4 ELF/PRX loader, memory, threads, sync, FS, pad, audio (FMOD/ATRAC9), saves, dialogs, trophies |

## SD Card Layout (Switch 2 / kaiHEN)

Place the NRO and your decrypted PS4 game dump in:

```text
sdmc:/switch/sons-of-sparta-nx2/
├── sons-of-sparta-nx2.nro
├── CUSA57767/
│   ├── eboot.bin
│   ├── Media/
│   ├── sce_module/
│   ├── sce_sys/
│   └── ... (game data)
├── config.ini          (created automatically on first run)
├── user/               (saves, trophies)
└── logs/               (sos-diagnostic.log & sos-fault-*.txt — kept for last 10 runs)
```

Requires a Nintendo Switch 2 running **kaiHEN 20261201.1** or newer.

## Building

### Option 1 — GitHub Actions (Recommended for JIT bring-up)
Push to `main` or trigger the **Build Switch 2 NRO (JIT/Interpreter)** workflow manually in the **Actions** tab. It uses `devkitpro/devkita64` + `ounce-devkit-20261117` to build `sons-of-sparta-nx2.nro` (`BB_RECOMP=0`, with kaiHEN JIT enabled), uploads it as a workflow artifact, and publishes rolling builds to the `beta` GitHub Release (installable directly from the Switch 2 launcher via **Update → Beta**).

### Option 2 — Local Build (Linux / macOS / WSL2)
Install `devkitPro` (`devkitA64`, `switch-tools`, `switch-zlib`, `switch-libpng`, `switch-mbedtls`), [ounce-devkit `devkit-20261117`](https://github.com/ouncebrew/ounce-devkit/releases/tag/devkit-20261117), `cmake` >= 3.24, `clang`, and `python3`:

```bash
DEVKITPRO=/opt/devkitpro BB_RECOMP=0 BB_LABEL=0.1.0-dev BB_ICON="$PWD/release/icon.jpg" bash build.sh
```

Output: `build/sons-of-sparta-nx2.nro`.

## Credits & Licenses

This project is derived from and heavily relies on:
- [bloodborne-ounce](https://github.com/cpypwn/bloodborne-ounce) (GPL-3.0-or-later)
- [shadPS4](https://github.com/shadps4-emu/shadPS4) (video core, shader recompiler)
- [bloodborne-native](https://github.com/bloodborne-native) (`bbcpu`, `bbrecomp`)
- [ounce-devkit](https://github.com/ouncebrew/ounce-devkit) (`libounce`, `OunceVK`, `libkaihen`)
- [Zydis](https://github.com/zyantific/zydis), [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9), [SDL3](https://github.com/libsdl-org/SDL), and all third-party libraries listed in `third_party/`.

See [LICENSE](LICENSE) for full licensing details.
