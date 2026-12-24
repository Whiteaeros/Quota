# Factory Electricity Reverse Engineering

All executable addresses in this note apply only to `SOVIET64.exe` SHA-256
`EC05BB6257DA31CFCAEC639C8462683EE7BCF26158E0751A29A2D48025169522`.

This dossier preserves the load-bearing static evidence behind factory electricity telemetry. Ghidra decompiler names are synthetic. Unit names remain intentionally raw pending `ELECTRICITY_UNIT_CALIBRATION_PROBE_SPEC.md`.

## Conclusions

| Field | Semantics | Confidence |
|---|---|---|
| type-9 `record+0x8C` | configured maximum demand | high |
| type-9 `record+0xA8` | accepted-consumption accumulator | high |
| type-9 `record+0xB0` | native instantaneous wattage exposed by script/UI | medium-high |
| `building+0x1100` | offered/available amount snapshot before consumption | high |
| `building+0x10E8` pointee | service/voltage factor | high |

`building+0x1100` must not be reported as consumption. Exact accepted consumption is represented by increments to type-9 `record+0xA8`. The native read-only current-wattage probe scans for type 9 and reads `record+0xB0`.

## Type-9 Pointer Initialization

RVA `0x1BC020` clears the utility fields, scans the storage vector at `building+0x970/+0x978` with stride `0xE0`, and selects `record+0x90 == 9`:

```c
*(uint64_t *)(building + 0x10e0) = 0;
*(uint64_t *)(building + 0x10e8) = 0;
*(uint64_t *)(building + 0x10f0) = 0;
*(uint64_t *)(building + 0x10f8) = 0;
*(uint32_t *)(building + 0x1100) = 0;

if (*(int *)(record + 0x90) == 9) {
    *(uint64_t *)(building + 0x10e0) = *(uint64_t *)record + 0x08;
    *(uint64_t *)(building + 0x10e8) = *(uint64_t *)record + 0x0c;
    *(uint64_t *)(building + 0x10f0) = record + 0xa8;
    *(uint64_t *)(building + 0x10f8) = record + 0x8c;
}
```

Thus `+0x10E0` and `+0x10E8` point into the first type-9 resource entry, while `+0x10F0` and `+0x10F8` point directly into the storage record.

## Offered Snapshot Versus Consumption

RVA `0x1BD4C0` first copies the currently offered amount into `building+0x1100`:

```c
float *available = *(float **)(building + 0x10e0);
float *service = *(float **)(building + 0x10e8);
*(float *)(building + 0x1100) = *available;
```

The same function later accepts a bounded load by decrementing available electricity and incrementing the accumulator reached through `building+0x10F0`:

```c
float accepted = requested;
if (*service * *available < requested)
    accepted = *service * *available;

*available -= accepted;
**(float **)(building + 0x10f0) += accepted;
```

The function uses `building+0x1100 / **(float **)(building+0x10F8)` only as an availability/status ratio. This proves that `+0x1100` is pre-consumption offered quantity, not consumed energy.

## Accepted Transaction Accumulation

The ordinary transaction apply routine at RVA `0x17A740` updates each accepted resource amount and, for consumption, accumulates the positive magnitude into storage `+0xA8`. The accumulator store is at RVA `0x17A996`:

```c
entry->amount += signed_transaction_amount;
if (signed_transaction_amount < 0.0f) {
    float accepted = -signed_transaction_amount;
    storage->accepted_accum += accepted; // storage + 0xA8
}
```

The power-distribution path at RVA `0x1BDD40` independently shows the same accounting invariant. After clamping transfer to destination capacity and source availability, it performs:

```c
accepted = min(transfer, source_available) * service;
source_record->accepted_accum += accepted; // record + 0xA8, RVA 0x1BE233
destination_amount += accepted;
source_available -= accepted;
```

Therefore boundary-safe deltas of `record+0xA8` are the authoritative integrated accepted-consumption signal. Polling without respecting accumulator reset boundaries is not sufficient.

## Native Wattage Exposure

The script helper at RVA `0x333190` scans the storage vector and returns `record+0xB0` for type 9:

```asm
140333200  IMUL  RAX,R9,0xE0
140333207  CMP   dword ptr [RAX+R10+0x90],0x9
140333210  JNZ   0x14033321C
140333212  MOVSS XMM0,dword ptr [RAX+R10+0xB0]
```

The native building panel at RVA `0x7039BF` reads the same field, divides it by configured maximum `+0x8C`, and clamps the ratio for display:

```asm
1407039BF  MOVSS XMM8,dword ptr [RDI+0xB0]
1407039CF  MOVSS XMM12,dword ptr [RDI+0x8C]
1407039D8  MOVAPS XMM0,XMM8
1407039DC  DIVSS XMM0,XMM12
1407039E9  MINSS XMM6,XMM0
```

These independent script and UI consumers support `record+0xB0` as the native instantaneous wattage field. Its physical unit is not asserted until runtime calibration passes.

## Worker-Factor Demand Construction

Parser function RVA `0x10E200` maps the misspelled native directives to adjacent definition fields:

| Definition offset | Directive |
|---|---|
| `+0x2234` | `$ELETRIC_CONSUMPTION_LIGHTING_WORKER_FACTOR` |
| `+0x2238` | `$ELETRIC_CONSUMPTION_LIGHTING_WORKER_FACTOR_ABLE_SERVE` |
| `+0x223C` | `$ELETRIC_CONSUMPTION_LIVING_WORKER_FACTOR` |
| `+0x2240` | `$ELETRIC_CONSUMPTION_LIVING_WORKER_FACTOR_ABLE_SERVE` |

Finalization near RVAs `0x11A134-0x11A1B9` multiplies living and lighting factors by worker counts and runtime constants, adds them to the electricity ceiling, and creates a storage record with type `9` near RVA `0x11A2E9`. These fields define demand capacity; they are not actual-consumption telemetry.

## Probe Contract

A safe current-wattage reader must:

1. Validate `building+0x970/+0x978` as an ordered storage range.
2. Scan at most 16 records with stride `0xE0`.
3. Require exactly one `record+0x90 == 9` match.
4. Read finite, nonnegative `record+0xB0` as `electric_wattage_raw`.
5. Keep `record+0xA8` as `electric_consumption_raw` unless sampled through the calibrated boundary procedure.
6. Never substitute `building+0x1100` for either signal.

See `ELECTRICITY_UNIT_CALIBRATION_PROBE_SPEC.md` for runtime unit calibration and acceptance gates.
