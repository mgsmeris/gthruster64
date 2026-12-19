# Planned work

Work the user has asked for that is not started yet. Bugs seen in game go to `known-issues.md`.

## Graphics settings in game (asked 2026-12-19)

- Keep the traditional video options page, modified only where the new settings need room.
- Every graphics setting is selectable in game, from that page.
- Changing a setting in game must not freeze for long or crash. Some changes do today, not all: find each one that does,
  measure it, and make the change apply without a long stall.
- Anti-aliasing: add modern methods next to the existing ones: MSAA, SMAA, DLAA, FSR and others worth having.
  - Each method's entry gets a coloured background that shows how heavy it is on the graphics card.
- Needs the DirectX 12 renderer (g64render) for everything past what stock offers.

## HDR output (asked 2026-12-19)

- Full HDR output for HDR monitors when the DirectX 12 module is on, implemented properly end to end
  (swap chain format and colour space, tone mapping to the display's range, the UI at the right brightness).
- Detect whether the monitor supports HDR and offer the setting only then.

## Unlimited render distance (asked 2026-12-19)

- Draw the world, props and entities with no distance limit (no far-plane cut-off, no fog wall forced by distance),
  with no frame-rate loss against today's build at the benchmark spots.
- Likely parts: distance-based level of detail and impostors for far props, culling that scales with distance, a depth
  buffer that keeps precision far out (reversed-Z float, already planned in C1), and streaming for far content.
