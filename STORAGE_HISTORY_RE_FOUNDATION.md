# Storage History Reverse-Engineering Foundation

All executable addresses in this note apply only to `SOVIET64.exe` SHA-256
`EC05BB6257DA31CFCAEC639C8462683EE7BCF26158E0751A29A2D48025169522`.

This is the static, read-only foundation for per-resource history on dedicated storage buildings. It defines classification, contents, capacity, resource identity, units, entity continuity, and fail-closed admission. It does not authorize collector changes or a game run.

## Requirements Reconciliation

- In-plan: identify dedicated storage buildings during the existing global building walk.
- In-plan: read every ordinary stored-resource quantity and its per-resource capacity, including multi-resource warehouses.
- In-plan: reuse the existing sidecar identity model with a storage-specific immutable signature.
- In-plan: bound every vector and fail closed on invalid or over-cap data.
- In-plan: separate dedicated storage history from a factory's own input/output stock.
- In-plan: sample once after each completed building-dispatch update and aggregate quantity and capacity as time-weighted stock-state means, never flows.
- In-plan: specify exact day-boundary, partial-day, invalid-coverage, reload, and reconfiguration seams.
- In-plan: define a fixed multi-resource sample and collector registration that shares generic infrastructure without widening factory records.
- In-plan: preserve all existing factory schema-1/3/4/5 rows and sidecar IDs; storage receives a separate tagged schema and archive namespace.
- Deferred: electricity, heat, water, and sewage utility records as ordinary storage-history series; their records have special semantics described below.
- Rejected: classifying a building as storage merely because `building+0x970` is nonempty.
- Rejected: using vector ordinal, storage ordinal, resource pointer, or numeric resource index as a persistent identity by itself.
- Rejected: truncating an oversized vector and presenting the first N entries as complete.
- Rejected: treating a missing resource entry as an observed zero.

## 1. Dedicated Storage Identification

### Authoritative predicate

The shipped script ABI declares `BUILDINGTYPE_STORAGE = 5` in `media_soviet/scripts/SOVIETInstructions.txt`. The native building dispatcher at RVA `0x139A80` independently uses the same primary type code:

```asm
14013DD0D  MOV  RAX,qword ptr [R8+0x318]
14013DD14  CMP  dword ptr [RAX+0x360],0x5
14013DD1B  JNZ  0x14013DD2D
14013DD1D  MOV  RDX,R8
14013DD20  MOV  RCX,RSI
14013DD23  CALL 0x1401CAD50
```

RVA `0x1CAD50` is the type-5 storage-building tick routine. The collector's exact classification predicate is therefore:

```text
building is readable
and type_desc = *(building + 0x318) is readable
and *(int32 *)(type_desc + 0x360) == 5
```

Confidence: high. The public script constant, dispatcher comparison, and dedicated tick call converge.

### Why storage-vector presence is not classification

`building+0x970` is a general local-storage vector used by factories, stations, residences, utility consumers, and other building types. Loose shipped definitions demonstrate this directly: cargo stations, residences, hotels, shops, factories, and fuel stations all declare storage directives without being `BUILDINGTYPE_STORAGE`.

Use primary type `5`, not:

- `storage_count > 0`;
- a particular `nStorageType` value;
- the presence of `$STORAGE`, `$STORAGE_IMPORT`, or `$STORAGE_SPECIAL` data;
- descriptor subtype `typeDesc+0x364`;
- a definition-name allowlist.

The installed loose CWC corpus includes type-5 warehouses (`magazyn*`), silos (`silos_*`, `DryBulkSilo*`), aggregate storage, refrigerated meat storage, and vehicle storage. This is illustrative asset evidence, not an exhaustive engine allowlist. Base and mod definitions may add more type-5 storage buildings.

### Lifecycle admission

Classification is independent of lifecycle. For history admission, also require:

```text
completion = *(float *)(building + 0x604)
demolished = *(uint8 *)(building + 0xEA8)

completion >= 0.9999
and demolished == false
```

An under-construction or demolished type-5 object remains a storage building, but its contents are not admitted as operational storage history. Lifecycle transitions split continuity as described below.

## 2. Local Storage Layout

The outer vector is shared with the factory-stock implementation:

```text
building+0x970  storage begin
building+0x978  storage end
building+0x980  storage capacity end
storage stride  0xE0
```

For `record = storage_begin + storage_index * 0xE0`:

| Offset | Type | Meaning | Confidence |
|---:|---|---|---|
| `+0x00/+0x08/+0x10` | pointer triple | resource-entry vector | high |
| `+0x18/+0x20/+0x28` | pointer triple | parallel balance/allocation vector | high |
| `+0x80` | `float` | increase/activity field; not current stock | high for layout, medium for name |
| `+0x84` | `uint8` | import flag | high |
| `+0x85` | `uint8` | export flag | high |
| `+0x88` | `int32` | demand type | high |
| `+0x8C` | `float` | raw storage capacity | high |
| `+0x90` | `int32` | storage/transport type | high |
| `+0x94` | `int32` | usage | high |

