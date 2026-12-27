# Quota — Building Stats & Republic Dashboard for WRSR

**Quota** is a native x64 plugin for *Workers & Resources: Soviet Republic* (**64-bit v1.2.0.9**, 24 November 2026 build) running on [TesmioLoader](https://github.com/MaxLegend/TesmioLoader) (v0.3.4–v0.4.6, API 3–4), [Glorious Republic Mod Loader (GRML)](https://github.com/ZydraHydra/GloriousRepublicModLoader), or Republic Mod Loader (RML).

Adds a day-by-day history for individual buildings. Quota records daily building history, draws charts and tooltips directly inside the game's own building windows across **14 building families**, tracks recurring Distribution Office **Job Tickets**, and adds an in-game **F8 Republic Dashboard**.

> **Beta notice:** Playtested on one republic and one monitor (2560×1600 under Proton). Other resolutions, DPI scales, and late-game republics may turn up layout clipping or edge cases — screenshots and `tesmioloader.log` bug reports are welcome.

---

## How to Use

- **Per-building charts:** Click any supported building and scroll down (expand **Detailed charts** or **History** where shown). New saves show *Collecting...* until one full in-game day finishes.
- **Exact readings & zoom:** Hover any graph line or sparkline for the exact date and value; use the date buttons (`This month`, `Last month`, `This year`, `Custom`, `All`) to zoom.
- **Republic Dashboard (`F8`):** Press **F8** anytime (even with no windows open) to open or close the dashboard; press **Esc**, click **X**, or open WRSR's System/Save/Load menus to close it, and drag the title bar to move it.
- **Investigate & mute fast:** Click any column header to sort (including **Town**), hover any row for details/stuck vehicles/empty targets, click a row to jump the camera straight to that building, tick **Mute** on any alert row to silence buildings you don't mind (saved per republic across Save As & autosaves; review or unmute anytime in the **Muted** tab), and click **Jobs** (or **Tickets** on a DO panel) to inspect destination delivery stats — clicking any destination row in **Jobs** jumps the camera there too.
- **Customize live:** Open the **Settings** tab inside F8 to tweak alert thresholds, productivity floor, missing-worker %, or language (`AUTO` / `EN` / `RU` / `PL` / `DE` / `ZH_CN`) and hit **Save**.

---

## Screenshots

### F8 Republic Dashboard
| Alerts (ranked bottlenecks, custom names & Town) | Logistics (DO / Rail DO / CO / Tech) |
|---|---|
| ![F8 Alerts](docs/screenshots/f8-alerts.png) | ![F8 Logistics](docs/screenshots/f8-logistics.png) |

| Distribution Office Job Tickets drill-down | Production & Civic / Republic Trash |
|---|---|
| ![F8 Job Tickets](docs/screenshots/f8-jobs.png) | ![F8 Trash](docs/screenshots/f8-trash.png) |

### Per-Building Panels
| Factory detailed charts (bottleneck, water, flows) | Heating plant & fuel runway |
|---|---|
| ![Factory Detailed Charts](docs/screenshots/factory-detailed.png) | ![Heating Plant](docs/screenshots/heating-plant.png) |

| Distribution Office (Full / Part / Empty load splits) | Warehouse & Passenger Station |
|---|---|
| ![Distribution Office](docs/screenshots/distribution-office.png) | ![Bus Service](docs/screenshots/bus-service.png) |

---

## What is covered

Every feature and tooltip switch lives in `plugins/stats.ini` under `[features]` (`1` = on, `0` = off).

| # | Building family (game type) | What is recorded |
|---|---|---|
| 1 | **Factories** (6) | Compact top-right output sparkline + expandable Detailed charts: output, inputs (including directly connected storages/factories), manual worker-cap aware staffing, power, waste-full bottleneck, per-building water supply & quality |
| 2 | **Warehouses** (5) | Per-good daily stock, days empty/full, multi-good pager |
| 3 | **Passenger stations** (1) | Waiting, net served, alighted, gave up, average bus fill, carried past |
| 4 | **Ore & gravel mines** (7) | Compact top-right extraction sparkline + daily extraction history and running total |
| 5 | **Heating plants** (70) | Heat generated, fuel burned & stock (incl. shared connected fuel storage runway), staff, output rate |
| 6 | **Water & sewage treatment** (97, 98) | Volume processed, staff, output rate |
| 7 | **Power plants** (17) | Electricity generated, fuel burned & stock (incl. shared connected fuel storage runway & tiny nuclear burn precision), staff, output rate |
| 8 | **Shops & public services** (3, 4, 10, 22, 23, 24, 25) | Visitors served & waiting, staff, goods sold-out % |
| 9 | **Agro-farms** (9) | Crops in store & fields, growth, machines, workers |
| 10 | **Road distribution offices** (43) | Vehicles out, carrying cargo, avg fill, Full (`≥85%`) / Part / Empty load splits, named vehicles parked with cargo, empty unload targets & whether source warehouses had stock |
| 11 | **Container stands** (105) | Estimated trash generated & collected per day, stored waste, time full % |
| 12 | **Technical services** (49) | Vehicles out, loaded, named trucks parked with sewage or waste |
| 13 | **Construction offices** (12, incl. helicopter CO) | Vehicles out, hauler Full / Part / Empty load splits, worker bus seat fill, mechanisms out |
| 14 | **Train distribution offices** (52) | Trains out, carrying cargo, Full / Part / Empty splits, pooled yard wagons parked with cargo, empty targets |

- **DO Destination Job Tickets (`do_job_tickets`):** Groups up to 48 recurring deliveries per Road & Train DO by `(Destination · Good)` across all pickup sources (trips, tonnes/trip, fill %, full vs. part loads, round-trip days, pickup source(s) on hover) with a `[Tickets]` button that opens the full list in the dashboard (clicking any destination row jumps the camera straight there).
- **In-Game F8 Dashboard (`dashboard`):** Five tabs — **Alerts** (with per-building **Mute** checkbox + **Muted** filter tab saved per republic), **Logistics**, **Production** (`1d / 7d / 30d` & Republic Totals), **Civic & waste**, and **Settings** (tune alert thresholds live and save to `stats.ini`). Uses player-renamed building titles, sorts by **Town**, hides unfinished/demolished buildings, auto-closes on WRSR System/Save/Load menus, and clicks any row to jump the camera.
- **5 Languages included (`plugins/lang/`):** English (`en`), Russian (`ru`), Polish (`pl`), German (`de`), and Simplified Chinese (`zh_cn`). Defaults to English; set `language = auto` in F8 Settings or `stats.ini` to match the game across all 20 supported WRSR languages. *(Simplified Chinese requires WRSR itself set to Chinese so the game loads its Chinese bitmap font.)*

---

## Requirements & Install

- **Game:** *Workers & Resources: Soviet Republic* 64-bit, **v1.2.0.9** (24 November 2026 build, `SOVIET64.exe` SHA-256 `3eb4649c01c6a4e01f86ace3bd8135d6359ec3774cf93e17ab69c0f1b65e6d28`). Quota verifies expected machine-code bytes at its hook sites before attaching and refuses to hook if they do not match.
- **Loader (pick one):**
  - **[TesmioLoader](https://steamcommunity.com/sharedfiles/filedetails/?id=3773169177) v0.4.6+** (plugin API 3–4, by MaxLegend): **Automatic** — subscribes straight from Steam Workshop with no manual file copying (TesmioLoader `v0.4.6+` scans the Workshop folder automatically). Just launch through `tesmiolauncher.exe` with Steam running and press **F8**.
  - **[Glorious Republic Mod Loader (GRML)](https://steamcommunity.com/sharedfiles/filedetails/?id=3846999477) / Republic Mod Loader (RML):** **Automatic** — subscribe to Quota on Steam Workshop, enable **Quota - Building Stats & Dashboard** (auto-discovered via `plugins/stats.rml.json`), and launch. GRML automatically keeps your F8 Settings edits under `%LOCALAPPDATA%\GRML\configs\` across Workshop updates.
  - **Manual install (older TesmioLoader `v0.3.4–v0.4.5` or standalone GitHub release zip):**
    1. Locate the `plugins/` folder next to `tesmiolauncher.exe` (`SovietRepublic/plugins/` or `SovietRepublic/tesmioloader/plugins/` on `v0.4.x`; `SovietRepublic/tesmioloader/build/plugins/` on `v0.3.x` — remove `resources.dll`, `deposits.dll`, and `depletion.dll` on `0.3.x` if you only want Quota).
    2. Copy the `plugins/` contents into that `plugins/` folder:
       ```text
       plugins/stats.dll
       plugins/stats.ini
       plugins/stats_strings.ini
       plugins/stats.rml.json
       plugins/lang/{en,ru,pl,de,zh_cn}.ini
       ```
    3. Launch through `tesmiolauncher.exe` with Steam running and press **F8**.

### Save safety & uninstall
Quota **never writes into your save files** and **never alters simulation state**. History is stored separately as plain text inside the `stats/` folder next to `tesmiolauncher.exe`. The only file written on user action is `stats.ini` when you click **Save** in F8 Settings. To uninstall, delete the copied files above plus that `stats/` folder; your saves load normally without the plugin.

---

## Known Limitations

- **Blank gaps in charts:** Days not observed from start to end are left blank rather than faked as zeros. The last 64 days are exact; older ranges are multi-day averages.
- **Estimates:** Container-stand trash generated/collected and farm crop totals are estimated from observed stock changes. Factory water supply tracks how often the local buffer met recipe demand, not metered pipe flow.
- **Not covered:** Rail construction offices (28), demolition offices (106), incinerators (no fuel chart), universities, churches, hotels, attractions, prisons, orphanages, courts, police, and fire stations.
- **Save-lineage note:** Saving over a slot previously used by another republic stays isolated for all universal-hook families and factories even when switched off; warehouses, stations, mines, and heating plants must be enabled when saving to link their lineage (`PERSISTENCE_MAINTENANCE.md` has the technical details).

---

## Building from Source

Quota builds byte-identically on Linux (cross-compiled with Zig) and natively on Windows (MSVC).

- **Linux (Zig 0.16.0):**
  ```bash
  ./build-plugin-linux.sh
  ```
  Outputs `build-out/plugins/stats.dll` along with `stats.ini`, `stats_strings.ini`, and `lang/*.ini`.
- **Windows (Visual Studio 2022 / MSVC x64 Build Tools):**
  ```bat
  build.bat
  ```

### Running tests
```bash
python3 -m unittest discover -s . -p "test_*.py"
```

---

## License & Credits

Copyright (C) 2026 Kaleb Rounsevel  
Licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — see [LICENSE](LICENSE).

Quota compiles against the public plugin ABI headers (`tsm_abi.h`, `tsm_plugin.h`) of [TesmioLoader](https://github.com/MaxLegend/TesmioLoader) by MaxLegend (also GPL-3.0). It does not redistribute TesmioLoader and is not affiliated with or endorsed by 3Division, Hooded Horse, or MaxLegend.
