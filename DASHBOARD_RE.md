# The dashboard: what it touches in the game

Of the 2026-11-24 build: `SOVIET64.exe` SHA-256 `3eb4649c...`, `C3DDLL64.dll` `3cda80ab...`. All of it was read from
the disassembly, and `verify_rvas.py` repeats the mechanical part. Of the running game there is one log so far, of a version
whose key and clicks did nothing (see below). Addresses are RVAs of the executable unless they say DLL.

## Where it draws

The republic is drawn by one function, `0x3367F0` to `0x34B4BE`, called from one place, `0x4A8FC7`, with the game object
(`0xA1EF20`).

| Address | What happens |
|---|---|
| `0x3378B6` | game+0xFFC is 0 (interface switched off): the function ends |
| `0x33BFEC` | `0x71F8E0` draws all open windows, none to many |
| ... | the rest of the interface |
| **`0x34AD86`** | **`EndDraw`, the hook** |
| `0x34AD9A` | `PrintAllTexts("Basic")` |
| `0x34AE93` | the text at the cursor, if game+0xD640 is not empty |
| `0x34B1F1` | the box at the cursor, if game+0xF648 is not null |

Five jumps leave the function early (`0x336B12`, `0x336B1F`, `0x336B49`, `0x336B5C`, `0x3378BE`). All five lie before the
windows and go to `0x34B456`, so there is no frame with windows and without the hooked call, and it is reached with none
open too. The other caller of `0x71F8E0`, `0xC7FDB`, is the menu's own frame and is left alone.

The call is `FF 15 rel32` through the import of `EndDraw`. Only its displacement changes, four bytes in one cache line, to
a slot that holds the plugin's function. As a call into another module it had nothing alive in a volatile register, the
stack was aligned and the shadow space there. 48 bytes around it are compared first.

What was queued before is put on the screen first (`EndDraw`, `PrintAllTexts("Basic")`, `BeginDraw(NULL, false)`, which
is what the game does between two windows, `0x721394` to `0x7213BA`), so the window covers it. Then `SetClipping(0,
height, 0, 0)`, as after every window (`0x7213C0` to `0x7213E1`). After a fault between that `EndDraw` and that
`BeginDraw` there is no batch, and the game's own `EndDraw` is left out for that one frame. Size, position, rotation and
colour of the panel object (+0x288 to +0x2BB) are put back afterwards.

A filled rectangle is one call of the segment renderer `0x3280C0` without endpoints: it goes straight to one quad of
the white texture (`0x32836A`), as long as the segment and as high as it is thick.

### Optional native frame (Nov 24)

`dashboard_native.h` borrows two already loaded textures only inside this batch. The loader stores
`editor/window_big.png` and `editor/window_close.png` at game+0xAFE0 and +0xB050 (0x2B5127 and
0x2B52C2). The window binds those objects at 0x726CC0 and 0x728B95 through the same +0x70
method as white. D3D11 texture vtable DLL+0x188C58, SetTexture DLL+0x18B70; panel Draw through
IAT 0x8B1900, DLL+0xBB3C0. The wrapper checks the backend, signatures, batch, names, resources and
function pointers before changing any state. Otherwise the dashboard draws the parchment frame and
close button with plain quads. Never load a texture, retain a resource pointer, or retry a failed draw.
`python3 ../verify_rvas.py` checks both original files and the header pins without starting the game.

## The mouse and the keys

`C3D_INPUT::RefreshData` (DLL `0x7B5F0`) reads the devices on the main thread, and the republic is drawn on another one. That
one is begun at `0x4A3641`; its loop `0x4A3830` waits for a frame to be due, draws it (`0x4A3882`, `0x4A8B70`, `0x4A8FC7`) and
reports back. The main loop waits for that (`0x11D948`), reads the devices (`0x11D96C`) and orders the next frame
(`0x4A36F0`). Up to `561b6f8` the plugin took input only on the thread that draws, so it took none at all.