Each resource entry has stride `0x10`:

```text
entry+0x00  resource descriptor pointer
entry+0x08  current amount, float
entry+0x0C  record-specific auxiliary float/padding; not stock
```

Each allocation entry also has stride `0x10` and is parallel by resource-entry index:

```text
allocation+0x08  capacity share, float
allocation+0x0C  share-enabled flag/value, float
```

The behavior of share and flag is proven; those names are descriptive rather than recovered symbols.

Evidence converges from script opcode cases at RVAs `0x5BFF29`, `0x5C3470`, `0x5C39A0`, and `0x5C93E9`; the type-6 limiter at RVA `0x176070`; and the native resource-panel builder containing RVA `0x706AE0`.

## 3. Current Quantity and Capacity

### Current amount

For every admitted ordinary record and every resource entry:

```text
resource = *(resource_descriptor **)(entry + 0x00)
current  = *(float *)(entry + 0x08)
```

`current` must be finite and nonnegative. Do not reject a finite amount merely because it exceeds the computed capacity; overfill can be valid evidence and should remain visible.

Warehouses hold multiple resource entries. Enumerate the complete vector, including explicit zero-valued entries. Do not select an arbitrary first or primary resource.

### Per-resource capacity

The descriptor carries a coefficient for each storage type. For a valid storage type `t` and resource descriptor `r`:

```text
coefficient = *(float *)(r + 0xCC + t * 0x20)
base_capacity = *(float *)(record + 0x8C) * coefficient

if allocation[i].flag_at_0x0C > 0.5:
    effective_capacity = base_capacity * allocation[i].share_at_0x08
else:
    effective_capacity = base_capacity
```

The installed `0.5f` threshold is at RVA `0x909DF4`. The resource panel containing RVA `0x706AE0` independently computes `record+0x8C * descriptor[0xCC + storage_type*0x20]` and applies the aligned allocation share. The factory limiter at RVA `0x176070` uses the same effective-capacity behavior.

All factors and results must be finite and nonnegative. Raw `record+0x8C` is not itself the capacity of every resource in a mixed warehouse, and equal division by current entry count is not authoritative dynamic capacity. Script opcode 50017's equal-share result is a scripting convenience, not this capacity contract.

Capacity admission requires an allocation vector whose count exactly equals the resource-entry count. A missing, short, long, reordered, or unreadable allocation vector makes that record's per-resource capacities unknown. Because the requested history row contains quantity and capacity together, the initial feature should fail the complete sample closed rather than publish unmatched pairs.

### Duplicate resource descriptors

A modded type-5 building may contain the same resource in more than one storage record. Native full-building amount operations sum matching entry amounts, so a complete scan can establish a building-wide current total. Static evidence does not yet prove that capacities from duplicate records are always independent and additive.

The initial quantity-plus-capacity feature therefore requires exactly one matching entry per canonical resource identity across all admitted ordinary records. A duplicate resource makes that resource, and therefore the complete initial sample, unknown. Do not sum duplicate capacities speculatively. A later quantity-only metric may sum duplicate current amounts if it carries a distinct validity contract.

This does not block a normal multi-resource warehouse: many distinct resource descriptors in one record remain fully supported.

## 4. Storage Types and Special Records

The shipped transport/storage enum is defined in `media_soviet/scripts/SOVIETInstructions.txt:2362-2380`:

| Value | Native constant | Initial stock-history treatment |
|---:|---|---|
| `0` | `RESOURCE_TRANSPORT_COVERED` | ordinary, admit |
| `1` | `RESOURCE_TRANSPORT_OPEN` | ordinary, admit |
| `2` | `RESOURCE_TRANSPORT_GRAVEL` | ordinary, admit |
| `3` | `RESOURCE_TRANSPORT_OIL` | ordinary, admit |
| `4` | `RESOURCE_TRANSPORT_CEMENT` | ordinary, admit |
| `5` | `RESOURCE_TRANSPORT_COOLER` | ordinary, admit |
| `6` | `RESOURCE_TRANSPORT_LIVESTOCK` | ordinary, admit |
| `7` | `RESOURCE_TRANSPORT_PASSANGER` | count-like resource; admit only with valid descriptor unit |
| `8` | `RESOURCE_TRANSPORT_CONCRETE` | ordinary, admit |
| `9` | `RESOURCE_TRANSPORT_ELETRIC` | special electricity semantics; exclude |
| `10` | `RESOURCE_TRANSPORT_VEHICLES` | count-like resource; admit only with valid descriptor unit |
| `11` | `RESOURCE_TRANSPORT_GENERAL` | ordinary, admit |
| `12` | `RESOURCE_TRANSPORT_NUCLEAR1` | ordinary, admit |
| `13` | `RESOURCE_TRANSPORT_NUCLEAR2` | ordinary, admit |
| `14` | `RESOURCE_TRANSPORT_HEATING` | special heat semantics; exclude |
| `15` | `RESOURCE_TRANSPORT_WATER` | two-entry amount/quality semantics; exclude from generic lane |
| `16` | `RESOURCE_TRANSPORT_SEWAGE` | two-entry amount/quality semantics; exclude from generic lane |
| `17` | `RESOURCE_TRANSPORT_WASTE` | ordinary, admit |

