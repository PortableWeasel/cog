# Overview SVG diagram

One static SVG per system, saved as `docs/design/<name>-overview.svg`. No scripts, no external references, no embedded images.

## Elements

- Box = internal module or component. Label with the block id and the header filename it will own, e.g. `scheduler` / `core/scheduler.h`.
- Dashed box = external system (OS, network, third-party library).
- Arrow = call or data flow; label arrows only where the flow is not obvious.
- Faint cluster background = group of related modules (optional, at most three clusters).

## Rules

- Overview level only: one box per future header file, no function-level detail.
- Every block gets a stable id; ids appear in header briefs and never change without a note in the goals note.
- Layout: entry points at the top, storage and infrastructure at the bottom; aim for 12-14 px font and fewer than two arrow crossings per ten boxes.
- One restrained palette: neutral boxes, one accent for entry points, dashed gray for externals.
- Target width 900-1200 px; the diagram must be legible when opened as a plain file.

## Changes

Any edit to the diagram is a design change: note it in the goals note, re-baseline the affected header briefs, and re-run the phase 4 gate if headers already exist.
