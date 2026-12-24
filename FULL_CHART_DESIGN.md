# Factory full chart: design and feasibility

This note scopes the expanded factory chart. It does not authorize implementation.
The compact sparkline and its proven native segment path remain unchanged until the
interaction probe and this design are reviewed.

All executable addresses apply only to `SOVIET64.exe` SHA-256
`EC05BB6257DA31CFCAEC639C8462683EE7BCF26158E0751A29A2D48025169522`.

## Requirements reconciliation

- In-plan: a native default-collapsed expand/collapse trigger appended to the factory
  panel; expansion reserves body space in the native top-down flow and never floats over
  vanilla content.
- In-plan: a larger chart below the existing factory content.
- In-plan: player selection of output resources, input resources, workers, and
  productivity factor on one overlaid graph.
- In-plan: distinct game-themed series colours and a legend.
- In-plan: preserve the warm paper field, coral title treatment, maroon hierarchy and
  traces, near-black data, restrained gray marks, and industrial-instrument character.
- In-plan: honest handling of unlike units; raw mixed-unit overlay is rejected.
- In-plan: absolute real-unit axes for one series or unit-homogeneous selections;
  normalization is only the mixed-unit fallback.
- In-plan: render history for all daily metrics rather than only primary output.
- In-plan: a longer history window than the compact chart's 32 days.
- In-plan: expose unverified continuity at epoch seams rather than silently joining it.
- In-plan: read-only native click observation with plugin-local edge detection and an
  interaction-only fault domain.
- Deferred behind a runtime probe: independent per-series hitboxes.
- Fallback, requiring owner approval if the probe fails: fixed legend plus one
  `Series` cycle button. This must not silently replace the multi-select requirement.

## Recommendation

Build a 96-day expanded chart over a per-factory daily-frame history. Select the axis
mode from the units of the current selection:

1. One series, or several series with the same unit key: show absolute values on one
   shared axis labelled with that unit.
2. Mixed unit keys: normalize each series to an explicit denominator and use a shared
   `Relative scale` axis. Show every real value and denominator in the legend.

Unit keys include the temporal basis. `workers` and `vehicles/day` are not homogeneous
just because both are counts. Resource quantities currently persist as
`recipe rate * factor * tick scale`; existing rows do not contain the factor-free daily
integral needed to claim theoretical capacity. In mixed mode, resource in/out uses its
retained 96-day observed peak, workers uses required workers, and productivity uses
factor `1.0`. Calling a resource peak `capacity` would be false.

All available series are selectable, with at most six visible initially. Default to
primary output, workers, and productivity. At 96 points this caps one panel at 570
native segment calls rather than the 3,230 calls possible with all 34 series visible.
Raise the cap only after profiling.

## A. Interaction feasibility

### Proven pieces

- Factory builder: RVA `0x799510`, post-hooked on the render thread.
- Window bottom: `window+0x250`. The game writes it at RVA `0x79DD87`.
- Factory building: `window+0x240`.
- Hidden flag: `window+0x01`.
- DPI: executable RVA `0x992088`.
- The depletion plugin proves `window+0x250` growth on the mine panel, which has a
  different builder and type. Factory-panel growth is not yet runtime-proven: the
  committed compact chart is a non-growing side overlay.
- Native mouse object: executable RVA `0xA54B90`.
- Native click byte: executable RVA `0xA54E91`.
- `C3D_INPUT::GetMouseSolid` import: IAT RVA `0x86C868`.
- `C3D_PANEL2D::Collision` import: IAT RVA `0x86C850`.
- Shared panel: executable RVA `0x9BE060`.
- Deposits already proves multiple plugin-owned native hitboxes, hover, click, and
  selected state on the minimap.

`GetMouseSolid` has the verified MSVC hidden-return ABI:

```cpp
typedef void* (*GetMouseSolid)(void* input, void* resultVector3);
typedef bool (*PanelCollision)(void* panel, void* vector3,
                               float halfWidth, float halfHeight);
```

Calling `GetMouseSolid` without the `RDX` result buffer previously caused a near-null
write. The full chart must reuse the proven ABI and resolve both imports by decorated
symbol.

### Proposed interaction

1. Initialize every factory as collapsed and append one full-width `Show chart` row at
   the original `window+0x250`.
2. Hit-test it in the existing factory post-hook using DPI-scaled native collision.
3. Treat executable byte `0xA54E91` as read-only. Keep its previous value in
   plugin-owned render-thread state and act only on a zero-to-nonzero rising edge. Never
   clear or consume the game byte; vanilla controls need the same event.
