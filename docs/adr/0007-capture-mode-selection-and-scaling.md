# 0007: Capture mode selection order and present-time scaling

- **Status:** Proposed
- **Date:** 2026-12-13

## Context

A capture device usually offers many modes: several resolutions and frame rates, each in one or more formats (uncompressed NV12, YUY2 or P010, or compressed MJPEG, H.264 or HEVC). Bandwidth-limited devices often reach their headline modes (1080p120, 4K60) only by switching to MJPEG, which adds compression artifacts and decode time. Some devices also scale the incoming signal on the card when asked for a mode that does not match the source, which loses detail that cannot be recovered. Frames above the display's refresh rate are never seen, so they add bandwidth and decode cost for nothing.

The app must choose a mode automatically, then fit the image to a window or display of arbitrary size, without breaking the latency rules in 0003.

## Decision

**Scope.** The viewer does not control what a device can output, how it compresses, or how it scales internally. Image quality at the source is a property of the device. This decision covers only which of the modes the device advertises the viewer requests, and how the viewer scales what it receives.

**Primary setup.** Windowed desktop gaming: the source feeds only the capture device, and the viewer, usually in a window on the desktop, is the display the user plays on. Passthrough setups (the device also forwards the signal to a monitor or TV) work, but are not optimized for. In passthrough the source's output mode is negotiated with the passthrough display, not with the viewer, so the frame rate cap below may not match what the source sends.

**Mode selection.** The default policy favors a clean image over a large one: an uncompressed 1080p frame looks better than an MJPEG 4K frame of the same source. The mode policy in `src/capture.c` ranks the modes a device offers by these criteria, in priority order:

1. **Uncompressed over compressed.** NV12, YUY2 or P010 (P010 for HDR sources) beat MJPEG, H.264 and HEVC. A compressed mode is chosen only when no uncompressed mode reaches 60 fps at any resolution.
2. **Frame rate up to the display refresh rate.** Target 60 fps. Choose 120 or higher only when the source outputs it and the display's maximum refresh (VRR range included) is at least that rate. Never choose a frame rate above the display's maximum refresh.
3. **Resolution, never above the source.** Highest resolution wins, capped at the source-native resolution so the card never upscales. Where the device does not report the source signal, use the quirks file entry for the device, then no cap.

**Likely decoded formats.** Some platforms offer an uncompressed-looking format that is really the device's compressed stream decoded by the OS. Windows Media Foundation, which SDL3 camera uses, lists NV12 modes on MJPEG-only devices. For ranking, an NV12 mode counts as compressed when the device offers MJPEG at the same resolution and frame rate and no packed raw mode (YUY2 or UYVY) reaches that frame rate at that resolution. The MJPEG mode then ranks above it, because our FFmpeg path keeps the JPEG color metadata and avoids a second copy. The Format list labels such modes "NV12 (likely decoded by Windows)".

**Delivered rate check.** Devices can advertise modes they do not deliver. In Auto only, after a mode opens, the viewer measures the delivered frame rate for about 3 s from capture sequence numbers. Below 80% of the advertised rate, it marks the mode as under-delivering for this device and reopens with the next mode in the order above. At most three demotions per open. If every candidate under-delivers, it settles on the best measured mode. Marks last for the session and are stored per device once settings persistence exists, so the probe runs once per device. A manual choice is never demoted, only warned about in the overlay.

**Manual selection.** The automatic order is only the default. Every mode the device advertises is listed in the settings overlay (resolution, frame rate, format) and can be chosen directly, overriding the policy. The choice is stored in `Settings` and goes through `settings_apply_changes` like any other setting (0005). Options are exposed in full for now and can be grouped or hidden later.

**Help choosing settings.** A popup in the settings overlay explains the trade-offs in plain terms: uncompressed against compressed, frame rate against resolution, and when a detail-heavy source such as a desktop or small UI text is better served by a higher-resolution compressed mode.

**Scaling.** The captured frame is stored and uploaded at its captured resolution. All scaling, up or down, happens once, at present time, in the SDL_GPU fragment shader that already does color conversion, sized to the window or display. Two independent live settings control it, and changing either needs no device reopen:

- **Fit mode** (geometry, a viewport and UV change only):
  - **Fit** (default) - preserve aspect ratio, letterbox or pillarbox.
  - **Fill** - preserve aspect ratio, crop the overflowing edges.
  - **Stretch** - ignore aspect ratio, fill the window.
  - **Integer** - largest whole-number scale that fits, centered with borders. Falls back to Fit when the source does not fit at 1x.
  - **1:1** - native pixels, no scaling, centered. Cropped when the window is smaller than the source.
- **Filter** (sampling):
  - Bilinear by default, Lanczos as a quality option.
  - Nearest-neighbor for pixel-art and retro sources. Combined with Integer fit mode it gives pixel-exact output.
  - An FSR1-style spatial upscaler as an optional later addition, written as one more shader in the same pass.

No CPU scaling, and no upscaled frames are stored or kept between presents.

## Alternatives considered

- **Highest resolution first, then frame rate** - picks 4K60 MJPEG over 1080p60 uncompressed on many USB devices, which is worse on both artifacts and latency for typical game content. Available through manual selection.
- **A "prefer resolution" toggle that flips the order** - hides the real choice behind a binary. Listing every advertised mode, with the help popup, gives the same escape hatch and more.
- **Highest frame rate first** - pays bandwidth and decode cost for frames a 60 Hz display never shows.
- **Letting the card scale to the window size** - loses source detail and changes mode on every window resize.
- **Fit mode and filter as one combined setting** (for example "pixel-perfect") - couples geometry and sampling, and multiplies the options instead of adding them.
- **Scaling in a separate pass or on the CPU** - adds a copy and latency to the present path for no quality gain.

## Consequences

- The default mode is the best image the device can deliver uncompressed at a frame rate the display can show.
- The delivered rate check adds a 1-3 s probe on the first open of a device, plus a possible second reopen. Without it, Auto can pick a mode that halves the frame rate.
- Ceiling: decoded-format detection is a heuristic over the advertised mode list. Upgrade: a platform query of native media types (Media Foundation native types, DirectShow pins), which needs a platform backend beside SDL's (0001).
- Trade-off: on bandwidth-limited devices with a 4K source, the default drops to a lower uncompressed resolution, and the card downscales. Fine detail such as small text is lost, while compression artifacts and decode cost are avoided. Users who value detail pick a higher-resolution compressed mode manually and accept MJPEG artifacts and decode time instead.
- Mode selection depends on knowing the display's maximum refresh, so moving the window to another display can change the preferred mode. That re-selection goes through the normal reopen command (0004), not a live change. A manually chosen mode is never replaced automatically.
- Ceiling: the source-native resolution cap is only known where the device reports it or a quirks entry exists. Upgrade: per-device quirks entries, and vendor-specific signal queries if a device family needs them.
- Ceiling: Lanczos and FSR1-style scaling cost GPU time in the present pass, which matters at 4K144 and 8K60. Upgrade: measure with the timing overlay and fall back to bilinear above a per-mode budget.
- Consistent with 0003: scaling adds no frame queue and no extra pass, and the frame is still presented on arrival.