In the republic that is one look a frame. The other states of the program, the menu among them, have calls of their own
(`0x11D8B0`, `0x11DAD6`), never in one turn with this one, and so has the thread that runs during a load (`0x4D25A1`). The plugin relies on none of this: any thread may look, and as often as it
likes. It only notes what was pressed (`g_asked`), and the next frame acts on it; the frame leaves behind where the window is
(`g_sight`). Both are under one lock, which nobody holds while drawing. `GetMouseSolid` (DLL `0x7CC80`) adds up six floats of the
input object (+0x310 to +0x324) and touches nothing else, so the reading thread may ask it.

Everybody reads the result afterwards: 990 places read the left button's press straight out
of the object at `0xA9EC50`, not through a function. So there is no one test of "is the mouse over a window" to hook, and
taking the click out of the object is the one place where nobody can miss it. The plugin patches the import slot
`0x8B1DF8` and clears what it has used after the original has run.

| Offset | What | Evidence in the DLL |
|---|---|---|
| +0x000 / +0x100 / +0x200 | key held / pressed / let go, by DirectInput code | `GetKeyDown`, `GetKeyPress` |
| +0x300 / +0x301 | left button held / pressed; right, middle and five more follow | `GetMouseLeftDown`, `GetMouseLeftPress`; `0x7B987` to `0x7BB38` |
| +0x330 | wheel, this frame | `GetMouseRelative` |

The game does the same: `GetMouseLeftPressAOff` clears +0x301, and `0x32C726` clears the press of Escape when it has
closed something.

- A press is "held now and not held before" in that same object. Once cleared, a button still down would be new on every
  frame, so what the window has taken stays taken until it is let go, wherever the mouse is then.
- A button that went down elsewhere stays the game's, also over the window.
- Nothing is taken unless the last frame had the window on it and is no older than 250 ms: in the menu and while loading
  `0x34AD86` is not reached. With
  the interface switched off the game says so itself (game+0xFFC, the byte `0x3378B6` asks), so not even the first press
  after that is taken. What was pressed and not yet acted on, and where things were on the window, is forgotten then. Only
  the button or key already taken stays taken until it is let go. In the menu, which has no such flag, the 250 ms pass
  before it is known; a press on the place of the window is taken until then and nothing comes of it. A republic with less than
  four frames a second has a window, but neither key nor clicks.
- After a fault the window is gone, but a button it had taken is still kept from the game until it is let go.
- The getters are one instruction each, and nine of them are compared with what is expected before the slot is patched.
- game+0xD640 and game+0xF648 are emptied while the mouse is over the window. The game empties both itself on every frame
  (`0x32C6E0`, `0x33788D`).
- Not covered: a gamepad's presses are added later (`0x4686C1`), and the building under the cursor is still lit up.

The key is F8, DirectInput 0x42. The only code that asks for it by number wants Ctrl as well (`0x32AB8D`, `0x32ABA3`), and
the shipped `controls.ini` has nothing on it.

## From a panel

The button "Tickets" on the panel of a distribution office is no place of its own in the game's code. It is made of the game's own
expand control (`0x72AAF0`), as the date tabs of the panels are, covered with a word. That control asks which window lies on top and
takes the click. What it opens, `DashboardOpenForBuilding`, only sets what the next frame draws.

## To a building

The game's button "Move camera position to time-lapse camera position" (text 80003) is drawn in the same frame function
(`0x33D6C6`) and moves the camera at once when clicked, with three calls on the camera object `0xA33D50`:

| Address | Call |
|---|---|
| `0x3A3BAB` | `ViewSetPosition(position)` |
| `0x3A3BFB` | `ViewSetLookAt(position + front)` |
| `0x3A3C0D` | `CalculateView(NULL, NULL)` |