Reject out-of-range values; `RESOURCE_TRANSPORT_NUM` is `18`.

Type 9 does not hold persistent cargo stock: `record+0xA8` is accepted-consumption accumulation and `record+0xB0` is native wattage. See `FACTORY_ELECTRICITY_RE.md`.

Type 15 water with demand type 20 and type 16 sewage with demand type 21 use two-entry amount/quality helpers. The authoritative current utility amount is the sum of two expected entries, not an arbitrary per-entry cargo series. Type 14 heat also has non-generic tank semantics. These records require dedicated metrics and are excluded from the initial storage-history scanner.

The factory production-summary `0x20`- and `0x38`-byte utility/special lanes are transaction-summary structures, not alternate persistent storage-content vectors. Do not traverse them for storage-building state. Conversely, the asset directive `$STORAGE_SPECIAL` can still construct an ordinary resource-restricted cargo record; the directive name alone does not place a record in a utility lane. Classify the runtime record by `record+0x90` and validated descriptor semantics.

## 5. Resource Identity and Units

### Stable resource key

The resource descriptor pointer at `entry+0x00` is process-local and must not be persisted. Resolve on the simulation thread:

- optional base-game diagnostic index from the global resource vector at `exe+0x9E11C0`, stride `0x340`;
- canonical inline descriptor name at `resource+0x00`;
- FNV-1a key of the validated canonical name;
- native unit discriminator at `resource+0x44`.

Require a readable, nonempty, NUL-terminated, JSON-safe canonical name. Numeric index is diagnostic only: mod resource ordering and standalone descriptors make it unsafe as the sole persisted series key. Persist the canonical name/key and unit kind.

If two distinct live pointers claim the same canonical key in one complete sample, mark the resource identity ambiguous and fail the sample closed. Pointer equality is valid only for within-process matching.

### Stock units

The native unit discriminator and formatter are proven at descriptor `+0x44`, formatter RVA `0x7C4ED9`, and water/sewage identity branch RVA `0x7C4D9D`:

| Sentinel/identity | Stored-state unit |
|---|---|
| `-1` | count |
| `-2` | MWh |
| `-3` | vehicle count |
| `-4` | train count |
| `-5` | GJ |
| native water or usagewater descriptor pointer | m3 |
| ordinary descriptor | tonnes |

Oil, fuel, alcohol, bitumen, and liquid fertilizer remain tonnes; transport class does not define the display unit. Water/sewage classification must use equality with the game's resolved native water/usagewater descriptor identities, matching the native pointer-identity branch at RVA `0x7C4D9D`. A mod descriptor merely named `water` does not inherit `m3` without an explicit unit contract. The canonical name remains the persisted resource key.

These are stock units (`t`, `count`, `MWh`, `GJ`, `m3`), never `/day`. Utility types 9 and 14-16 remain excluded even though their descriptor units can be named.

An unclassified mod resource is unknown. Do not default an unknown descriptor to tonnes.

## 6. Bounded Read-Only Contract

The native storage vectors are dynamically sized. Load RVA `0x1F0B70` passes serialized storage count to resize helper RVA `0x201300` without a small application clamp. The bounds below are plugin safety policy, not native maxima:

```text
MAX_STORAGE_RECORDS = 16
MAX_ENTRIES_PER_STORAGE = 64
MAX_TOTAL_RESOURCE_ENTRIES = 128
```

For each type-5 building, validate with checked unsigned arithmetic before dereferencing:

```text
storage_begin <= storage_end <= storage_capacity_end
(storage_end - storage_begin) % 0xE0 == 0
storage_count <= MAX_STORAGE_RECORDS

for every storage record:
    record is fully readable through +0xDF
    0 <= storage_type < 18
    resource_begin <= resource_end <= resource_capacity_end
    (resource_end - resource_begin) % 0x10 == 0
    resource_count <= MAX_ENTRIES_PER_STORAGE
    running_total + resource_count <= MAX_TOTAL_RESOURCE_ENTRIES
    all resource entries and descriptor fields are readable

    if storage_type is an admitted ordinary type:
        allocation_begin <= allocation_end <= allocation_capacity_end
        (allocation_end - allocation_begin) % 0x10 == 0
        allocation_count == resource_count
```

Every amount, capacity, coefficient, share, flag, and computed result must be finite and nonnegative.

