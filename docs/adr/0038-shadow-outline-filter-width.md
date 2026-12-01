# 0038 — Shadow outlines filtered to two and a half render pixels

- **Status:** accepted
- **Date:** 2026-11-29
- **Deciders:** @TheCyberKiddd
- **Related:** ADR 0034 (deterministic per-frame renderer), ADR 0036
  (automatic scalability)

## Context

ADR 0034 widened the sun's disc so a shadow's penumbra covers at least 1.5
render pixels. On a low-end GPU Auto renders at the 50% floor, and each
render pixel becomes a 2x2 block on screen: a 1.5-pixel transition then shows
the render grid as stair steps along shadow outlines, most visibly from thin
casters, and the steps crawl as the camera moves.

## Decision

The minimum penumbra is 2.5 render pixels of the receiving surface
(`lightvis.hlsl`, `filterWidth`). Wider, physically correct penumbrae are
unchanged.

## Consequences

Shadow outlines stay smooth at every render scale. Close to their casters,
where the real penumbra is very narrow, shadows are slightly softer than
before at low resolution; at full resolution the difference is one pixel.