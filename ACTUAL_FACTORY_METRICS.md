# Actual factory metrics contract

All executable addresses in this note apply only to `SOVIET64.exe` SHA-256
`EC05BB6257DA31CFCAEC639C8462683EE7BCF26158E0751A29A2D48025169522`.

## Requirements reconciliation

- In-plan: replace factor-derived input estimates with native accepted transactions.
- In-plan: retain independently observed on-site input stock.
- In-plan: show accepted flow and input stock in two separate chart sections.
- In-plan: graph worker utilization and production factor as primary diagnostic traces.
- In-plan: use plugin-owned date presets and start/end filtering modeled on the native
  Economy and Population panels.
- In-plan: use a fixed `0..100%` axis only for semantically normalized percentage data.
- Deferred: accepted water flow, until the special transaction lane is mapped and
  validated. Unknown is not zero.
- Rejected: relabeling legacy `in` or `out` values as actual. They remain estimates.
- Rejected: calling the native historical-period controller against the game object; it
  mutates the Economy/Population global date selection.

## Proven data semantics

Legacy `out` and `in` values are modeled:

```text
recipe rate * building+0xDDC final factor * PowerTime / 60
```

The accepted-transaction shadow probe patches the two type-6 factory-tick calls to the
native apply routine:

- first accepted batch: call site RVA `0x1D220E`;
- residual accepted batch: call site RVA `0x1D23AC`;
- native apply routine: RVA `0x17A740`;
- building attribution: nonvolatile `R15` at both call sites.

The ordinary summary lane is a vector at summary `+0x08/+0x10/+0x18`, stride `0x28`.
Each record carries signed amount at `+0x00` and resource pointer at `+0x08`. Negative
amounts are accepted consumption; positive amounts are accepted production. Both native
passes are additive and must be retained.

Runtime canaries completed with more than 100,000 ordinary records, zero invalid frames,
repeated collector health passes, and clean shutdown. One fabric-factory accepted batch
contained independent native records for fabric output, grain, chemicals, and
electricity. Their quantities retain fixed recipe ratios because the factory consumes a
stoichiometric recipe; equal percentage trajectories do not imply estimated data.

## On-site stock

Input stock is an independent state measurement from the factory storage vectors:

```text
building +0x970/+0x978/+0x980  storage vector, stride 0xE0
storage  +0x00/+0x08/+0x10    resource-entry vector, stride 0x10
entry    +0x00                 resource pointer
entry    +0x08                 current amount
```

The scan is fail-closed at 16 storage records, 64 entries per storage, and 128 total
entries. A recipe resource is admitted only with exactly one matching local entry.
Runtime evidence showed grain deliveries/depletion, chemical depletion and replenishment,
and independently changing electricity stock. Water was not present in the ordinary
storage vector and remains unavailable pending special-lane reverse engineering.

Daily stock is the arithmetic mean of valid observations for that day. It is a stock
quantity (`t`, `m3`, `MWh`), never a daily flow.

## Persistence

Schema 5 keeps provenance-separated maps while the parser retains schema 1, 3, and 4 support:

```json
{
  "out": {},
  "in": {},
  "accepted_out": {},
  "accepted_in": {},
  "stock_in": {},
  "stock_out": {},
  "stock_out_capacity": {},
  "power_availability": 100,
  "aux_electricity": 3.75
}
```

`out` and `in` preserve legacy estimates. `accepted_out` and `accepted_in` are native
applied flow totals. `stock_in` is daily average on-site stock. A missing accepted or
stock signal is unknown and must not be emitted as a measured zero. `stock_out` is the
daily average of the same bounded on-site storage scan matched against production recipes.
`stock_out_capacity` is the matched storage record's native capacity at `+0x8C` and
provides the denominator for a `>=95%` near-full warning. The graph remains magnified to
its observed range and labels that range as `0-X of capacity`.

`power_availability` is the percentage of valid guarded `**(float**)(building+0x10E8)`
observations at or above `0.1`. Missing pointer-chain evidence is `-1`/unknown, never an
outage. The panel summarizes interruptions over the selected period instead of graphing
electricity stock.

`aux_electricity` is a reserved schema-5 compatibility field and remains `-1`/unknown.
Worker-based electricity is not an ordinary transaction: planned raw probe telemetry comes from
the unique type-9 storage record (`+0xA8` consumed accumulator, `+0xB0` instantaneous
wattage, `+0x8C` configured maximum). Those values remain user-hidden until the unit
calibration gate passes.

## Detailed panel

The detailed panel uses two synchronized sections:

1. `Throughput`: accepted production and consumption flow only.
2. `Output storage`: independently observed finished-goods stock only.
3. `Input storage`: independently observed on-site stock only.

Worker utilization and production factor appear as diagnostic history rows on a shared
fixed `0`, `50`, `100%` scale. All sections share one plugin-owned date range. Throughput
uses recipe-capacity percentages; when every retained resource trajectory is coincident,
the panel collapses them into one `Accepted recipe flow` trace labeled with its resource
count instead of repeating the same signal. Non-coincident flow remains one row per
resource. Stock uses one row per resource, labels its current value and observed scale
maximum, and preserves the resource's native unit. Raw unlike units are never overlaid.

Date controls reproduce the native information architecture without sharing its state:
`This month`, `Last month`, `This year`, `Last year`, `Custom`, and `All`, followed by
inclusive start/end dates. The plugin filters its own retained frames and does not call
the global controller at RVA `0x35F340` or its mutating preset/range helpers. The layout
follows the native Economy screen: one preset strip, always-visible Start/End date fields,
and separate Month/Year minus-plus controls for both inclusive endpoints. `Custom` starts
at the retained first/last frame, adjustments are bounded to retained history, and `All`
means all currently retained frames.