Special types `9` and `14-16` are valid records: count them toward all outer/entry bounds, validate their vector structure, omit them from generic stock output, and continue. An out-of-range storage type is invalid.

The scan is all-or-nothing. On invalid ordering, misalignment, unreadable memory, cardinality overflow, invalid identity, out-of-range storage type, or arithmetic failure:

- emit no resource values for that building/sample;
- increment an explicit invalid/overflow diagnostic;
- preserve a missing observation in aggregation and coverage;
- never truncate, clamp, substitute zero, or reuse the previous sample.

An empty but structurally valid ordinary resource vector is a valid empty observation for the building, not evidence that every historically seen resource is zero. Series absent from the current vector remain missing/unknown unless an explicit zero entry is observed.

The tick-path implementation must use fixed stack/preallocated storage only: no allocation, I/O, locks, game calls, or unbounded traversal. Reporter-side aggregation and persistence remain off the simulation thread.

## 7. Entity Identity and Continuity

Dedicated storage buildings can reuse the existing building sidecar identity mechanism because the native identity inputs are building-general:

```text
save/load epoch
building+0x00          serialization index, lookup aid
typeDesc+0x360         primary type (5)
building+0x3A0/+0x3A8 quantized X/Z validation
typeDesc+0x00          canonical definition name
building+0x004         serialized definition-name cross-check
building+0x604/+0xEA8 lifecycle evidence
```

The storage structural signature must not reuse the factory recipe signature literally. Use a domain-separated immutable signature such as:

```text
FNV1a("STORAGE" || canonical_definition_name)
```

Feed that signature into the same sidecar matching/generation algorithm. Descriptor index is diagnostic only. Do not hash current amounts, capacity shares, entry order, entry count, storage allocation, or live resource pointers: users can reconfigure a warehouse without replacing the building.

Storage-specific continuity rules:

- allocation changes remain the same building generation;
- capacity changes are sampled state, not automatically a replacement;
- resource series key by canonical resource identity, not entry ordinal;
- if an explicit resource entry disappears, break that series with a missing observation; do not draw a line to fabricated zero;
- observed demolition, construction transition, type change, definition change, or sidecar replacement creates a generation seam;
- every chart line breaks at epoch/generation seams and invalid samples.

The existing sidecar limitation remains: a completed building demolished while the plugin is offline and an identical definition rebuilt on the same footprint can splice across sessions. The epoch marks continuity unverified; the viewer must not imply stronger proof. Native tag stamping remains rejected.

## 8. Relationship to Factory Input/Output Stock

Dedicated storage history and factory stock reuse the same low-level reader but are different products:

| Concern | Factory local stock | Dedicated storage history |
|---|---|---|
| Building predicate | primary type `6` | primary type `5` |
| Resource registration | match consumption/production recipes | enumerate every admitted ordinary resource entry |
| Meaning | factory's own local input/output buffers | contents of the storage building itself |
| Duplicate association | ambiguous for stop-cause attribution | initial quantity-plus-capacity sample also fails closed |
| Connected warehouse | not included | collected separately under the warehouse's own building identity |
| Accepted transactions | separate flow namespace | not a substitute for stored quantity |

Reuse:

- outer/nested vector validation;
- cardinality bounds;
- descriptor identity and unit resolution;
- capacity coefficient/allocation arithmetic;
- sidecar epoch/logical-ID/generation handling;
- reporter-thread persistence and chart primitives.

Do not merge a factory's local stock with a connected storage building or infer ownership through conveyors/factory connections. Network topology and delivery joins are separate future features. A tonne in a warehouse remains attributed to that warehouse until an authoritative transfer/connection feature is designed.

## 9. Recommended Sample Shape

The RE foundation supports a fixed-capacity sample such as:

```text
StorageBuildingSample {
    epoch_context
    logical_id
    generation
    serialization_index
    canonical_definition
    completion
    demolished
    scan_complete
    resource_count
    resources[MAX_TOTAL_RESOURCE_ENTRIES] {
        canonical_resource_key
        canonical_resource_name
        unit_kind
        current_total
        effective_capacity_total
        slot_count // exactly 1 in the initial quantity-plus-capacity feature
    }
}
```

`resource_count` is the number of distinct stable resource keys after complete bounded aggregation. Persist quantity and capacity as separate stock-state fields.

## 10. Exact Sampling and Daily Aggregation Contract

### Sampling boundary and cadence

Use the existing post-dispatch observation boundary. `h_BuildingDispatch` calls the original game dispatcher first and `ObserveBuildings` second. The storage collector therefore samples each admitted operational type-5 building exactly once per successfully completed global building-dispatch invocation, during the same bounded global walk as factory collection.

The dispatcher-level time inputs are acquired once, before the building walk:

```text
observed_year, observed_day = guarded calendar globals
elapsed_weight = PowerTime(timer, timer_step, false, false) / production_period
```