It touches nothing else, so neither does the plugin. Position is at +0x80 and the front vector at +0xB0 of the camera
(`ViewGetPosition`, `ViewGetFrontVector`). The building's own is at +0x3A0, and it is only read if the building is still in the game's
list (game+0x11BB8), not marked as pulled down (+0xEA8), and the load it was seen in is still the settled one. 158 bytes
of the button's code are compared before the jump is offered.

## Why the pointer went behind the dashboard

`editor/cursor.png` is loaded at `0x2B316E` and stored at game+0xB808 (`0x2B318E`). In the republic's
frame, these are the ordinary arrow paths (checked by `../verify_rvas.py`):

| Texture read | Mouse position | Panel draw |
|---|---|---|
| `0x345DB9` | `0x345E35`, GetMouseSolid | `0x345EB4` |
| `0x3467D1` | `0x346854`, GetMouseSolidWithInvZoom | `0x3468D3` |
| `0x346A36` | `0x346AB9`, GetMouseSolid | `0x346B38` |

These are **before** our `EndDraw` at `0x34AD86`. The rest of the function through `0x34B460` does not
redraw that arrow. In particular, the later mouse reads feed notices (`0x34AE62`, `0x34AF51`) and the
building box (`0x34B29F`, `0x34B2E8`); `0x34B10C` draws a rectangle positioned from the screen dimensions,
not the mouse, and the later optional batch asks for `SHOW_CONTROL_HINTS` (`0x34B312`). Moving the hook to
one of the earlier paths would make it conditional and put later interface drawing above the dashboard.

Instead `DrawPointer` draws a white, black-edged arrow with the same filled rectangles as the window, only
when its tip is over the drawn window. The tip is the pixel containing the hit-test position. A final
`StatsDrawBarrier` before the arrow flushes **both** quads and labels, including those of a tooltip;
otherwise `PrintAllTexts` at `0x34AD9A` could put the letters back above it. No game pointer texture, new
hook or additional game-object field is used by the plugin.

## A title drag across the two threads

A click location and a held bit were not enough. The drawing thread used to read the mouse again, through
the building tooltip code, and discard movement if the button was up by then. Now the reading thread keeps
three positions under `g_handover`: the original press for hit-testing, the last finite sample owned by that
press **including the release**, and the latest pointer for hover. It remembers ownership before `KeepTaken`
clears it on release. Later samples can move the arrow without moving the drop. `TakeOver` copies these with
the button state; no drawing runs under the lock. `StatsCursor` is a display fallback, not the source of drag motion.

The painted close button wins over the full title strip. A title press retains the grab offset; the last
motion is applied before letting go, even for a whole drag between frames. `Measure` then clamps the full
window to the current screen margins. Losing sight of the window cancels the drag without giving the game
a fresh click. `TwoThreads` in the harness delivers a drop and subsequent mouse motion from the input thread
while the render thread is between `TakeOver` and drawing, then exercises a quick drag beside the cross.

## Wave 8A: a building's own title and whether it still belongs in the list

`python3 ../verify_rvas.py [path/to/SovietRepublic]` checks the code and data below and the plugin's three
field constants. The inspected image had SHA-256 `3eb4649c01c6a4e01f86ace3bd8135d6359ec3774cf93e17ab69c0f1b65e6d28`.
No game code is invoked by the verifier or by the dashboard to obtain a player's title.

