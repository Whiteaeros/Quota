# Electricity Unit Calibration Probe Spec

## Purpose

Calibrate the native type-9 electricity fields without modifying simulation state:

- `record+0xB0`: instantaneous wattage shown by native script/UI
- `record+0xA8`: accepted-consumption accumulator
- `record+0x8C`: configured maximum demand
- `building+0x1100`: offered amount snapshot, logged only as a control

Use a vanilla `fabric_factory`; its configured process-electricity value `0.18` is the cross-check anchor.

## Safety

The probe is read-only. Hooks may copy register/memory values into a preallocated ring buffer only. No allocation, I/O, locks, game calls, or writes to game-owned memory are allowed on a simulation thread. Flush the ring buffer from the existing telemetry thread.

Reject a sample unless the building pointer, storage range, type-9 record, and all floats pass the collector's normal structural/finite-value guards.

## Type-9 Lookup

For the target building, scan `[building+0x970, building+0x978)` with stride `0xE0`, bounded to 16 records. Select the unique record whose `int32` at `+0x90` is `9`.

Resolve:

- `available = *(*(float **)(record+0x00) + 2)` (first resource entry `+8`)
- `service = *(*(float **)(record+0x00) + 3)` (first resource entry `+0xC`)
- `accepted_accum = *(float *)(record+0xA8)`
- `configured_max = *(float *)(record+0x8C)`
- `instant_wattage = *(float *)(record+0xB0)`
- `offered_snapshot = *(float *)(building+0x1100)`

## Samples

Capture 8-16 consecutive simulation updates in each state:

1. Powered, zero workers, production stopped.
2. Powered, stable worker count, production factor near `1.0`.
3. Same worker count with production input removed, so process production stops while worker lighting/living demand remains.
4. Optional control: disconnected/unpowered for two updates.

Do not mix worker-count, production-factor, or power-service transitions inside a calibration window.

## Per-Update Record

Log at a stable boundary immediately before and after the target building's accepted-consumption work. `FUN_1401bd4c0` (RVA `0x1BD4C0`) is the proven utility-load boundary. If process transactions occur outside that call, also bracket target-building calls to `FUN_14017a740` (RVA `0x17A740`).

Log:

- monotonically increasing probe sequence
- simulation tick/frame identifier if already available
- high-resolution host timestamp
- building stable ID and pointer
- storage record pointer/index
- boundary tag: `bd4c0_enter`, `bd4c0_exit`, `17a740_enter`, or `17a740_exit`
- `available`, `service`, `accepted_accum`, `configured_max`, `instant_wattage`, `offered_snapshot`
- `building+0xDDC` final production factor
- ordinary worker count and required-worker ceiling
- the exact `PowerTime`/simulation delta used by the bracketed update, if already available without calling into the game

For each bracket, compute offline:

```text
accepted_delta = accepted_accum_exit - accepted_accum_enter
available_delta = available_enter - available_exit
```

Both deltas must be nonnegative within float tolerance. For a closed bracket with no intervening reset, they should agree for electricity accepted by that path.

## Calibration Tests

For each stable window, compare:

```text
sum_accepted = sum(accepted_delta)
mean_wattage = mean(instant_wattage)
candidate_integral = mean_wattage * sum(simulation_delta)
scale = sum_accepted / candidate_integral
```

Interpretation:

- `scale ~= 1`: `+0xB0` and `+0xA8` use a direct power/time integral, likely MW and MWh-equivalent game time.
- Stable power-of-10 or time-unit scale: apply that single conversion only after reproducing it in at least two windows.
- Non-stable scale: the chosen boundaries missed accumulator writes/resets; do not publish units.

Cross-check `fabric_factory`:

- `configured_max` must remain constant across the stable windows.
- Removing process input while retaining workers should reduce `instant_wattage` by the process component while preserving worker lighting/living demand.
- At full production, the process-only difference should be consistent with configured process-electricity `0.18` after applying the parser/runtime time factor.
- The unpowered control should produce zero accepted deltas. Treat nonzero `offered_snapshot` as availability bookkeeping, not consumption.

## Acceptance Gate

Publish units only if all conditions hold:

- At least two powered stable windows reproduce the same conversion scale within 1%.
- Summed `+0xA8` deltas agree with available-amount depletion within 1% for closed brackets.
- The stopped-process subtraction is directionally and numerically consistent with the `0.18` anchor.
- The unpowered control has zero accepted consumption within float tolerance.
- No accumulator reset occurs inside an accepted bracket.

Until this gate passes, expose native values as `electric_wattage_raw` and `electric_consumption_raw`, not MW/MWh.