4. Key expansion and selection state by `(loadState, logicalId, generation)`, never by
   the raw `window*`.
5. When collapsed, advance the bottom by the trigger row only.
6. When expanded, advance it by trigger, chart, legend, controls, and padding.
7. Before each hitbox, atomically set that hitbox's shared panel rectangle and call
   `Collision`; it reads transient panel state, so no rectangle can be reused implicitly.
8. Put all interaction-only native calls and transient panel writes in their own SEH
   fault domain. A fault disables interaction for the session but leaves the expanded
   chart rendered and the compact chart intact.
9. Draw and hit-test individual legend toggles only after the probe below passes.

### Required probe

Before building the chart, append three harmless adjacent toggle hitboxes and verify:

- one physical click produces exactly one state change;
- measure how many times builder RVA `0x799510` runs per frame for each visible window;
  size the rising-edge latch from that evidence rather than assuming once-per-frame;
- each hitbox is independent at 100%, 125%, and 150% UI scale;
- reopen, pause, multiple factory windows, and overlapping windows do not misroute input;
- factory `window+0x250` growth works at all before relying on it, then verify a
  chart-sized expansion remains visible and scrollable at minimum supported height;
- each probe performs SetRect immediately followed by Collision, and later panel users
  re-own shared panel state so no rectangle or hover state leaks;
- an injected interaction fault disables only interaction and leaves both charts drawn;
- no simulation/reporter thread touches interaction state.

If this fails, stop and review the single-cycle-button fallback with the owner.

## B. Scale and visual language

### Unit-driven axis mode

Each selectable series carries a semantic unit key. Axis selection is deterministic:

- one series: absolute values on its real-unit axis;
- multiple series with one common unit key: one absolute shared axis whose maximum is
  the maximum real value across the entire selected set;
- multiple unit keys: normalized relative axis with per-series legend scales;
- unknown unit: absolute raw values only when selected alone; otherwise mixed mode and
  an explicit `unit unknown` legend warning.

Absolute mode uses the maximum real value across all selected homogeneous series over
the retained 96-day history, even while displaying the 32-day range. Switching 32/96
therefore does not move identical points vertically. An all-zero set uses an internal
axis maximum of one while labelling the real maximum as zero.

Daily resource output/input unit keys are:

| Resource kind | Axis label |
| --- | --- |
| ordinary material | `t/day` |
| water or sewage | `m3/day` |
| electricity | `MWh/day` |
| heat | `GJ/day` |
| count-class resource production, including worker, vehicle, or train descriptors | `units/day` |
| workers | `Workers` |
| productivity factor | `%` |

Thus clothes output and fabric input share an absolute `t/day` axis. Workers and
productivity trigger mixed mode. `MWh/day` and `GJ/day` remain different native units;
the chart does not silently convert them.

Absolute mode never scales each series independently. If clothes peaks at `1.02 t/day`
and fabric peaks at `2.04 t/day`, the one shared axis is at least `0..2.04 t/day`; the
clothes line remains visibly half the fabric line. This preserves the relationship the
player selected the overlay to compare.

Mixed-mode edge cases are explicit:

- tonnes/day plus workers: normalize;
- tonnes/day plus productivity percent: normalize;
- tonnes/day plus cubic-metres/day: normalize;
- two mass outputs plus one mass input: absolute shared `t/day` axis.

In mixed mode every selected series maps its denominator to 100. The legend preserves
the real value and scale, for example:

```text
[swatch] Clothes out   0.84/day   peak 1.02
[swatch] Fabric in     1.68/day   peak 2.04
[swatch] Workers       72          required 80
[swatch] Productivity  74%         reference 100%
```

An all-zero resource stays on the zero baseline and says `no nonzero value`. Values
above their denominator are not silently clamped; the chart adds labelled headroom.
The 96-day denominator remains fixed when showing 32 days so range switching does not
move identical points vertically.

Visual direction:

- warm paper chart field and restrained rules;
- coral section/title treatment consistent with the vanilla title bar;
- maroon hierarchy and primary traces, near-black data, and restrained gray marks;
- outputs use solid resource colours;
- inputs use the matching resource family with a dashed treatment;
- workers use charcoal;
- productivity uses ochre/gold;
- deterministic colour assignment from sorted series keys;
- native `ARIAL17` at executable pointer global `0x994208` for axes and legend;
- no endpoint ornaments on connected interior segments.

The compact chart keeps its actual visible-window max/zero scale. Its small footprint
does not need to adopt the expanded chart's multi-series relative scale.