| RVA | Evidence |
|---|---|
| `0x72756F`–`0x72759B` | For window subject kind 0, pass the building at window+0x240 to `0x351600`. The window takes the result from game+0x1185C (`0x7275B7`). |
| `0x351688`–`0x3516B8` | Call `0x351C60`, then on the custom-name path take the address **building+0x114** and format into that same buffer. This is not the serialized definition at +4. |
| `0x351C60`–`0x351CBF` | Nine word comparisons at +0x114, +0x116, …, +0x124 spell `Building ` (with the space). The game returns false if they all match: a generated name, not a custom one. |
| `0x72EEBD`, `0x7373DA`, `0x737533`–`0x737564` | R12 is the window's building. The `building_rename` button asks the same predicate, then copies **UTF-16** from R12+0x114 to game+0x820 by words through the zero. The editor limit is 64 (`0x7375B5`). |
| `0x841DE5`, `0x842326`, `0x8422B5` | The rename target R14 is that same address. Commit writes to R14; reset writes `Building %d` there with capacity 128 words (EBX = 2, EDX = EBX + 0x7E). |
| `0x72FBCE`, `0x72F0BC`, `0x737057` | The same window checks the byte at R12+0xEA8, and compares the float at R12+0x604 to XMM7 (1.0f from `0x951500`). |

On each open-dashboard refresh, `IndexBuildings` links the game's pointer slots by address hash. Only a slot still
in the vector and containing the candidate allows an object read. `Eligible` rejects an unreadable, demolished or
unfinished object (including 0.99999 and nonfinite completion) **before** computing any rows, alerts, resource totals
or waste figures. The drill-down rechecks the slot and flags even between refreshes. The render thread alone uses
this scratch index; it reserves 4.25 MiB, with no allocation during drawing and no scan of the republic per row.

A title is copied under SEH, bounded to 128 words including the terminator, without control characters or outer
spaces. Generated, blank, unterminated or unreadable titles use `StatsBuildingLabel` and the existing series ID.
Names are display data only: the collectors, saved histories and their identities are unchanged.

The first day of a factory is special: its render-list entry has a product but no definition yet. If a player title
is unavailable, the dashboard tries the existing `PanelReadPlace` descriptor reader under SEH before using that
product as the last resort. For workshop paths, the full definition goes to the language table before shortening
an unrecognized path to its final component.

## Alert rows and live evidence

A parked count comes from the latest complete day. The names in Alerts and Logistics come instead
from `PanelFamilyCopyStuckVehicles` (road, rail and technical services). That snapshot is not
an attribution of yesterday's average to today's vehicles. It uses the same cargo rules and
custom-name lookup as the building panel. No vehicle pointer becomes an archived identity.

`StatsFactoryDayLimit` classifies each daily frame once. A refuse output store within 0.01 t of
full in more than 5% of samples wins over generic full output. Production displays the most
frequent issue. For an alert, counts must also pass the configured minimum days and share of
the recorded week. Input, worker and waste alerts require the mean rate to be below
`factory_min_productivity_pct`; power cuts do not. The problem, actual threshold and advice
are separate localized lines. None of these additions needs another game hook.

## Town, distribution and consumer readings

`DashboardInit` is followed by three render-thread provider registrations in `stats.cpp`, before
`DashboardInstall`. `StatsBuildingTown` copies the assigned town from building `+108`, then up to
128 UTF-16 units at town `+10` (assignment `34ECDC`, title `351A83`). It never calls the game’s
lookup, which can create a town. Absent or malformed names are blank sort keys, drawn as a dash.

Alerts and Logistics call `PanelFamilyCopyEmptyTargets` at hover time for road and rail offices.
The settled-load check covers the whole snapshot. It lists up to eight destination/good pairs;
“Sources had stock” means at least one affected good was available, including pairs past that limit.

`FactoryCopyWaterConsumers` supplies current-day low-flow and quality percentages to Civic & waste.
With the volume provider null, `STATS_DAILY_WATER_HISTORY` joins closed days from the reporter by
load, logical ID and generation. The partial reading replaces the same date; missing quality breaks
only the quality line. These are recipe-buffer samples, not a meter or inferred m³/day.

`StatsSetLanguageOverride` reloads plugin text on successful Save or live Reset; a failed save leaves
it alone. `stats_wrap.h` gives both tooltip renderers the same CJK word boundaries. It cannot load
Chinese glyphs into an English bitmap atlas. That selection belongs to WRSR at startup.
