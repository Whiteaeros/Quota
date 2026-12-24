# Power and Heating Plant Reverse Engineering

All executable addresses in this note apply only to `SOVIET64.exe` SHA-256
`EC05BB6257DA31CFCAEC639C8462683EE7BCF26158E0751A29A2D48025169522`.

This is a static, read-only dossier for primary building type `17` (power plant)
and type `70` (heating plant). Ghidra names are synthetic. This note does not
authorize collector edits, a plugin build, or a game run.

## Requirements Reconciliation

- In-plan: identify normal-state panel routing for primary types `17` and `70`.
- In-plan: distinguish definition recipe data from realized generation data.
- In-plan: trace the power and heat network writers far enough to classify
  candidate runtime fields.
- In-plan: state offset, integration semantics, units, confidence, and missing
  evidence for each candidate.
- In-plan: register both outputs as demand-following and prevent low-output
  underperformance alerts without requested-demand telemetry.
- Deferred: runtime unit calibration, because this task permits no game run.
- Rejected: deriving realized output from `typeDesc+0x6B8`, source tank deltas,
  or unbounded connected-building traversal; each would overstate the evidence
  or violate the fixed-tick safety contract.

## 1. Normal Panel Routing

The shared open-window renderer dispatches normal panels by primary type at
`typeDesc+0x360`. Both types call the shared base panel and then factory panel
builder RVA `0x799510`:

```asm
exe+0x6EB126  CMP  ECX,0x11
exe+0x6EB129  JZ   exe+0x6EB13C
...
exe+0x6EB137  CMP  ECX,0x46
exe+0x6EB13A  JNZ  exe+0x6EB15A
exe+0x6EB13C  MOV  RDX,RSI             ; window
exe+0x6EB13F  MOV  RCX,RDI             ; game/UI owner
exe+0x6EB142  CALL exe+0x6F8BA0        ; shared base panel
exe+0x6EB147  MOV  RDX,RSI
exe+0x6EB14A  MOV  RCX,RDI
exe+0x6EB14D  CALL exe+0x799510        ; shared factory panel
exe+0x6EB155  JMP  exe+0x6EB522        ; shared EndDraw path
```

The builder reads its subject from `window+0x240`, rejects hidden windows through
`window+1`, and writes the final panel bottom to `window+0x250`. The existing
version-pinned post-hook and 21-byte entry signature in `stats_render.cpp` are
therefore also reached by normal-state type-17 and type-70 panels. No additional
panel hook is required solely for these two types.

This is not a universal routing claim. Before primary-type dispatch, common
state branches involving `building+0x604`, `building+0x5D0`, or
`building+0x1198` can select alternate builders. The shared factory hook will
not render an addition while vanilla uses one of those bypass paths.
The renderer-prefix evidence for these branches is retained in
`factory-panel-callers.txt`; they are not inferred from similarly shaped
simulation-admission checks.

Confidence: high for normal-state routing and builder association; high for the
existence of state-dependent bypasses.

## 2. `typeDesc+0x6B8` Is Not Realized Generation

`typeDesc+0x6B8/+0x6C0` is the begin/end pair for definition-side production
recipes. Each 16-byte recipe entry contains a resource pointer and nominal
rate. The shared panel enumerates this vector to describe outputs, and the
generic factory tick consumes the same metadata when advancing production.
The canonical layout and rate interpretation are recorded in
`M0_5_DECISIONS.md`; the retained generic-tick evidence is
`factory-tick-1d1e10.c`.

Type 17 invokes generic factory tick RVA `0x1D1E10` from its utility pass at RVA
`0x1B8EE0` before electricity distribution. Type 70 invokes the generic tick
from heating routine RVA `0x486AB0` before its bespoke network allocator. This
proves that recipes can feed each plant's local utility storage. It does not
turn a nominal recipe rate into accepted network output.

Do not report any of these as realized generation:

- the rate at `typeDesc+0x6B8`;
- `nominal_rate * factor * elapsed_time` without an accepted-output join;
- the source utility amount or its net delta, because production and network
  depletion can occur in the same pass;
- a configured storage maximum or offered-before-consumption snapshot.

Confidence: high.

## 3. Type-17 Electricity Path

The simulation dispatcher collects type-17 buildings into a utility pass, then
calls RVA `0x1B8EE0`. That function performs this sequence:

1. Advance generic production through RVA `0x1D1E10`.
2. Run local electricity availability/consumption handling at RVA `0x1BD4C0`.
3. Find type-9 utility records on eligible connected buildings.
4. Allocate electricity through RVA `0x1BDD40`.

