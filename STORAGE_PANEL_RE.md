# Storage/Warehouse Panel Hook Reverse Engineering

All executable addresses in this note apply only to `SOVIET64.exe` SHA-256
`EC05BB6257DA31CFCAEC639C8462683EE7BCF26158E0751A29A2D48025169522`.

This is a static, read-only integration note for appending storage history to a type-5 building panel. It does not authorize a plugin build or game run.

## Requirements Reconciliation

- In-plan: identify the top-level ordinary storage/warehouse panel builder.
- In-plan: identify any type-5 alternate builder that would otherwise escape the hook.
- In-plan: prove the panel's subject-building association.
- In-plan: prove the final running-bottom write and post-hook append timing.
- In-plan: determine whether the native expand control is reusable or storage-specific.
- In-plan: state ABI, prologue, guards, SEH behavior, confidence, and remaining runtime gate.

## 1. Type-5 Panel Dispatch

The shared open-window renderer dispatches normal building panels by the primary type at `typeDesc+0x360`. Type 5 has its own normal-state builders; it does not use factory builder RVA `0x799510`:

```asm
exe+0x6EACC1  CMP  ECX,5
exe+0x6EACC4  JNZ  exe+0x6EAD01
exe+0x6EACC6  MOV  RDX,RSI             ; window
exe+0x6EACC9  MOV  RCX,RDI             ; game/UI owner
exe+0x6EACCC  CALL exe+0x6F8BA0        ; shared base panel
exe+0x6EACD1  MOV  RAX,[R14+0x318]     ; type descriptor
exe+0x6EACDE  CMP  dword ptr [RAX+0x364],0x1D
exe+0x6EACE5  JNZ  exe+0x6EACF4
exe+0x6EACE7  CALL exe+0x71C890        ; subtype 29: space for vehicles
exe+0x6EACEF  JMP  exe+0x6EB522
exe+0x6EACF4  CALL exe+0x71D170        ; ordinary type-5 storage/warehouse
exe+0x6EACFC  JMP  exe+0x6EB522
```

The shipped script ABI identifies subtype `29` as `BUILDINGSUBTYPE_SPACE_FOR_VEHICLES`. A normal cargo warehouse/silo/cold store has type 5 without this subtype and therefore uses RVA `0x71D170`. A vehicle-storage building uses RVA `0x71C890`.

The owner-visible name `Přemo Corn/Chem` is player-assigned and does not identify the placed definition or subtype statically. The exact Dev Map branch remains unknown until the definition/subtype is logged or a guarded hook fires.

Confidence: high for dispatch and builder RVAs; unknown for the named Dev Map warehouse's subtype until runtime evidence identifies its definition.

### State-dependent bypasses

RVA `0x6E9A60` is the large shared open-window renderer, not a safe storage-specific hook point. Before primary-type dispatch it selects common state panels:

- a predicate using `building+0x604` and `building+0x5D0` routes through base builder `0x6F8BA0` and alternate builders `0x7837C0`/`0x77C820`;
- nonzero `building+0x1198` routes through base builder `0x6F8BA0` and alternate builder `0x756FF0`;
- only the branch where those bypass conditions do not apply reaches the type-5 switch and `0x71C890`/`0x71D170`.

Therefore `0x71D170` is the dedicated ordinary warehouse builder entry under the normal type-dispatch branch, not a universal type-5 entry. A post-hook must still apply the historian's own operational/lifecycle admission guards. The graph will be absent whenever vanilla selects one of the bypass builders unless a later feature separately reverse-engineers and hooks those paths.

Confidence: high for the bypass control flow; meanings are limited to the proven fields/branches rather than inferred UI labels.

## 2. Ordinary Warehouse Builder

### Entry and ABI

```text
RVA: exe+0x71D170
prototype: void StoragePanel(void* game, void* window)
Microsoft x64: RCX=game, RDX=window
function extent: exe+0x71D170..exe+0x71E6D3
```

Entry bytes through a whole 21-byte instruction boundary:

```text
48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 48 F7 FF FF
```

The first accesses establish the window contract:

