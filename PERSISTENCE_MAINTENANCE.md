# Persistence maintenance

## Epoch-file growth

History currently writes one JSONL file per process/session epoch. Save-lineage
promotion preserves those files, so their count grows without bound for a long-lived
republic.

Readers retain and load the newest `1024` sessions. If that bound is exceeded, they drop
older files from the in-memory seed instead of rejecting the whole archive. This preserves
recent visible history but is not compaction.

## Session order

Which session is newer decides who owns a day two sessions both recorded:

1. the UTC start in the epoch (`YYYYMMDDThhmmssmmmZ-PID-TICK-SEQUENCE`, also the file name),
   if the rows inside carry the same epoch;
2. for files written before epochs carried it, the last-write time, if those times are
   proven to be the originals. Every such file is older than any stamped one;
3. otherwise the last in-game day recorded, then the first, then the name.

Only rows the lane's own parser accepts date a session.

**What proves the times.** A legacy epoch holds the machine's uptime when its session
started. The session ended at its last write, after at least as long as its days take to
play, and before the next one started. If some sequence of boots explains every file, the
times are kept. Copying with preserved times passes; unpacking or copying without them does
not. Preserve times when moving an archive that has legacy files.

**When they are not.** Rule 3 is a guess wherever the player went back to an older save: it
cannot tell the short session played after the rewind from the longer one it replaced, and
shows the longer one. The lane logs that it is guessing.

**Holes are possible under every rule.** A session owns every day from its first onward, for
every building, whether or not it recorded that building on that day. What an older session
recorded there belongs to a timeline the player left. It stays on disk and is not charted.

## Loading

A lane reads its archive twice: newest first to settle which session owns each day, then
oldest first to fill the charts, because the long-range rings are running totals and only
accept ascending days. Live collection starts when the second pass is done.

## Identity tables

`identities.v1` and `identities.tsv` say which building an archived row belongs to. If a
table is missing or fails validation, the rows cannot be attributed. They stay on disk but
are not charted, and new identities start above the highest id any row uses. A rejected
table is kept as `<name>.corrupt-XXXXXXXX`. A table that is merely locked is waited for, and
so is a factory archive with a session file that cannot be read: no id is ever guessed.

A valid table can still be behind the rows, because rows go on being appended while saving
the table fails. Every load raises the next id, and each building's generation, to what the
rows prove was issued.

A building that was missing from 30 complete walks of the building list is gone. Whatever
stands there next gets a new generation, as does one at another address, so it starts with
an empty chart. Loading a save resets that: there is no address yet and nothing was missed.
A building of `panel_families.h` that is inactive or being rebuilt counts as met.

Power plants, services, farms, road and train distribution offices, container stands, technical services,
construction offices and the job tickets (`building_lane.cpp`, folders `power`, `services`, `farms`,
`distribution`, `rail_office`, `trash`, `technical`, `construction`, `job_tickets`, ids `P`, `V`, `A`, `D`,
`R`, `G`, `K`, `C`, `J`) tell a building by its
place and its definition alone. The game numbers its
building list again on every tick, so the number moves when something older is demolished. The
older lanes still compare it, and heat and water start a new chart when it moves.

## Trash counted from the level

`generated` and `collected` in the `trash` rows are sums of the changes of what a stand held from
tick to tick. The level itself is never written. It is kept with the building's open day and is
forgotten with a load, a demolition, and time that passed unseen. A pause keeps it. After it is
forgotten the next tick only sets it, so nothing that was in a stand before is counted as new.
A day in which counting started over has no `generated` and no `collected`. `stored`, `all_full`
and `some_full` do not need it.

## Job tickets

`job_tickets` holds two kinds of rows for each office of type 43 or 52. One is of the day, with `vehicles`
and `vehicles_out`, and is what tells which days are over. The other is of one route on one day: its definition
is `SOURCE|DESTINATION`, and its metrics are `from`, `to`, `tons:GOOD`, `trips`, `loads` and `workdays`.

| Metric | `quantity` | `capacity` |
|---|---|---|
| `from`, `to` | x of the building in quarters of a metre, plus 16777216 | z, likewise |
| `tons:GOOD` | tonnes unloaded | 0 |
| `trips` | trips | of them, full |
| `loads` | how full each was, added up | trips whose room is known |
| `workdays` | workdays there and back, added up | trips whose time is known |

A load adds the rows of all days that are over in the save. Since 0.9.1, both the trip
observer and the archive reader group these rows by destination anchor (definition and
position) and good within each office. Source anchors stay in the rows for provenance;
there is no rewrite or format change. Averages use the combined sums and sample counts,
not an average of the per-source averages. The trips of the open day are written on the
first tick of the next one, and are lost if the game is loaded before. The office buffers
up to 96 pending source/day rows; overflow increments `droppedDays`. The distinct-source
counter tracks up to 48 fingerprints per ticket, without limiting its trip totals.