Reuse the already acquired `elapsed_weight`; never call `PowerTime` once per storage building. Prepare the storage day from independently valid calendar evidence before testing elapsed weight, so an invalid-time dispatch always has a date bucket to invalidate. Admit an interval only when context is settled, the date is valid, and `elapsed_weight` is finite and strictly positive. A paused/zero-time dispatch does not add a stock sample or denominator. With a valid date, missing, negative, or non-finite time evidence marks that date's open storage buckets incomplete but adds no guessed weight. It is not an equal-weight sample.

The sampled quantity is the state after the just-completed dispatcher update. Use a right-endpoint time-weighted mean:

```text
weighted_quantity_sum[key] += current_quantity[key] * elapsed_weight
weighted_capacity_sum[key] += effective_capacity[key] * elapsed_weight
present_weight[key] += elapsed_weight
eligible_weight += elapsed_weight
day_sample_count += 1
```

At close:

```text
daily_quantity[key] = weighted_quantity_sum[key] / present_weight[key]
daily_capacity[key] = weighted_capacity_sum[key] / present_weight[key]
```

Never add raw stock observations together and label the result tonnes/day, MWh/day, or another flow. `day_sample_count` is diagnostic coverage only and is never the divisor for the required storage mean. This intentionally differs from the current factory-stock arithmetic mean in `M1Bucket`; storage needs its own weighted accumulator.

### Date ownership and closure

Call the storage day-preparation/rollover step after validating the post-dispatch date but before validating elapsed weight or adding any storage sample. When the observed date changes normally, close the old date first; the post-dispatch sample and its whole elapsed interval belong to the newly observed date. The telemetry boundary cannot split one dispatcher interval across midnight, so this follows the collector's existing factory interval ownership rather than inventing sub-tick precision.

Use these closure rules:

- a normal date rollover closes the previous bucket before the current sample;
- a forward jump greater than one calendar ordinal marks the old bucket partial before closing it and starts the resumed date partial;
- a context/load change closes every open old-context bucket as partial before adopting the new context; a valid observed partial mean remains chartable;
- the first date observed in every epoch is partial because observation normally starts after midnight;
- a valid date requires `0 <= day < 365`, `0 <= year`, and checked `year * 365 + day` arithmetic;
- an invalid/backward date marks every open storage bucket partial, sets a pending calendar-gap flag, closes nothing, and accumulates nothing; the next valid date starts partial and clears the flag only after that date closes;
- year rollover is ordinary ordinal adjacency: `(year, 364)` to `(year+1, 0)`;
- no sample is carried across a date, epoch, generation, or save-lineage boundary.

### Completeness and missing intervals

Maintain dispatch-level coverage, not just a count of successful resource reads:

```text
eligible_weight       // all positive elapsed weight while the operational identity is eligible
complete_scan_weight  // weight for all-or-nothing valid scans
present_weight[key]   // weight with an explicit valid entry for this resource
invalid_sample_count
```

A chartable observed daily point for a resource requires:

```text
eligible_weight > 0
invalid_sample_count == 0
complete_scan_weight == eligible_weight
present_weight[key] == eligible_weight
```

The implementation can establish the equalities by counters/flags fed by the same admitted intervals rather than fragile floating-point comparison. One invalid complete-building scan marks that day incomplete for every storage resource. A valid scan in which a previously known resource is absent makes that resource incomplete for the day. An explicit valid zero entry is present and contributes zero normally. Coverage-invalid rows may be persisted only with `complete:false` and explicit coverage counters; they are not chart points. A row that is partial only because collection began or ended mid-day remains chartable when every observed interval passed the same complete-scan and resource-presence checks.

This observed-interval gate preserves all-or-nothing scan validity without discarding valid measurements merely because collection began or ended part way through the calendar day.

## 11. Continuity, Reconfiguration, and Chart Seams

### Exact storage signature

Generalize the existing sidecar field conceptually from `recipeSignature` to `structuralSignature` without changing the persisted factory signature values or removing support for existing sidecars. For type 5, hash this exact byte stream with the collector's existing project FNV-style byte hash (seed `1469598103934665603ULL`, prime `1099511628211ULL`, xor then multiply modulo 2^64):

```text
"STORAGE\0V1\0" || canonical_definition_name || "\0"
```

The seed is the existing project value, not the standard FNV-1a-64 offset basis. The `STORAGE\0V1\0` prefix domain-separates and versions the signature. Form it after the authoritative `typeDesc+0x00` name is bounded and valid. Treat `building+0x004` as an optional serialized cross-check: an empty field is accepted, while a present nonempty field must be independently bounded and exactly equal.

Keep these outside the signature as separate lookup/validation evidence:

- save lineage/load context;
- primary type `5`;
- serialization index;
- quantized X/Z;
- lifecycle state.

Do not hash current resources, amounts, capacities, shares, flags, entry order/count, storage ordinal, numeric resource index, or live pointers. Those are mutable configuration or process-local evidence.