RVA `0x1BDD40` bounds accepted transfer by demand/free capacity, network limits,
and source availability. For the source type-9 record it then performs:

```c
accepted = min(path_demand, source_available) * service_factor;
source_record->accepted_accum += accepted; // record+0xA8, RVA 0x1BE233
destination_amount += accepted;
source_available -= accepted;
```

The same source accumulator can also receive locally accepted electricity in
RVA `0x1BD4C0`. Therefore a boundary-safe delta of the unique type-9
`record+0xA8` is an integrated **accepted draw from that source**, including
accepted local use where applicable. It is demand/capacity throttled and is the
strongest static candidate for used plant output, but it is not proven to mean
grid export only.

| Field | Static meaning | Safe classification | Confidence |
|---|---|---|---|
| type-9 `record+0xA8` | additive accepted draw from source | accumulated raw accepted output/use; boundary delta required | high for writes, medium-high for plant-total interpretation |
| type-9 `record+0xB0` | native instantaneous wattage read by script and panel | raw instantaneous utility signal; generator writer/provenance unresolved | medium-high as native UI field, low as type-17 generation |
| type-9 `record+0x8C` | configured maximum | capacity/configuration, never realized output | high |
| `building+0x1100` | offered amount copied before consumption | instantaneous availability snapshot, never consumption/generation | high |

No retained writer proves that `record+0xB0` is type-17 generation rather than
another native utility statistic. It must not replace the accepted `+0xA8`
delta merely because the native panel labels it as wattage.

The canonical descriptor formatter evidence in
`STORAGE_HISTORY_RE_FOUNDATION.md` identifies sentinel `-2` as the MWh
**stock-display** unit. That does not close the physical scale of `+0xA8` or
`+0xB0`. Until `ELECTRICITY_UNIT_CALIBRATION_PROBE_SPEC.md` passes, expose them
only as raw values.

## 4. Type-70 Heating Path

Heating is a separate network pass. The dispatcher resets transient heating
fields, groups connected type-70/type-71/type-72 buildings, and calls:

- RVA `0x486740` for network preparation;
- RVA `0x486AB0` for type-70 production/distribution;
- RVA `0x4871C0` and `0x4876C0` for the other heating node types.

Before this pass, `building+0x107C` is reset to zero on admitted heating nodes:
RVA `0x13B44B` handles type `0x46`, RVA `0x13B74D` is the common tail reached
after the type `0x47` and `0x48` collection branches, and RVA `0x13B7A5` handles
other admitted heat-capable buildings. In particular, the type-`0x48` branch at
RVA `0x13B469` joins that common reset tail at RVA `0x13B715`; it does not bypass
the reset.
The allocator at RVA `0x487BE0` computes a bounded accepted amount from source
temperature/current state, recipient deficit, path state, elapsed simulation
time, and available electricity. On acceptance it performs:

```c
recipient->accepted_heat_rate += accepted / PowerTime; // building+0x107C
*source_heat_current -= accepted;                      // via building+0x1048
*recipient_heat_current += accepted;                   // via recipient+0x1048
```

Thus `building+0x107C` is a per-network-cycle accepted heat-rate accumulator on
each **recipient**, not a plant-local delivered-total field. Its dispatcher
reset and allocator add/write at RVAs `0x487F7B`/`0x487F83` are statically
proven. The type-70 source is not given the sum of recipient `+0x107C` values in
the traced routines.

This interpretation is scoped to building pointers admitted to the typed
heating dispatcher and allocator. A raw executable displacement search also
finds `+0x107C` on unrelated structures. RVA `0x3D7A10` uses it in camera state,
while the apparent RVA `0x55A173` write is to the large function's stack frame
`[RBP+0x107C]`, not a building pointer. Heating initializer RVA `0x488AA0`
separately zeros the actual building field. This dossier does not claim that an
untyped `+0x107C` reference is heat telemetry or that the value survives
lifecycle and initialization boundaries.

Other nearby fields are not substitutes:

| Field | Static role | Why it is not type-70 realized output |
|---|---|---|
| type-14 storage record | special heating tank/state | source amount changes include production and dispatch |
| `building+0x1048` pointee | current heat-network amount/state | net stock, not accepted output |
| `building+0x1050` pointee | heating service/temperature factor used by allocation | state/quality factor |
| `building+0x1060` pointee | heat capacity/scale used by cooling and allocation | capacity/configuration |
| `building+0x107C` | recipient accepted heat rate for the current network cycle | written on recipients, not summed onto source |
| `building+0x10B8` | reset then accumulated from connected heat nodes in preparation | topology/network aggregate, not accepted heat |

