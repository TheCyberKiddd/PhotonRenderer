# 0042 — Selection outlines and depth-tested debug lines

- **Status:** proposed
- **Date:** 2026-11-30
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0031 (plugin ABI), ADR 0034 (per-frame lighting),
  ADR 0039 (temporal super resolution); Cyber Engine ADR 0018

## Context

Cyber Engine tracks a selection, but the viewport did not show it. Editors
draw a coloured outline around selected objects (Blender), and tools need
world-space lines over the image: physics hitboxes from Kinetic, bounds, and
guides. `cg_debug_line` and `draw_debug_lines` had been in the ABI since
version 1, but Photon never implemented them.

Both are editor overlays, not scene content:

- They must not change the lighting.
- They must not reset accumulation, probes or the temporal history.
- They must stay sharp at the output resolution whatever the render scale.

## Decision

**Selection.** `cg_instance_desc` gains `flags` (`CG_INSTANCE_FLAG_SELECTED`,
`CG_INSTANCE_FLAG_ACTIVE`), read only when the host's struct covers it. A
flags-only update marks nothing dirty: only the outline changes.

- A small compute pass, `selection.hlsl`, builds the mask at the **screen**
  resolution:
  - four rays per pixel at the 4x rotated-grid positions;
  - no temporal jitter;
  - tested against the selected objects only (up to 32, listed in the frame
    constants);
  - each pixel stores the selected and the active coverage (0–4).

  Objects in front do not cut the mask, as in Blender: the outline is the
  selected objects' whole silhouette. *Second revision, same day:* a cut
  taken from the render-resolution visibility buffer made the edges next to
  occluders stepped and flickering, so it was removed.
- The present pass draws the outline as Blender does: a band of
  `outline_width_px` outside the silhouette of the selected objects,
  drawn over whatever surrounds them.
  - The band is the mask dilated by a disc of that width, each neighbour's
    coverage fading over the band's outer pixel, minus the pixel's own
    coverage.
  - It is anti-aliased on both sides.
  - It stays still while the view is still.
- The active object's band uses `active_color`.
- *Revision, same day:* the first version took the mask from the visibility
  pass, at the render resolution with its temporal jitter. At Auto quality
  (40 % resolution on an HD 530) the outline was blocky and shimmered from
  frame to frame. The screen-resolution mask replaced it. The G-buffer also
  keeps only 8 bits of the object index, so it could not give an exact mask
  anyway.

**Debug lines.** `draw_debug_lines` replaces a scene's lines, which stay
drawn until the next call. A new compute pass, `lines.hlsl`, rasterises them
at the screen resolution, after bloom:

- one thread group per line walks its pixels (a DDA over the major axis);
- the line is clipped to the near plane and the screen first;
- depth is perspective-correct (1/z linear in screen space);
- each pixel is tested against the visibility buffer's depth, with a small
  relative bias so a line on a surface stays visible.

An atomic max on one 32-bit key per pixel keeps the line to show. The key
orders lines:

1. visible before hidden;
2. then by 15 bits of log nearness;
3. then by the line index.

The present pass blends the line's colour. Hidden parts use
`hidden_line_opacity` (default 0.3), as engines draw occluded gizmo and
collision lines. Up to 32,768 lines are drawn (16-bit index); more returns
`CG_ERROR_LIMIT_EXCEEDED`.

**Style.** `cg_render_settings` gains the selected and active colours, the
outline width, the hidden-line opacity and the line width (1 or 2 px). Zero
means "default".

The defaults are Cyber's:

| Setting | Default |
|---|---|
| Selected colour | electric cyan, sRGB (0.00, 0.60, 1.00) |
| Active colour | brighter cyan, sRGB (0.36, 0.94, 1.00) |
| Outline width | 2 px |
| Hidden-line opacity | 0.3 |
| Line width | 1 px |

The capability is `CG_CAPABILITY_SELECTION_OUTLINE`, and Photon now also
reports `CG_CAPABILITY_DEBUG_LINES`.

## Consequences

### Positive

- The outline and the lines cost almost nothing, and only while in use:
  - four analytic ray tests per screen pixel per selected object;
  - about 25 buffer loads per screen pixel at a 2 px width;
  - the line passes only while lines exist.
- The outline is sharp and stable at any render scale; a test checks that
  two still frames outline exactly the same pixels.
- Nothing about lighting, history or convergence changes. Selecting an object
  re-presents the frame without restarting anything.
- Hosts built before this ABI addition keep working: the instance struct's
  old size is accepted, and the style fields default.

### Negative

- The outline shows the selected objects' whole silhouette, also where
  another object stands in front (as Blender draws it), so a selected object
  hidden behind a wall still shows its outline over the wall.
- At most 32 selected objects are outlined.
- Lines are 1 or 2 pixels wide and not anti-aliased.

### Neutral

- Constants grow from 576 to 752 bytes (still within the 768-byte buffer).
- Staging grows by 1.5 MB per frame slot for the line array.

## Alternatives considered

| Alternative | Why not |
|---|---|
| Draw the outline on the CPU in the editor overlay | The editor would need its own silhouettes of path-traced primitives, every frame of a camera move, and the overlay would lag the image. |
| Derive the outline from the G-buffer's object index | 8 bits only: with more than 256 objects, unselected objects alias the selected one. |
| A mask from the visibility pass at the render resolution | Tried first. It was blocky at low render scales and shimmered with the temporal jitter. |
| A raster pipeline for lines | Photon draws through compute and a single full-screen present. A depth-tested raster pass needs a depth buffer that the path tracer does not have. |
| Jump flooding for a wide outline | Unneeded for 1–8 px bands. A small disc of taps over the coverage mask is cheaper and anti-aliases. |

## Follow-up

- Anti-aliased (Wu) lines and a thickness above 2 px, if tools need them.
- An X-ray outline (hidden parts dimmed) would need a selection depth pass.