```asm
exe+0x71D1F2  MOV RSI,[RDX+0x240]      ; subject building
exe+0x71D1F9  CMP byte ptr [RDX+1],0   ; hidden/not-drawn guard
exe+0x71D1FD  JNE exe+0x71E671         ; return without drawing
```

The builder enumerates `building+0x970/+0x978` at stride `0xE0` and calls shared resource-row helper RVA `0x706AE0`. Its tail is:

```asm
exe+0x71E632  LEA R9,[RBP-0x80]        ; running bottom pointer
exe+0x71E636  LEA R8,[RBP-0x7C]        ; running X pointer
exe+0x71E63A  MOV RDX,R13              ; window
exe+0x71E63D  MOV RCX,R14              ; game
exe+0x71E640  CALL exe+0x6F4A20        ; common footer/final layout
exe+0x71E645  MOVSS XMM0,[RBP-0x80]
exe+0x71E64A  MOVSS [R13+0x250],XMM0   ; final panel bottom
```

This proves:

- `window+0x240` is the subject storage building;
- `window+0x250` is the final running bottom for ordinary storage panels;
- the final bottom is written after native storage rows and the common footer.

Confidence: high.

## 3. Vehicle-Storage Alternate Builder

Subtype 29 is separate and must not be silently assumed to hit the ordinary hook:

```text
RVA: exe+0x71C890
prototype: void VehicleStoragePanel(void* game, void* window)
Microsoft x64: RCX=game, RDX=window
function extent: exe+0x71C890..exe+0x71D161
```

Entry evidence:

```asm
exe+0x71C8B8  CMP byte ptr [RDX+1],0
exe+0x71C8BF  MOV RSI,[RDX+0x240]      ; subject building
exe+0x71C8C9  JNE exe+0x71D144         ; hidden return
```

Entry bytes through a whole 16-byte instruction boundary:

```text
4C 8B DC 55 56 41 55 41 57 49 8D AB C8 F7 FF FF
```

Tail evidence:

```asm
exe+0x71D0FA  LEA R9,[RBP-0x80]
exe+0x71D0FE  MOV RDX,R13
exe+0x71D101  LEA R8,[RBP-0x7C]
exe+0x71D105  MOV RCX,R15
exe+0x71D108  CALL exe+0x6F4A20
exe+0x71D10D  MOVSS XMM0,[RBP-0x80]
exe+0x71D13B  MOVSS [R13+0x250],XMM0
```

This alternate builder has the same association and append contract. Initial warehouse history can hook only `0x71D170` if vehicle storage is explicitly outside the first feature registration. Hook both builders if type-5 vehicle stock is intended to be covered.

Confidence: high.

## 4. Post-Hook Append/Grow Contract

Post-hook the selected builder, call the original first, then append at the returned bottom:

```text
building = *(window + 0x240)
bottom   = *(float *)(window + 0x250)
draw native control/label/chart beginning below bottom
*(float *)(window + 0x250) = new_bottom
```

The callsite jumps directly to shared panel EndDraw RVA `0x6EB522` after either storage builder returns. A post-hook therefore still executes inside the native panel draw batch, before EndDraw and text flush, matching the established factory/mine rendering strategy.

Static evidence proves the field write and draw timing. It does not prove that increasing `+0x250` changes clipping, scrolling, and hit-testing correctly on the owner's live storage panel. That remains SOL-1's guarded runtime gate.

Do not hook resource-row helper `0x706AE0` to append the graph. It runs once per admitted storage record and can run multiple times for a multi-resource warehouse. Hooking it would duplicate controls/graphs and would occur before the final footer/bottom write.

## 5. Native Expand Control

RVA `0x6F48B0` is a shared native panel control, not factory-specific:

```text
bool DrawExpandControl(void* game, void* window,
                       float x, float y, bool collapsed, float size)
```

The installed prologue already guarded by `stats_render.cpp` is:

```text
48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 60 0F 28 CA
```

