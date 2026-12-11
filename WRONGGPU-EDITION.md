# OptiScaler, WrongGPU edition

This branch is OptiScaler with a few changes for the WrongGPU upscaler. It is built from OptiScaler's
2026-10-30 nightly (commit `e7e3872d`, "10.0.0-dev") and is licensed like OptiScaler itself: GPL-3.0
(see `LICENSE`). All credit for OptiScaler goes to its authors.

## Changes on top of `e7e3872d`

1. **Custom upscalers go by their own names.** A custom upscaler (`OptiScaler\custom\<name>\`) is shown
   with its own name: the version box is labelled with the custom upscaler's name, its versions are listed
   without an "FSR" prefix, the FPS overlay, the status line and the shader times show the custom upscaler's
   name, and the FSR-only panels (FSR 4 presets / models / color space, debug view, FSR 3.1 presets, FSR 3
   manual tuning) are hidden for it.
2. **Plugin interface.** A port of OptiScaler's own `plugin-api` branch (commit `f24ebc05` by FakeMichau)
   onto this nightly: an ASI plugin can add its own tab to the menu.
3. **Plugin interface, version 2.** Two calls appended to that interface: `RegisterCustomCard` (a card at the
   top of the Custom tab, the tab the menu opens on, shown in every upscaler state) and `ReportUpscaler` (an
   upscaler a plugin runs itself, ray reconstruction for example, reports its name and GPU time; the FPS
   overlay, the footer and the sidebar show it while none of OptiScaler's own upscalers runs). The WrongGPU RR
   plugin uses them for its Ray reconstruction box and its frame time.
4. **Plugin interface, versions 3 to 5.** Version 3: Streamline routes (a plugin handles named functions of
   the game's Streamline interposer, also for games that load it at run time). Version 4: ray reconstruction
   for games that call NGX directly (`RegisterNgxRayReconstruction`). Version 5:
   `BeginExternalCommandListWork` / `EndExternalCommandListWork` bracket work a plugin records into the game's
   command list; at the end OptiScaler puts back the game's root state (the same restore it does after its own
   upscalers: RestoreComputeSignature / RestoreGraphicSignature / ExtendedStateRestore). Games that do not
   rebind their compute root signature after an upscaler call (RE Engine, Resident Evil Requiem) need it. The
   version 4 provider's evaluate is bracketed the same way.
5. **Diagnostics, off by default.** `[Hotfix] DredDiagnostics=true` (D3D12 DRED breadcrumbs and page-fault
   data, dumped once when the device is removed) and `[Hotfix] NullRootViewFix=true` (null root views logged
   and replaced by a zero buffer).
6. **The player's selection in the version box is told to the upscaler.** When the player selects a version in
   the version box, the upscaler's DLL is told first, through `WrongGpuHostSelectedV1(versionId)`, if it
   exports it (WrongGPU's FFX DLL does, and records a selection of one of its models as the player's model
   choice). The result decides (`OptiScaler/misc/WrongGpuHostEvent.h`, `OnVersionSelected`): 1, the selected
   model runs from now on: the upscaler is recreated, also when the entry was already selected (the model that
   ran may have been chosen elsewhere, in WrongGPU's launcher or menu plugin); 0, nothing changed for WrongGPU:
   as before, a new entry recreates the upscaler; negative, not saved: nothing changes (no new index, no
   recreate) and a notification says "Not saved, try again". The call is made only for a selection in the
   menu, never for the index read from `OptiScaler.ini`. A DLL without the export is never called. The order of
   WrongGPU's model entries in the list its DLL returns (the index this box stores is a position in that list)
   is WrongGPU's `wg_model_entries.h`, copied byte for byte to `OptiScaler/include/wronggpu/` (WrongGPU's CI
   checks the copy); a list in another order is logged. `wronggpu-edition-tests/host_event_test.cpp` tests both,
   built and run by the `WrongGPU edition tests` workflow.

7. **Plugin interface, version 6.** A plugin can claim Frame Generation output with
   `ReportFrameGeneration`. Its input and output appear in the Frame Gen tab, its state appears in the sidebar,
   and the FPS overlay shows its output and base rates when available. Active status and rates expire when updates
   stop. Configured native FG reserves the host first. A plugin can export `OptiPluginPrepareASI` to defer hook
   installation until `OptiPluginInit` can claim the output before swap-chain creation. A plugin can release
   its claim. The host also releases it if plugin initialization fails or declines. While a fresh report shows
   generated output, the external owner paces output and three OptiScaler pacing paths are paused: FSR Anti-Lag 2.0
   sleep pacing, FSR Anti-Lag 2.0's FPS cap, and OptiScaler's fallback Present limiter (including under Anti-Lag 2).
   All three resume automatically when generation stops or when the latest report is older than 500 ms. For an
   active FPS cap while external FG generates under Anti-Lag 2, use the in-game cap, a driver limiter / Radeon Chill,
   or a low-latency / limiter output mode other than Anti-Lag 2 (other active low-latency limiters apply the
   configured cap to output FPS using a stabilized output-to-base ratio).
   While an external owner holds the claim, OptiScaler keeps its own FG enablement off and skips synthetic
   game-FG present markers and native upscaler GPU timing reads on the external presenter queue (re-enabled if
   the claim is released). Upscalers can still report their own GPU timings.
   `RegisterFrameGenSection` adds controls below the Frame Gen tab's input and output rows with the existing
   plugin widgets.

8. **D3D12 tearing overlay composition and presenter latency fixes.** When an external FG plugin owns a D3D12
   tearing flip swap chain, `WrappedIDXGISwapChain4` provides shadow composition buffers so `MenuOverlayDx`
   composites menu blur and ImGui onto the shadow image and atomically copies the finished image into the real
   back buffer in the same command list before `Present`, keeping the live back buffer from ever holding an
   un-overlaid frame. `MenuOverlayDx` rotates across all 16 command allocators and blur SRV slots rather than
   stalling on 3-buffer wraparound behind pending producer fences, `ImGui_ImplDX12` records font/texture uploads
   inline on the menu command list without blocking the present queue, optional input-module probing is
   throttled, and the Low Latency active input/output rows wrap cleanly inside the Latency tab.

Nothing else is changed. WrongGPU itself is a separate program; it is not part of this repository.

## Rebased onto upstream 2026-12-11 (45613d24)

This branch was merged with upstream `optiscaler/OptiScaler` master. Things that changed with it:

- **Plugin API numbering.** Upstream's own plugin API grew versions 2 (`ReInitUpscalers`) and 3 (`RegisterProvider`)
  and changed the base layout (`ItemDeactivatedAfterEdit` added, `GetMenuScale` removed). The struct now keeps
  upstream's order and this edition's additions follow it, renumbered: former versions 2-6 are now **4-8**
  (`OPTI_PLUGIN_API_VERSION` is 8). The layout differs from earlier WrongGPU builds, so plugins must be rebuilt
  against `plugin_sdk/optiscaler_plugin.h`. Check fields with `OPTI_API_HAS` as before.
- **Overlay allocators.** Upstream's `g_menuSlot` allocator scheme is used; the shadow-buffer copy is kept on top.
- **Custom upscaler names.** Upstream's `CustomName()` is kept next to this edition's `DisplayName()`.
- Not compiled or run when merged. Build and test before releasing.