### Entity continuity matrix

| Event | Logical identity/generation | Resource-series result |
|---|---|---|
| same-save reload, unique matching storage fingerprint | preserve | preserve keys and connect valid adjacent observed dates |
| different save folder/lineage | separate namespace | never join histories |
| allocation/share/flag change | preserve | same series; capacity may change |
| capacity change | preserve | same quantity and capacity series |
| entry reorder or move to another ordinary record | preserve | same canonical-key series |
| resource added | preserve | new series begins; no backfill |
| resource removed | preserve | missing observation; no fabricated zero |
| removed resource later returns | preserve | reuse key after a visible gap; never bridge the gap |
| explicit valid zero entry | preserve | present zero may connect normally |
| invalid/ambiguous scan | preserve identity if its fingerprint is valid | all resource observations missing for that interval |
| observed construction, operational, or demolition transition | new incarnation seam | terminate/restart every series |
| primary type or canonical definition changes | replacement/new incarnation | terminate/restart every series |
| building absent from a walk | unresolved absence, not proof of demolition | missing interval; no bridge |

Lifecycle is evaluated even when contents are not admitted:

```text
construction = !demolished && completion < 0.9999
operational  = !demolished && completion >= 0.9999
demolished   = demolished
```

Only operational state contributes samples. Transitions are edge-triggered incarnation seams; remaining in the same non-operational state does not repeatedly increment generation. Keep the last observed lifecycle state in the fixed runtime identity record so transitions inside one active context are detected. Existing sidecars and factory identity values remain unchanged.

### Reload and render seam rule

The sidecar and immutable save lineage establish warehouse continuity across reloads. Epoch remains provenance metadata, but it does not create an artificial visual break when logical ID, generation, resource identity, and adjacent dates agree.

Draw a quantity or capacity segment from daily point A to B only when all hold:

```text
same save lineage, logical ID, generation, and canonical resource series
B is the next calendar day after A
both daily points are complete and present
unit kind agrees
```

Otherwise leave a gap. A save/load epoch alone does not break a warehouse line once immutable lineage, logical ID, and generation continuity are established.

## 12. Multi-Resource Sample and Series Shape

Use one separate, fixed, preallocated storage scratch sample; do not add storage arrays to `FactorySample` or `ProbeSnapshot`:

```text
StorageBuildingSample {
    building_pointer              // transient, never persisted/reporter-dereferenced
    load_state
    observation_tick
    logical_id
    generation
    serialization_index
    quantized_x, quantized_z
    structural_signature
    canonical_definition[256]
    completion
    demolished
    lifecycle_state
    scan_complete
    resource_count
    resources[128] {
        canonical_resource_key
        canonical_resource_name[64]
        unit_kind
        current_quantity
        effective_capacity
    }
}
```

The scan may visit at most 16 records, 64 entries per record, and 128 entries total. After complete validation, normalize ordinary entries by canonical resource identity. The initial quantity-plus-capacity feature requires exactly one entry for every emitted canonical identity across the whole building. Either of these invalidates the entire building sample:

- the same live resource pointer appears twice;
- equal canonical key/name is claimed by two entries or pointers;
- one hash maps to different canonical names;
- equal canonical name resolves to inconsistent unit kinds;
- quantity lacks its exactly paired validated effective capacity.

Distinct resources in one warehouse remain independent sparse series. Series identity is `(canonical_resource_name/key, unit_kind)`, never record or entry ordinal. Quantity and capacity are synchronized values in the same daily frame and must have identical descriptor/key sets. A renderer may display one or several selected resources, but collector, persistence, and parser must never truncate the complete admitted set to a UI series limit.

An empty but valid ordinary set emits a valid building observation with zero resource descriptors. It does not emit zero for historically known resources.

## 13. Exact Collector Registration and Reader Surface

### Registration

Do not add `{5, -1}` to `kM1Entities`. The current `M1IsRegistered` requires a production recipe and is semantically factory-only. Register collector domain separately:

```text
EntityCollectorRegistration {
    building_type
    entity_domain
    sample_kind
}

{ 6, FACTORY, FACTORY_FLOW_AND_LOCAL_STOCK }
{ 5, STORAGE, DEDICATED_STORAGE_STATE }
```

Branch after guarded type decoding in the existing global walk:

```text
type == 6 -> existing factory path unchanged
type == 5 -> storage identity/lifecycle + bounded storage scan + weighted accumulation
other     -> existing histogram/lifecycle reconciliation only
```

Use a separate `MAX_STORAGE_BUILDINGS = 64` admission budget for the first vertical slice. It must not consume the 64 factory slots. If more than 64 operational type-5 buildings are encountered in one dispatch, mark the entire storage dispatch incomplete, increment a storage-overflow diagnostic, and emit no truncated subset for that interval.