There is no direct `0x6F48B0` call in ordinary storage builder `0x71D170` or subtype builder `0x71C890`. Shared resource helper `0x706AE0` calls it at RVA `0x706CC5`, but only in a special resource mode whose building-type gate is `0x2B` or `0x34`, not type 5. Therefore:

- the control ABI is available as a storage-panel runtime hypothesis;
- there is no storage-specific expand-control precedent to copy;
- test the same guarded helper wrapper and caller-owned collapse state used by the factory chart;
- do not reuse native bytes such as `window+0x2FA`, because that state belongs to the resource helper's own control and can collide with vanilla behavior.

The plugin's existing `SafeDrawExpandControl` model is the candidate pattern: verify the prologue, call under an interaction-only SEH boundary, and disable interaction permanently after a fault while leaving collection and noninteractive rendering alive. Native storage-panel compatibility is not statically proven merely by the shared ABI.

Confidence: high for helper ABI and generic availability; storage-panel reuse is unverified until the guarded runtime gate.

## 6. Safe Integration Note

Recommended minimal integration for ordinary cargo warehouses:

1. Install a version-pinned inline post-hook at `exe+0x71D170` using the 21-byte entry signature above.
2. Call the original unconditionally and outside plugin SEH. Never swallow a vanilla builder fault.
3. After return, require non-null/readable window, hidden byte `window+1 == 0`, finite position/bottom fields, and a readable `window+0x240` chain.
4. Require `*(int *)(*(building+0x318)+0x360) == 5` and reject subtype `0x1D` unless the alternate builder is also hooked.
5. Join history by the resolved storage identity for that exact building pointer/load context; never infer a connected factory or warehouse relationship.
6. Enforce one render-thread owner exactly as the factory hook does.
7. Draw from immutable render snapshots only. The render hook must not scan `building+0x970`, perform I/O, allocate, lock, or touch collector buckets.
8. Put storage rendering and storage interaction behind separate process-lifetime kill switches. Wrap plugin drawing in SEH; a fault disables the storage panel addition and leaves vanilla UI and collection active.
9. Read the original finite `window+0x250`, draw the collapsed control/summary, and write a monotonically larger finite bottom only after all plugin layout calculations and drawing return successfully. Apply a hard maximum added height before writing.
10. Runtime-gate hook fire, one control per ordinary warehouse panel, `+0x250` growth, clipping/scrolling, hit-testing, UI scaling, collapse state isolation, and clean close/reopen on the owner-curated already-open Dev Map window. The harness must not move the map or click buildings.

SEH is containment, not rollback. A fault after native drawing or interaction has started can leave transient render state or partially drawn content for that frame. Keep native calls minimal, restore plugin-changed render state on the successful path, write `window+0x250` last, and make the first fault permanently disable the affected storage rendering/interaction lane.

If all type-5 storage is part of the feature, repeat the same guarded post-hook for `exe+0x71C890`; otherwise state explicitly that subtype-29 vehicle storage is excluded from the initial graph registration.

## 7. Findings Summary

| Claim | Evidence | Confidence |
|---|---|---|
| ordinary storage/warehouse builder | type-5 dispatch call at `0x6EACF4` to `0x71D170` | high |
| subtype-29 vehicle-storage builder | subtype compare `0x6EACDE`, call `0x6EACE7` to `0x71C890` | high |
| storage panel subject building | `[window+0x240]` at `0x71D1F2` and `0x71C8BF` | high |
| ordinary final bottom | common footer `0x71E640`, `[window+0x250]` write `0x71E64A` | high |
| subtype final bottom | common footer `0x71D108`, `[window+0x250]` write `0x71D13B` | high |
| post-hook remains inside panel batch | both dispatch branches jump to shared EndDraw `0x6EB522` | high |
| native expand control candidate | generic ABI at `0x6F48B0`; no type-5 native precedent | high ABI, storage runtime unverified |
| named Dev Map warehouse branch | player-assigned name cannot identify definition/subtype | unknown until runtime evidence |

Static evidence comes from decompiled builders (`storage-builders.c`, `factory-panel-callers.txt`, `storage-panel-706ae0.c`) and direct Capstone disassembly of the installed executable.
