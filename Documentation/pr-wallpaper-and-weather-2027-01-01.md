# PR: Wallpaper & Weather rendering/snapshot fixes (iOS 27 / SM8850)

## Summary
Clean, self-contained wallpaper & weather improvements rebased directly on `upstream/main` (`64d0016`):

### Wallpaper
- **`components/wallpaper/inject_heicpng.c`**: Hardened Photos wallpaper save/edit pipeline (HEIC→PNG fallback and safety guards against save crashes; temporary diagnostic probes excluded).
- **`components/wallpaper/inject_snapformat.c`**: Improved PNG snapshot handling for poster gallery tiles and lock-screen snapshots across poster extensions.
- **`components/wallpaper/inject_xbsnap.c` (new, `libhakios-xbsnap.dylib`)**: Writes `splashboardd` LaunchScreen snapshots as JPEG/PNG instead of ATX/ASTC to prevent cold-launch black screens.
- **`components/wallpaper/inject_poster.c`**: Updated `PosterBoard` fallback handling.
- **`components/wallpaper/inject_photoluts.m`**: Added bounded diagnostics for `.scube`/`.metallib` fallback lookups and `CIKernel` source-compilation redirection.

### Weather (Home Screen Customize Sheet)
- **`components/wallpaper/sb_style_weather_fix.m` (new, `libhakios-sbstyle.dylib`)**: Fixes the 4 blank weather icon placeholders in the Home Screen Customize sheet (`Light / Dark / Clear / Tinted`) when `PUIStylePickerHomeScreenItemView` lacks a Material/`iconLayer` surface, falling back cleanly to a `UIImageView` backed by `CGImage`.

### Build & Injection Wiring
- **`darwin/userland/inj26.sh`**: Build `libhakios-xbsnap.dylib` and `libhakios-sbstyle.dylib`.
- **`darwin/userland/root26-darwin.sh`**: Inject `libhakios-sbstyle.dylib` into `SpringBoard` and `libhakios-xbsnap.dylib` into `splashboardd`.

## Verification
- Shell syntax validated (`bash -n darwin/userland/inj26.sh darwin/userland/root26-darwin.sh`).
- Based directly on `upstream/main` (`64d0016`) with zero conflicts against unrelated drivers or NativeMetal patches.
- Runtime components previously tested on Xiaomi 17 Pro Max (`popsicle` / SM8850, iOS 27.0 `24A437`); no temporary diagnostic probes included.