Stamp every encountered storage identity with the current observation tick. After the global walk, reconcile all known operational storage identities for the active context. Any identity not stamped in this dispatch contributes eligible coverage but no complete scan, increments its invalid/missing count, and breaks that day's resource coverage. Apply the same failure reconciliation when the global building vector, a known building pointer/type, or the storage-building admission budget is unreadable/invalid; an early return must not silently turn missing entities into a complete day.

### Required fields

The type-5 path requires exactly these input groups:

| Group | Fields |
|---|---|
| context/time | settled `loadState`, epoch ownership, observation tick, year, day, shared positive `elapsed_weight` |
| building identity | pointer, type descriptor, type `5`, serialization index, X/Z, canonical descriptor and serialized names |
| lifecycle | completion `building+0x604`, demolished `building+0xEA8` |
| storage outer vector | `building+0x970/+0x978/+0x980`, stride `0xE0`, max 16 |
| record | resource and allocation pointer triples, raw capacity `+0x8C`, storage type `+0x90` |
| resource entry | descriptor pointer `+0x00`, current amount `+0x08`, max 64/record and 128 total |
| allocation entry | aligned share `+0x08`, enabled value `+0x0C`, exact cardinality match |
| descriptor | canonical name, native unit evidence, coefficient `+0xCC + storage_type*0x20` |
| output | scan validity, distinct resource count, paired quantity/capacity values, explicit diagnostics |

### Reuse boundary for factory stock

Reuse the factory-stock reader's low-level bounded traversal, not its factory-recipe semantics. Give the shared primitive an explicit validation mode so storage hardening cannot change existing schema-5 results:

```text
FACTORY_COMPAT:
    preserve current ReadRecipeStocks admission and outputs exactly
    validate outer/resource pointer triples under the existing 16/64/128 bounds
    read finite nonnegative amount and raw +0x8C capacity

STORAGE_STRICT:
    perform the common pointer/bounds checks
    additionally validate every storage type and special-record structure
    require ordinary allocation-vector ordering/alignment and exact count
    require finite raw capacity/share/flag and readable coefficient/unit/name fields
```

Both modes may share checked pointer arithmetic and vector enumeration code. `STORAGE_STRICT` must not become an implicit prerequisite for `FACTORY_COMPAT`.

Then keep two adapters:

```text
factory adapter:
    match factory-compatible entries to production/consumption recipes
    retain existing schema-5 semantics and compatibility

dedicated-storage adapter:
    require type 5 lifecycle/identity admission
    enumerate all strict ordinary entries
    resolve canonical identity/unit
    compute coefficient/share effective capacity
    reject duplicate/ambiguous identity building-wide
```

The current `ReadRecipeStocks` high-level behavior is not itself sufficient: it filters by recipes, does not enumerate warehouse resources, and does not implement descriptor coefficients/allocation shares. Preserve its existing outputs while moving only proven pointer/vector mechanics beneath both adapters.

### Accumulator, publication, and schema namespace

Storage needs separate fixed `StorageBucket`, closed-row ring payload, history parser, and render frame. Do not widen `M1Bucket` or overload factory `out`, `in`, or `stock_out`:

- factory arrays are capped at 16 recipes while storage admits 128 entries;
- schema 5 is positionally parsed and means a factory row;
- factory IDs are encoded as `F####` and descriptors are recipe-direction based;
- masquerading as factory `stock_out` would orphan unknown storage resources during archive seeding.

Preserve factory schema 1/3/4/5 byte-for-byte. Legacy dedicated rows begin under a separate bounded archive namespace:

```text
build/stats/<save-folder>/storage/<epoch>.jsonl
```

On the first observed Save, Save As, or autosave transaction, promote that storage archive into an immutable internal lineage directory and atomically point both source and destination save folders to it with bounded `lineage.v1` aliases. Rotating save slots then resolve to the same lineage. Never use a mutable autosave folder as the canonical lineage root, and never merge the old archive of an overwritten destination slot: it may belong to another republic or branch. Existing legacy files remain untouched after promotion.

Use storage schema 1 with the same common envelope (`epoch`, date, logical ID, generation, definition, samples/weight, partial), an explicit `kind:"storage"`, `S####` display IDs, and three canonical-name-keyed maps with exactly equal key sets:

```json
{"schema":1,"kind":"storage","epoch":"...","y":1982,"d":13,
 "id":"S0007","gen":1,"def":"warehouse",
 "stock":{"coal":12.5},"capacity":{"coal":50.0},
 "unit":{"coal":1},"samples":1500,"weight":1.0,
 "complete_scan_weight":1.0,"invalid_samples":0,
 "complete":true,"partial":false}
```

`weight` is eligible weight. `complete_scan_weight` and `invalid_samples` preserve the daily coverage proof. A row with any resource whose `present_weight != weight` is written with `complete:false`; per-resource present weights need not be serialized because no such row is chart-admissible. `unit` stores the bounded known `UnitKind` discriminator `1..5`, not a display string; `0` is `STATS_UNIT_UNKNOWN` and is not chart-admissible. In the example, coal uses `STATS_UNIT_MASS` (`1`).