Summing recipient `+0x107C` could approximate network delivery only with a
separately validated, complete, duplicate-free source-to-recipient ownership
join. Performing connected-network traversal in a fixed collector tick would
also violate the bounded hot-path contract. No such plant-local metric is
authorized by this dossier.

The canonical descriptor formatter evidence in
`STORAGE_HISTORY_RE_FOUNDATION.md` identifies sentinel `-5` as the GJ
**stock-display** unit. The `+0x107C` division by `PowerTime` establishes rate
semantics inside the traced allocator, but no static constant trace closes its
display conversion to GJ/day. Keep the field raw until a dedicated calibration
gate exists.

Confidence: high for the recipient `+0x107C` reset/write semantics within the
typed heating pass; high that no plant-local accepted-total write exists in the
traced type-70 allocator; unknown for a safe type-70 plant-total field elsewhere.

## 5. Demand-Following Capacity Contract

Both registrations must use:

```text
capacity_model_out["eletric"] = "demand"  // native resource spelling
capacity_model_out["heat"]    = "demand"
```

The exact resource key must still come from canonical descriptor identity; the
comments above show expected native names, not permission to join by display
text.

Per `BOTTLENECK_DIAGNOSIS_SPEC.md`, the only honest denominator is:

```text
expected = integral(min(available_capacity(t), requested_demand(t)))
```

Current rows do not contain requested demand. Consequently:

- low power or heat output is not underperformance;
- nominal recipe output is not the denominator for utilization;
- no utilization, lost-output, capacity-gap, red-alert, ranking, or causal
  bottleneck claim may be emitted for these outputs;
- missing or unresolved runtime output remains `unknown`, not zero;
- raw observed output may be charted descriptively only, with no target line
  implying full nominal production should have occurred.

This classification is required even after a realized-output field is added.
Realized output alone does not supply requested demand.

## 6. Collector Handoff

No collector change is justified for heat by the current static evidence. For a
future power probe, reuse the existing fixed, fail-closed type-9 scan contract
and retain `record+0xA8` only through a validated reset/boundary procedure. Do
not widen the hot snapshot or add connected-network traversal for either plant.

Required future gates are:

1. Power: prove accumulator reset boundaries and separate local accepted use
   from exported delivery if the product requires grid export specifically.
2. Power: pass the existing `+0xA8/+0xB0` physical-unit calibration before
   naming MW/MWh.
3. Heat: identify a plant-local accepted-total writer or design an off-hot-path,
   complete network ownership join; do not infer one from source stock delta.
4. Heat: calibrate the accepted-rate scale before naming GJ/day.
5. Both: add requested-demand telemetry before enabling utilization or
   underperformance analysis.

## 7. Findings Summary

| Claim | Evidence | Confidence |
|---|---|---|
| normal type-17/type-70 panel builder | dispatch calls shared base then RVA `0x799510` | high |
| panel subject and bottom | `window+0x240`, final `window+0x250`; existing pinned hook | high |
| recipe vector | definition metadata at `typeDesc+0x6B8/+0x6C0` | high |
| type-17 accepted used output candidate | demand-bounded source type-9 `record+0xA8` increments at RVA `0x1BE233` | high write, medium-high interpretation |
| type-17 instantaneous generation | no generator-specific `record+0xB0` writer proven | unresolved |
| type-70 recipient accepted rate | resets at `0x13B44B`/`0x13B74D`/`0x13B7A5`, then additive writes at `0x487F7B`/`0x487F83` | high within traced pass |
| type-70 plant-local accepted total | absent from traced allocator; source tank delta is confounded | unavailable |
| capacity model | both are demand-following; no low-output alerts without requested demand | required semantic contract |

Static evidence artifacts are
`factory-panel-caller-tail.asm` (local disassembly scratch),
`factory-panel-callers.txt`, `factory-panel.c`, `building_dispatcher.c`,
`factory-tick-1d1e10.c`, `power-heat-routines.c`, `power-heat-callees.c`, and
`heat-107c-extra.c`. Canonical supporting evidence is in `M0_5_DECISIONS.md` and
`STORAGE_HISTORY_RE_FOUNDATION.md`; data-semantics authority remains
`BOTTLENECK_DIAGNOSIS_SPEC.md`.
