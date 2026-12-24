# M1 collector design

After the clothing vertical slice passed every gate, M1 widened its declarative
registration to every type-6 factory with a non-empty output recipe. Collection
and storage remain generic over all recipes on a registered entity. Definition
names are labels and metadata, never eligibility filters; this includes
workshop/DLC variants. If a definition label is temporarily unavailable, the
row remains eligible and carries an empty label rather than disappearing.

## Thread boundary

- The simulation hook reads game state, calls the author's imported `PowerTime`
  once per eligible tick, performs arithmetic, and publishes fixed records.
- The reporter thread owns directory creation, identity-sidecar reads/writes,
  JSON formatting, and JSONL appends. It never dereferences a game pointer.
- Only closed day buckets enter the SPSC ring. A load closes the old epoch's
  current bucket as `"partial":true` before adopting the new context.
- The first day of every epoch is also `"partial":true`: collection generally
  begins after midnight, so that leading bucket cannot represent a full day.
- A write failure rolls the JSONL file back to its prior EOF. If rollback itself
  fails, that writer is disabled so later rows cannot follow a corrupt fragment.

## Time integration

The quantity formula is lifted from TesmioLoader's `depletion` plugin:

`quantity = PowerTime(timer, timerStep, false, false) / productionPeriod * nominalRate * factor`

The configured RVAs are `timer=0x9D4EE0`, `timerStep=0x909B14`, and
`productionPeriod=0x90AA90`. M1-V must reconcile the absolute quantity against
the game's own statistics before this scale is accepted.

## Storage

Files are append-only under a save lineage's `<epoch>.jsonl`. Identity records
are atomically replaced in `identities.tsv` in the same folder. A legacy save
starts under `build/stats/<save-folder>/`; its first observed Save, Save As, or
autosave promotes those files into an immutable `__factory_lineage_*` folder.
The source and destination save folders then contain bounded, atomically
replaced `factory_lineage.v1` aliases to that owner. An overwritten destination
archive is never merged because it may belong to another republic or branch.

Save loads are confirmed by an ordered, same-thread read sequence:

1. `buildings_game.bin`
2. `workers.bin`
3. `stats.ini`

The row envelope is:

```json
{"epoch":"...","y":1970,"d":171,"id":"F0007","gen":1,
 "def":"clothing_factory","out":{"clothes":0.42},
 "in":{"fabric":0.84},"workers":73,"workers_needed":80,
 "factor":0.749,"completion":1,"ticks":1440,"partial":false}
```

`out` and `in` are integrated quantities keyed by canonical resource name.
Workers, factor, and completion are tick-weighted daily averages. `ticks` is the
number of samples integrated for that building.

## Runtime acceptance

On the disposable `99998 - SMOKETEST` save, the log must show:

- `stats M0.5 KNOWN_ANSWER PASS` with 11 factories, 2 clothes-producing
  definitions (one canonical and one variant in this fixture), 1 fabric
  definition, all 11 factories recipe-bearing, and no invalid recipes or
  definitions.
- `stats M1 CONTEXT_READY` for `99998 - SMOKETEST`.
- `stats M1 HEALTH PASS` with positive eligible/integrated counts and zero
  dropped rows, I/O errors, invalid samples, and faults.
- After one date rollover, two non-partial JSONL rows for the two clothing
  factories. Their `out.clothes` and `in.fabric` values must be finite and
  non-negative.

All runtime tests remain restricted to the disposable copied save. The plugin
does not write game files or saves; uninstall remains deletion of `stats.dll`
and `build/stats`.

## M1-V reconciliation

`validate_m1.py` compares only complete, like-for-like intervals between two
republic `$STAT_RECORD` dates. Every day in an interval must contain the expected
number of non-partial entity rows; otherwise it reports `NOT_READY` rather than
manufacturing a comparison. Example from the TesmioLoader root:

```powershell
python .\plugins\stats\validate_m1.py `
  --stats "C:\Program Files (x86)\Steam\steamapps\common\SovietRepublic\media_soviet\save\99998 - SMOKETEST\stats.ini" `
  --jsonl "build\stats\99998 - SMOKETEST\*.jsonl" `
  --expected-entities 2
```

The pre-fix one-factory evidence intentionally fails the day 170-174 interval:
plugin `4.17409286`, game `8.649291`, relative error `51.741%`. This is the
quantitative signature of the dropped `MIRRORZ_clothing_factory`; the corrected
two-entity run must replace that with a complete interval inside tolerance.

M1-V passed on the corrected runtime evidence: 11 of 11 complete intervals from
days 185-242 matched `$Resources_Produced clothes`, with relative error between
`0.168%` and `0.409%`. The apparent day 181-184 failure was an epoch-leading
partial day (1181 ticks versus roughly 1500-1687 on full days); the collector now
marks this explicitly and the validator conservatively excludes every epoch's
leading day, including historical rows lacking the corrected flag.

The same long run also closes the controlled row-boundary gate without another
owner session. `validate_coverage.py` verified 63 consecutive full days, exactly
126 rows, stable F0007/F0008 membership, no gaps or duplicate IDs, matching
per-day tick counts between buildings, finite non-negative values, and a full-day
tick range of 1481-1784. This real-play evidence covers more day boundaries and
staffing variation than the planned short constant-staffing run while M1-V
independently establishes the absolute quantity scale.
