# M0.5 discovery decisions

All addresses apply to the installed `SOVIET64.exe` with SHA-256
`EC05BB6257DA31CFCAEC639C8462683EE7BCF26158E0751A29A2D48025169522`.
They remain runtime probes until the M0.5 copied-save test passes.

## Dispatcher

RVA `0x139A80` is a one-argument game-object member called once per simulation
tick. It internally enumerates `Building**` at `game+0x11B08..game+0x11B10`.
M0 runtime 2 verified a stable 389-entry vector, 11 type-6 factories, no faults,
and one simulation thread.

## Read technique

Technique B is locked. Opcode handlers are inlined cases in the interpreter's
178 KB switch at RVA `0x59F120`, not callable functions. Struct offsets come
from the exact opcode case bodies rather than panel guesswork.

## Calendar

Read the fixed 365-day calendar directly:

- day of year: `exe+0x9D54A0`, signed int, valid `0..364`
- year: `exe+0x9D54A4`, signed int

Convert day/month locally. Do not call the VM or native conversion helpers.

## Factory fields

- building type: `(*(building+0x318))+0x360`; factory is type 6
- completion: `building+0x604`, float
- current constrained productivity factor: `building+0xDDC`, float `0..1`
- primary workers: pointer-vector size at `building+0xBC0..0xBC8`
- workers needed: `typeDesc+0x80C`, int
- consumption recipes: vector at `typeDesc+0x688`
- production recipes: vector at `typeDesc+0x6B8`
- recipe entry: `{resource pointer, float rate, padding}`, size `0x10`
- global resource records: vector at `exe+0x9E11C0`, record size `0x340`
- canonical definition key: inline narrow name at `typeDesc+0x000`
- serialized definition-name cross-check: inline narrow name at `building+0x004`
- descriptor vector: `exe+0x9E6A30`, descriptor stride `0xBE8`

Recipe rates are full-staff nominal per-workday values. Runtime rates are the
recipe rates multiplied by the type-6 productivity factor. Clothing factories
are type 6 with production resource 34 (`clothes`) and consumption resource 29
(`fabric`), not a subtype.

The primary workers vector is `building+0xBC0..0xBC8`; the secondary/professor
vector is `building+0xBD8..0xBE0`. Rows store the canonical definition name as
`def` (for example `clothing_factory`). Descriptor index is diagnostic only and
must not be used as a persistent join key.

## M1 time base

Lift the author's proven depletion integration rather than re-derive it:

- timer object: `exe+0x9D4EE0`
- `PowerTime` argument: float at `exe+0x909B14` (`0.001`)
- production period: float at `exe+0x90AA90` (`60.0`)
- `step = PowerTime(timer, timerStep, false, false)`
- factory resource rate = nominal recipe rate multiplied by `building+0xDDC`
- per-tick quantity = `step / productionPeriod * resourceRate`

Factory `building+0xDE4` is aggregate, not a per-resource accumulator, and is
not an output source. M1-V reconciliation against the save's
`$Resources_Produced` is the mandatory empirical time-base proof.

Before reverse engineering a mechanism, inspect the loader author's docs and
implementation and lift an existing proven path when one exists.

## Identity

The script tag is an inline `wchar_t[64]` at `building+0x1288`, serialized with
the building. It is shared with scenario scripts; unconditional plugin GUID
stamping can break mission logic and is rejected as the default.

Use a sidecar logical ID keyed by save lineage and native serialization index
(`building+0x00`), validated on every observation with:

- type
- quantized X/Z at `building+0x3A0/+0x3A8`
- recipe signature
- completion/lifecycle transitions

The vector ordinal is only a lookup aid. A generation change creates a new
logical ID. Position is validation evidence, never identity by itself. Native
tag stamping remains a future explicit opt-in for scenario-free copied saves.
Static load processing rewrites `building+0x00` from the current vector ordinal,
so it is not an independent game-assigned immutable ID.

Known sidecar limitation: if the game is closed, a completed factory is
demolished, and an identical factory is rebuilt on the same footprint before
the plugin next observes the save, every available fingerprint can match and
the histories can splice. `ticks` cannot prove that replacement after the fact.
The epoch boundary records that continuity is unverified; the viewer must expose
that uncertainty rather than silently claim proof. An observed demolition or
construction transition while the plugin is running still creates a generation.

Native-tag mode is shelved by owner direction. The residual sidecar splice case
does not justify writing to saves. Keep the static tag research as a dormant
option only; do not implement or test tag writes. Read-only sidecar identity is
the sole active design and preserves clean uninstallability.

## Platform constraints

Production history is the first vertical slice of a broader graphing platform:

- entity/metric sampling definitions are declarative registrations
- identity and epoch handling are entity-general
- JSONL values are metric/resource-name keyed
- the viewer is a generic series-agnostic charting shell
- uninstall removes only the plugin DLL and its sidecar files

Clothes and fabric may appear in the first registration and fixture assertions,
but never as structural assumptions in collection, storage, or viewing layers.

## Save context

`CreateFileW` is imported only by the executable. The engine imports
`CreateFileA` and `CreateFile2`; named-save loads also use CRT openers. The M0.5
trace must chain the loader's existing detours for the imports each module
actually has:

- executable: `CreateFileW`, `fopen`, `fopen_s`, `_wfopen`, `_wfopen_s`
- engine: `CreateFileA`, `CreateFile2`, `fopen`, `fopen_s`, `_wfopen`

File detours only publish bounded observations. The simulation thread owns
epoch changes. `saved_last`, failed opens, header-only enumeration, and isolated
resource-map access never select a context. Final sentinels remain gated on an
unfiltered copied-save trace.

## Remaining runtime gates

1. Prove calendar rollover.
2. Print plausible clothing-factory samples.
3. Prove serialization-index/fingerprint stability across same-save reload.
4. Trace load, save, Save As, autosave, and load-menu browsing to lock context
   sentinels and epoch transitions.

## SMOKETEST known answers

The owner confirmed the copied `99998 - SMOKETEST` inventory. M0.5 must find:

- exactly 2 buildings with nonzero current `clothes` output
- exactly 1 building with nonzero current `fabric` output
- exactly 0 buildings with nonzero current `coal` output
- 11 total type-6 buildings

The built coal processor is idle. A nonzero current coal rate means the probe is
reading a nominal recipe/capacity instead of actual constrained output. Idle
factories remain present in the schema with explicit zero output; absence and
zero are not interchangeable.

The two clothing factories must keep distinct logical IDs across same-save
reload. On the copied save, a controlled demolish/rebuild test must create a new
generation rather than splice history. An optional staffed/powered coal-processor
test should demonstrate a zero-to-nonzero transition.