### Authoritative resource units

The installed game has a native unit discriminator at resource descriptor `+0x44`,
used by its own statistics formatter:

- `-1`: worker/count;
- `-2`: electricity/MWh;
- `-3`: vehicle/count;
- `-4`: train/count;
- `-5`: heat/GJ;
- ordinary descriptor: mass/tonnes, except native `water` and `usagewater` identities,
  which use volume/cubic metres. `usagewater` is the game's canonical sewage/used-water
  resource name.

Oil, fuel, alcohol, bitumen, and liquid fertilizer remain mass in tonnes. Transport
class alone is not a unit: oil transport does not imply volume. The native formatter
branches on this discriminator at RVA `0x7C4ED9`; native water/sewage identity handling
is at RVA `0x7C4D9D`. GLM-1 independently confirmed all five sentinels, the formatter
branch, and water/usagewater pointer-identity routing against the installed binary.

The `-1` worker/count descriptor is a resource unit classification. If it appears in a
recipe `out` or `in` flow, label that integrated daily quantity `units/day`. The separate
factory staffing series is a daily average state labelled `Workers`, never `/day`.

Resolve `UnitKind` while reading each recipe descriptor on the simulation thread and
publish the enum with the immutable daily frame. Do not dereference resource descriptors
on the render thread. Keep flow (`t/day`) distinct from stock (`t`) in the unit key.

Mod resources need an explicit unit contract. The current resource API exposes names
and indices but not template or unit. Extend it with `unitKind` or template inheritance,
plus an explicit override for exceptions. Until then, an unclassified mod resource is
`unknown`; never assume tonnes.

There is also a prerequisite identity bug beyond base vector slot 56: the live resources
plugin can assign mod resources to slots 57-62 while `kM1ResourceNames` interprets those
indices as standalone/reserved script fields. Standalone `waste_mixed` and
`service_material` are not in that contiguous vector. The full model must resolve stable
descriptor names/units from the actual recipe resource pointer and reject or migrate any
persisted row known to have been misnamed. Numeric index alone is not a safe series key.

## C. Render-model extension

Do not multiply the current `RenderSeries` array. Its 64 slots are sized for one primary
output per factory and would require up to 2,176 independent series.

Use one sparse daily frame per factory. Unit metadata is part of the immutable resource
value contract, not an inference performed while drawing:

```text
FactoryHistoryKey = (loadState, logicalId, generation)
SeriesDescriptor = direction + stableResourceKey + UnitKind
ResourceValue = descriptorSlot + quantity
SparseValues = count + recipeLocalValues[16] ResourceValue
DailyFrame = date + sourceEpoch + outputs SparseValues
             + inputs SparseValues + workers + workersNeeded + factor
FactoryHistory = SeriesDescriptor[34] + DailyFrame[96]
SeriesKey = (output|input|workers|factor, stableResourceKey)
```

Publish the descriptor table and frames as one coherent versioned snapshot. This avoids
repeating names and units in every day while guaranteeing every frame value resolves to
simulation-owned `UnitKind` metadata without render-thread game reads.

The 16 cells are fixed-capacity sparse recipe-local cells, not a 16-entry global resource
index array. Each cell carries a `descriptorSlot` into the same factory history's
immutable descriptor table. On live publication, the actual recipe resource descriptor
identity/name resolves or creates that slot. On JSONL seed, the direction plus resource
name resolves the same slot. `SeriesKey` is reconstructed from the descriptor, so global
index 34, mod slots 57-62, and standalone resources do not index either 16-cell array.

Direction is part of `SeriesKey`; the same resource may occur on both sides. Store chart
quantities as floats while collection and JSONL retain doubles. Plot X from
`year * 365 + day`, not sample index, and do not connect across missing dates or
generation seams.

`FactoryHistoryKey` intentionally follows the existing sidecar identity across loads,
but that does not prove physical continuity. Preserve each frame's source epoch. When
adjacent retained frames come from different epochs, do not draw the bridging segment
and render a visible `continuity unverified` seam marker. This exposes the canonical
sidecar limitation: an unobserved demolish and identical rebuild on one footprint can
retain the same ID and generation across sessions. This behavior is required by
`M0_5_DECISIONS.md` lines 92-98 under `Identity: sidecar logical ID`: the canonical text
directly says the epoch boundary records unverified continuity and the viewer must expose
that uncertainty.

The collector already has all fields in each closed `M1Bucket`, and JSONL already stores
all outputs, inputs, workers, workers-needed, factor, ticks, and partial state. No schema
migration is required. The widened bounded parser must:

