# Water and sewage treatment

How the lane for types 97 and 98 works and what it rests on. It began as a probe that was off
by default; it now collects, persists and draws, and is on (`[features] water = 1`).

## What is measured

| Value | Where | Notes |
|---|---|---|
| processing rate, m3/day | `building+0x1310` | latched by the game, stored as the day's time-weighted mean |
| workers present / needed | `building+0xBC0/0xBC8`, `type+0xA1C` | as on the factory panel |
| productivity | `building+0xDDC` | 0 to 1 |

The rate is the number the game's own panel prints as "Processing water". Once per 1/60
workday the simulation copies `+0x130C` to `+0x1310` for every building and clears it
(`0x156EAA`). While treating, a plant adds the amount processed times 60 to `+0x130C`
(`0x1A5EC1`, and `0x1E8E75` in the game's other water mode). So the day in "m3/day" is a
workday.

It is throughput. Demand, capacity, delivered water and water quality are not known, and
nothing on the panel may suggest otherwise. A plant with nothing to treat has a measured zero.
A tick on which any of the values could not be read makes that plant's day a gap.

## Which buildings

A completed building of type 97 or 98 whose descriptor is in the game's vector and whose recipe
contains the native `water` (97) or `usagewater` (98) descriptor. Those are resource slots 48
and 49 of the 2026-11-24 registry, and are used only if the names there agree. Pumps, switches,
wells, substations and discharges are other types and are not covered.

## Evidence

`verify_rvas.py` checks every address and offset above against the installed executable: who
writes the rate, the constant it is scaled by, the type dispatch in the simulation and in the
panel, the text ids and their English text, the type names, and the two resource slots.

Not yet done: comparing the panel with the native row in a running game. The panel hook still
logs one line per type for that, `stats WATER ordinary-panel hook fired type=97 ...
rate_m3_day=...`, and `WATER_HEALTH` counts attribution mismatches and invalid rates.

## Persistence

Identities are `W####`, rows are `stats/<folder>/water/<epoch>.jsonl` in the shared schema 1
(`validate_water.py`), and lineages, session order, identity tables, reused slots and the cap
of 64 plants work as in the other lanes; see `PERSISTENCE_MAINTENANCE.md`. Files the old probe
wrote are not read: its table is set aside as `identities.v1.corrupt-XXXXXXXX` and its rows
stay where they are.

## Fault isolation

The factory panel hook is the only hook. Heat, water and factory drawing run after the game's
builder in separate SEH scopes, so a fault in one turns off that one alone.