Use `STORAGE_LINE_CAPACITY = 65536` for both writer and reader, `STORAGE_HISTORY_FILE_CAPACITY = 64`, `STORAGE_HISTORY_LINES_PER_PUMP = 512`, and a separate `STORAGE_RING_CAPACITY = 1024`. The parser must independently require finite positive `weight`, finite `complete_scan_weight == weight`, and `invalid_samples == 0`. It accepts valid partial rows, including legacy `complete:false,partial:true` rows written before partial-day observations became chartable. It must reject duplicate keys, unequal stock/capacity/unit key sets, over-128 maps, non-finite/negative values, invalid/unknown unit kinds, overlong lines, and unknown future schema versions. Do not inherit the current factory writer-8192/reader-4096 mismatch.

The storage archive has its own file-count/line budgets so it cannot consume the factory reader's 64-file allowance. It may share the sidecar logical-ID store only if entity domain and structural signature are unambiguous. Existing factory identities and rows must load unchanged; the feature creates storage history prospectively rather than reinterpreting historical factory stock as warehouse history.

## 14. Turnkey Implementation and Acceptance Checklist

### Simulation-thread surface

1. Prepare context/date/elapsed weight once after the original dispatcher.
2. Validate/prepare the day and close old day/context buckets before admitting the new interval.
3. Decode every building type; route type 5 before the factory-only early return.
4. Validate identity names and lifecycle; reconcile the `STORAGE\0V1\0` signature and stamp it seen.
5. Scan through one fixed shared local-storage scratch under the 16/64/128 bounds.
6. Normalize and duplicate-check every ordinary resource; no partial subset publication.
7. Accumulate paired quantity/capacity with the shared elapsed weight.
8. Reconcile unseen known storage identities and every early global-walk failure as missing coverage.
9. Publish only fixed records; no allocation, I/O, locks, additional game calls beyond reuse of the dispatcher-level time value, or unbounded traversal.

### Reporter/render surface

1. Drain a separate bounded storage row ring and append atomically under the storage archive.
2. Parse only complete bounded storage rows; preserve source epoch in every daily frame.
3. Key history by `(save lineage, logical ID, generation)` and series by canonical resource identity/unit.
4. Never connect across epoch, incarnation, date, invalid-coverage, absent-resource, or unit seams.
5. Show quantity and capacity as stock units, never `/day`; derive fill percentage only from paired same-frame values.

### Static/runtime gates for the later implementation owner

- compile-time size/capacity assertions for storage sample, bucket, row, parser maps, render descriptors, and line buffers;
- fixtures for zero, one, 64, 65, 128, and 129 total entries and 16/17 records;
- duplicate pointer, duplicate key/name, hash collision, unit mismatch, allocation mismatch, and special-record fixtures;
- weighted-mean fixture with unequal elapsed weights proving a different answer from arithmetic mean and sum;
- midnight, year rollover, first-epoch partial, reload partial flush, resource add/remove/reappear, and lifecycle seam fixtures;
- old factory schemas and identity sidecars still parse to exactly the same IDs/values;
- storage archive overflow cannot disable or suppress factory archive loading;
- runtime only on the authorized copied save, with zero allocations/I/O/locks on the tick path and explicit overflow/invalid diagnostics.

## 15. Evidence and Confidence Summary

| Claim | Evidence | Confidence |
|---|---|---|
| dedicated storage primary type is `5` | shipped script constant; dispatcher RVA `0x13DD14`; tick RVA `0x1CAD50` | high |
| outer record vector and `0xE0` stride | script opcodes; load/resize; multiple native consumers | high |
| entry pointer/current amount at `+0/+8`, stride `0x10` | resource opcodes and native panel | high |
| raw capacity/type at `+0x8C/+0x90` | script opcodes and panel | high |
| descriptor coefficient formula | capacity opcode, panel containing `0x706AE0`, limiter `0x176070` | high |
| allocation `+8/+C` behavior | panel and limiter | high behavior; medium field names |
| unit sentinel `resource+0x44` | formatter `0x7C4ED9`; identity branch `0x7C4D9D`; prior independent verification | high |
| dynamic vectors lack a small native cap | load `0x1F0B70` and resize `0x201300` | high for analyzed chain |
| storage sidecar signature | design derived from proven building-general identity inputs | high as fail-closed policy, not a native identifier |
| utility types excluded from generic stock | type-9 electricity and water/sewage helper mappings | high |

Static disassembly artifacts (`storage-dispatch-branch.asm`, `storage-building-foundation.c`, `storage-panel-706ae0.c`, `storage-builder-1f0b70.c`, and `storage-vector-resize-201300.c`) were cross-checked directly against the game executable.