## Factory waste and connected stock

Schema 5 factory rows can include `waste_full_ticks` between `ticks` and `partial`. It counts
complete stock observations with a full on-site refuse output store. `M1HistoryParseLine` accepts
counts from zero through `ticks` and reconstructs `wasteFullPercent` for the daily frame. An old
row without this field supplies no evidence of a waste bottleneck. The day counts as Waste full
only above 5%; binned history counts classified days, not an average of those percentages.
The dashboard productivity setting filters alerts, not archive rows or the panel's counts.

Fuel and factory input quantities now include directly accessible supply. No connected-building
list is saved. A change of connections affects subsequent samples, not older rows. No migration
is needed, and summing consumer stocks can double-count a shared supply. A shared fuel
runway is instead computed live from the direct links and the recent burn of their users
(up to seven measured days per plant); no addresses or ownership shares are persisted.
Multiple on-site matches for one factory input remain unknown, even with a linked store.

## Factory water and staffing

Schema 5 also permits the pair `water_low_pct`, `water_quality_pct` immediately before `partial`.
The writer omits both when there are no observations. Low flow is the percentage of observed steps
when the local tank could not meet the recipe; quality averages readable wet samples. Both are
0–100, except that quality `-1` means no reading. The parser accepts older rows with neither field;
never backfill water data or turn a dry day into 0% quality. Archive bins average each series using
its own covered-day count (`waterDays` and `qualityDays`). Staffing uses the local target at sample
time. Neither change rewrites older rows or calls for a migration.

## The dashboard

It has no separate history files. Its lists, the job tickets among them, are read from what the lanes have
published for the republic that is loaded. The last days of the factories come from the reporter as each day is
closed, not from the archive, so after a load they are empty until the first whole day has passed.
Utility totals use the existing row `weight` to convert reported rates into calendar-day amounts;
period totals are not stored. Live building titles and parked vehicle names never become history
identities. A past parked count can therefore have no vehicles to list at hover time. Town names,
empty targets and source availability also come from live snapshots, not saved identity tables.
The water consumer trend adds the current partial day to the reporter's readings without archiving it.

Only **Save to stats.ini** persists Settings. It stages edits in a sibling file and replaces the original
after patching just the selected keys. Language changes reload the plugin’s string table, not game
fonts. Reset applies live defaults without writing. Translation files are never edited by the plugin.

## Unsaved republics

A new republic records under `__unsaved_<epoch>`, created when there is something to record.
Its first save adopts that history through the normal save lineage. A republic abandoned
before its first save leaves the folder behind; it is safe to delete.

A save written before its republic has a context waits for one. If the republic is left
first, the slot is linked to an empty history under `__closed_<epoch>`, so that it cannot
show the history of whatever was saved there before.

## Reused slots

A slot's name says which save it is, not which history. Rows, tables and open buckets that
are waiting to be written carry the name and the context they were collected in. Saving
another republic over the slot links the name to that republic's history. What earlier
contexts still have to write goes where the name pointed when they were loaded, and what
they read comes from there. This is kept in memory, for as long as this process has anything
of theirs to write. Slot names are compared as Windows compares them, without case.

A name with other than ASCII characters is stored as its ASCII part and a hash. The hash is of
the name as the file system compares it, so `Café`, `CAFé` and `CAFÉ` are one slot. Before
Wave 2 it was of the spelling. A folder under such an old name is renamed, whole, the first
time its slot is loaded or saved to. If two spellings had left two folders, the first one met
becomes the slot's; the other stays on disk under its old name and is not merged.

Water, the eight families of `panel_families.h` and the job tickets link every save, also while they are switched off in
`stats.ini`. Factories always do. Warehouses, stations, mines and heating plants link only while
they are on: a slot another republic was saved over in the meantime still has the old link.

A save whose link could not even be queued is lost. Its slot is not read, and no history is
taken from it, until it is saved again.

## Known limits

- Demolishing every building of a republic at once looks like that republic being cleared.
  What is built next is recorded as a new one. One building left standing is enough, if it is
  one of the 32 the plugin samples.
- Two republics are told apart by their buildings and calendar. Starting a second republic
  with nothing built, on the same or the next day, after leaving one with nothing built, looks
  like the same republic.
- A factory missing for 30 dispatches leaves `identities.tsv`, so loading an older save from
  before it was built and then a newer one gives it a new id and an empty chart.

## Deferred compaction

Consolidating old epoch files is intentionally deferred. Compaction mutates durable user
history and needs a crash-safe design with atomic replacement, duplicate handling, lineage
promotion interaction, and byte-level recovery tests. Until then, file-count growth is a
known maintenance cost rather than an unnoticed limit.