- parse every member of `out` and `in`, including empty objects;
- parse workers, workers-needed, factor, ticks, and partial;
- accept existing LF and CRLF rows;
- reject partial, future, malformed, truncated, overlong, non-finite, and negative rows;
- ignore unknown top-level fields;
- retain a syntactically valid, bounded resource name that lacks unit metadata as a
  stable resource key with `UnitKind::unknown`; reject only an invalid/unbounded identity
  or a frame that exceeds fixed resource capacity;
- reject a duplicate resource key within one `out` object or within one `in` object;
  the same resource appearing once in each direction is legal and creates two series;
- choose duplicate dates as atomic whole `DailyFrame` rows: greatest ticks wins, then
  lexicographically latest epoch, then highest file-local line number. A live complete
  row wins the same date regardless of persisted precedence. Never choose output, input,
  workers, or factor independently from different winners.

No JSON schema migration is required for valid existing rows. Known rows affected by the
slot-57-62 resource-identity collision are not valid compatibility fixtures: reject them
with a counted diagnostic unless an explicit offline migration can resolve the original
descriptor identity. All other valid historical rows must load unchanged.

Preserve thread ownership:

- simulation: sample, accumulate, close days, and publish live immutable frames;
- reporter: enumerate and parse files into bounded seed batches;
- simulation: consume and merge seed batches;
- render: stable snapshot reads and drawing only.

No filesystem I/O, heap allocation, lock, or game-pointer traversal belongs in render.
Keep the existing 512-lines-per-pump and 64-file fail-closed archive limits. Set a hard
10 MiB incremental memory budget for 64 factories and all history copies.

## D. Window

- Retain 96 complete daily frames per factory.
- Compact sparkline continues to display the newest 32.
- Expanded chart defaults to 96 and offers `32d` / `96d` range controls.
- Do not add aggregation until 96-point rendering and interaction are profiled.
- Do not jump directly to 365 days; it multiplies storage and native calls before the
  six-series budget is proven.

## Runtime and performance gates

- Reuse the proven RVA `0x309890` segment command, render-time volatile-global gate,
  render-thread ownership, and graph-only SEH disable.
- Add a separate interaction-enabled state and interaction-only SEH. Interaction failure
  must not change graph-enabled or render-enabled state.
- Preserve exact executable/prologue checks and decorated import resolution.
- Benchmark 1, 3, and 6 selected 96-day series with plugin-side QPC timing. With three
  expanded factory windows, six visible series each, require added chart CPU time at or
  below 1.0 ms at p95 and 2.0 ms at p99 on the owner test machine before raising the cap.
- Verify no gaps except real missing calendar days and no panel-state leak with three
  simultaneous factory windows.
- Verify deterministic series ordering: outputs by `stableResourceKey`, inputs by
  `stableResourceKey`, workers, then productivity.
- Verify one-series and homogeneous-unit selections use absolute labelled axes.
- Verify heterogeneous selections use relative mode and retain real values/scales in
  the legend.
- Verify mass, water, electricity, heat, count-flow, workers, factor, and unknown unit
  classification, including mod resources occupying vector slots 57-62.
- Verify valid old JSONL rows load unchanged, known slot-collision rows reject with a
  diagnostic, and live rows win the same date.
- Verify duplicate-date selection cannot create a frame from fields in two rows.
- Verify an epoch change creates a visible unverified-continuity seam and no connecting
  segment, even when logical ID and generation match.
- Verify the native click byte is never written, each hitbox uses SetRect+Collision, and
  one rising edge cannot toggle twice under the measured builder call frequency.

## Implementation slices after approval

1. Interaction probe only: measure builder calls, prove factory `+0x250` growth, exercise
   three inert atomic SetRect+Collision hitboxes, read-only rising-edge latch,
   interaction-only SEH, and shared-panel restoration. Test at 1280x720 and 1920x1080,
   UI scales 100%, 125%, and 150%, with one and three simultaneous factory windows. The
   expanded body must remain reachable without covering vanilla content. No chart model.
2. Daily-frame model and bounded legacy-row parser with atomic duplicate resolution and
   epoch-seam tests.
3. Unit classifier and axis selector: authoritative base/mod UnitKind publication,
   homogeneous absolute shared-maximum mode, and mixed relative mode.
4. Read-only expanded chart with fixed default series, continuity markers, and 32/96
   range.
5. Multi-select legend after the hitbox probe passes.
6. Profile, tune palette/labels, then consider raising visible-series or history limits.
