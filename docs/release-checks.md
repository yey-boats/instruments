# Pre-release checks

Run these before tagging a firmware release, on top of CI. Add a line when a
change needs eyes that CI does not give it.

## Display-class variants on 800x480 and 1024x600 (from #130)

`midl::select_layout` (#130) makes every screen use its display-class
`variants` entry, as `docs/midl/midl-only.md` says. Before it, the renderer
solved only the base `layout`, so 800x480 and 1024x600 boards never got their
authored layouts.

What changes, from a host render of every built-in at both sizes (base layout
vs variant, 2026-12-29, midl 97426c4):

- **status, steering, wind_classic, wind_steer**: their base layout does not
  solve at 800x480 or 1024x600 (`solve_screen` status 2), so before #130 these
  screens failed there. With the variant they render: tiles, dial and buttons
  in place.
- Every other built-in renders pixel-identical; its variant equals its base
  layout at these sizes.
- Seen in the render: on wind_steer at 800x480 the HDG value ("56.0") touches
  the dial's N label. Cosmetic; check on hardware.

Before a release:

1. On a 5" 800x480 board (esp32-8048s050) and a 1024x600 board
   (waveshare-touch-lcd-7b_1024x600), with SignalK data: open status, steering,
   wind_classic and wind_steer. Each renders its own layout (no fallback
   screen), values are live, buttons respond.
2. Look at the wind_steer HDG value against the N label at 800x480.
3. Host render, if no hardware: build `sim-midl` with
   `PLATFORMIO_BUILD_FLAGS="-DSIM_LCD_W=800 -DSIM_LCD_H=480"` (and 1024/600),
   then render each record with `SIM_MIDL_DOC=midl/library/builtin/<id>.midl.json`.
   The sim solves only the base `layout`. Pass the variant layout to
   `solve_screen` (`midl::select_layout(screen, "landscape-800x480")`) to see
   what the device draws.

Not bench-checked on hardware yet: the bench display is the 480x480 Sunton,
whose square-480 variants equal the base layouts.
