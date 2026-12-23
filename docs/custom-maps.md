# Custom maps for Global Agenda

How we make new maps with UDK, what we learned on the way, and what is still missing before
community members can do it themselves.

Status labels: **confirmed** = seen working in the game or editor. **tested offline** = checked with
scripts or command-line UDK runs only. **untested** = written or planned, never run.
Last updated: 2026-12-22.

## 1. Summary

The game only loads maps in its own package format, which no public editor writes. So we use two programs:

- **UDK** is the visual editor. It can open the game's meshes and materials once two header fields are
  changed in *copies* of the packages.
- **The game itself** writes the final map. Our server DLL has a hook that loads a base map, applies a
  list of placements and calls the engine's own `SavePackage`.

The finished `.ut3` file loads on the server and on an unmodified retail client.

| What | Status |
|---|---|
| Re-save a small map (`GreenScreenBox`), load it on server and client | confirmed |
| Add new meshes to a map, with collision, rotation and scale | confirmed |
| Map built from scratch in UDK, running in the game | confirmed |
| Re-save a full 50 MB map (`1P_CPLab01_P`) and load it | confirmed |
| Open that map in the UDK editor | confirmed |
| Move meshes in an existing map and play the result | confirmed (`1P_CPLab01_P` as `CPLabEdit`, 2026-12-22) |
| Delete and add meshes (also mirrored and scaled) and move a team spawn, on a map with terrain | confirmed (`push_Ravine_P` as `Zaxik_Push_Ravine`, 2026-12-22) |
| Scale an existing mesh, move a bot factory | saved by the game and checked in the file; not played yet |
| Everything on Windows | untested |

## 2. Versions and formats

| | Package version | Licensee version |
|---|---|---|
| Global Agenda (reads) | 491 to 584 | up to 2 |
| Global Agenda (maps, `.ut3`) | 584 | 2 |
| UDK 2011-09 (writes) | 845 | 0 |

- UDK reads old versions but rejects licensee 2, and won't edit packages marked as cooked. Our tools
  clear both fields in copies. The game's own files are never changed.
- The game can never load a file saved by UDK: 845 is newer than it accepts.
- UDK also cannot read the maps the game ships with, because they hold cooked-only data. A copy
  re-saved by our hook is uncooked, and UDK can read that after `open_map.py` has processed it.
- We use UDK 2011-09. Other UDK releases are untested.

## 3. Setting up UDK

### Windows (expected for most people, untested by us)

1. Install UDK 2011-09. Zaxik's source: <https://www.nexusmods.com/xcom/mods/485?tab=files&file_id=1000003975>.
2. Install Python 3. The tools use only the standard library.
3. Copy the game's packages into UDK (this reads the game folder and writes to the UDK folder):
   ```
   python tools\udk-maps\prepare_packages.py --game "C:\Games\GlobalAgenda" --udk "C:\UDK\UDK-2011-09"
   ```
   With no package names it copies the Commonwealth lab kit (36 packages, 266 MB). Name packages at the
   end to copy others, or use `--map <mapsave_X.ut3>` to copy whatever a map needs. `--dry-run` only lists them.
4. Start the editor: `Binaries\Win64\UDK.exe editor`.

The problems in the Linux section come from Wine, so we don't expect them on Windows. That still has to
be checked on a real machine.

### Linux (Wine)

Downloads from the website contain `setup.py`, which does what `setup.bat` does on Windows (source: `tools/udk-maps/linux/`)
and prints the Wine settings below.

Use the 64-bit editor. The 32-bit one crashed on start. In a dedicated Wine prefix:

| Problem | Fix | Status |
|---|---|---|
| Content Browser needs .NET | `winetricks dotnet40` | confirmed |
| Black or flickering panels, and `Fully Load` greyed out | Registry: `HKCU\Software\Microsoft\Avalon.Graphics`, DWORD `DisableHWAcceleration` = 1, then restart UDK | confirmed |
| Materials fail to compile, or take over a minute each to fail | Use Microsoft's `d3dcompiler_43` and `d3dx9_43` (`winetricks` can install them) and set both to `native,builtin` in the prefix's DLL overrides | confirmed: the lab map opens; 4 materials still fail instead of 29+ |
| Crash: "Couldn't launch UE3ShaderCompileWorker.exe" | `bAllowMultiThreadedShaderCompile=False` in `UDKGame/Config/UDKEngine.ini` | tested offline |
| Very low frame rate in full maps (Wine's own Direct3D is limited by the CPU) | Put DXVK's **64-bit** `d3d9.dll` in `Binaries/Win64`, next to `UDK.exe`. Needs a Vulkan 1.3 GPU. Delete the file to undo | measured on the ravine, same view, GTX 1060: about 16 FPS before, 112-120 after (DXVK 2.6.2) |
| `explorer /desktop=UDK,1900x1000 UDK.exe editor` opens an empty desktop | Give the full `Z:\...\Binaries\Win64\UDK.exe` path | confirmed in a hidden test display |
| Black windows after switching desktops | None. UDK does not redraw while it is busy; wait for loading to finish | |

Setting the DLL override matters even when Microsoft's files are already in `system32`: Wine still loaded
its own versions until we did.

## 4. Using the editor

- **Load meshes:** in the Content Browser, right-click a package > `Fully Load`, then filter to Static Meshes.
- **Place a mesh:** click it once in the Content Browser, right-click a surface in the 3D view > `Add StaticMesh`.
- **Avoid dragging from the Content Browser.** It crashed UDK under Wine. Windows is unknown.
- **Duplicate:** `Ctrl+W`. **Properties:** `F4`. **Unlit / lit view:** `Alt+3` / `Alt+4`.
- Rotation values use 65536 for a full turn, so 90 degrees is 16384.
- The first load of a big map compiles every material and can take a long time. Close UDK normally
  afterwards, because it saves the compiled materials on exit.
- Opening a map shows a "resources were not found... will be saved as NULL" window (effects, physics materials,
  `TgGame`, the map's sound sublevel). Click OK. In workflow B only the UDK copy loses those references: the
  final map is made from the original, and only your listed changes are applied to it.

## 5. Workflow A: a map from scratch (confirmed)

1. Build the layout in UDK from Global Agenda meshes. Add one PlayerStart above a floor. Save the map.
2. Convert it to a placement list:
   ```
   python3 tools/udk-maps/convert_map.py MyMap.udk MyMap.txt --game <client folder>
   ```
3. Run the server with `-mapsavetest=GreenScreenBox -mapplace=<path to MyMap.txt>` (section 7).
4. The result is `mapsave_GreenScreenBox_placed.ut3`. Install it (section 8).

`GreenScreenBox` is the base map. It is a closed box, so the tool lifts the layout 4096 units clear of it
(`--offset` changes that). Only placed static meshes and the PlayerStart are used. UDK's own meshes, brushes
and lights are skipped; one sun and one sky light are always added.

`make_lab_starter.py` writes a `.t3d` with a small room and spare pieces for `File > Import`. The import is untested.

## 6. Workflow B: edit an existing map

UDK is only used to change the layout. The changes are then applied to the *original* map inside the game,
so its Kismet, objectives, bot paths and baked lighting stay in place.

One tool does the whole job. Copy `tools/udk-maps/mapmaker.example.json` to `mapmaker.json` (not in git) and fill
in your paths. On Windows, `launch` and `env` stay empty (`[]` and `{}`). The server folder needs our current DLL.

```
python3 tools/udk-maps/mapmaker.py open  1P_CPLab01_P MyMap   # makes MyMap.udk for the editor
python3 tools/udk-maps/mapmaker.py check MyMap                # optional: lists your edits
python3 tools/udk-maps/mapmaker.py build MyMap                # builds, checks and installs the map
```

Edit and save the file `open` prints, then run `build`. **Do not rename actors:** edits are matched by name.
Repeat edit and `build` as often as you like; it always starts from the original map.

`build` compares the maps, has the game save the result (about 30 seconds for the lab map), and checks that the
new file contains exactly your edits. Then it installs it on server and client and copies the original map's
`map_object_config` rows, unless the new map already has some. It won't replace a map it didn't make.
Edits it can't carry over are listed as `NOT INCLUDED`. `--no-install` stops after the check.

The steps underneath can also be run by hand: `-mapsavetest`, `prepare_packages.py --map`, `open_map.py`,
`map_changes.py`, then `-mapsavetest` with `-mapplace` (section 7).

| Supported (only moving is confirmed in the game) | Not supported yet |
|---|---|
| Move, rotate, scale, delete meshes | Adding spawns, bots, objectives or other game actors |
| Add or duplicate meshes, with material overrides | Deleting path points and spawns |
| Move spawns, bot factories, objectives, volumes | Editing lights, Kismet or brushes (BSP) |

Good to know:

- UDK has no Global Agenda classes, so game actors are shown as stock ones with their original names:
  path points as PathNode, team spawns as PlayerStart, volumes as TriggerVolume, most others as Note.
- Baked lighting is not shown in UDK. In the game, moved meshes keep their old baked lighting and new ones have none.
- Bot paths are not rebuilt, so blocking a route can confuse bots.
- Placed parts of a prefab take unsaved values (rotation, mesh) from the prefab in the game's packages. The tools
  follow that; ignoring it once made an untouched actor look moved.

## 7. Running the save step

Today this needs the server DLL and a server launch. Add the switches to a normal server command line:

- `-mapsavetest=<Map>`: map to load and save, without extension.
- `-mapplace=<file>`: placement list. Under Wine use the `Z:/...` form.

Output and the log (`mapsave.txt`, channel `mapsave`) go to the server's log folder. The hook refuses to
overwrite an existing output file, so remove or rename the old one first. A good run ends with
`SavePackage returned 1`. Anything that goes wrong is logged as `FAILED`, or the server crashes.

The placement list is plain text, one item per line:

```
mesh   <Package.Path.Mesh> x y z pitch yaw roll scaleX scaleY scaleZ
mat    <slot> <Package.Path.Material>        (applies to the mesh line above it)
move   <actor> x y z pitch yaw roll
scale  <actor> scaleX scaleY scaleZ
delete <actor>
start  x y z pitch yaw roll                  (moves every PlayerStart)
sun    x y z pitch yaw roll brightness
sky    x y z pitch yaw roll brightness
```

## 8. Installing a map

Copy the `.ut3` under its new name into `tggame/CookedPC/Maps/TestMapsCHUK/` on **both** the server and
every client. The file name is the map name. No client patch was needed for the maps we tried.

The server looks up map settings in `server.db` by exact map name, so a renamed map starts with none:

- `map_object_config` (spawn tables, teams, respawn, devices): copy the original map's rows under the new name.
  Object IDs survive the save, so they still match. Confirmed with `CPLabEdit` (162 rows).
- `map_game_info` (mission time, overtime, name, loading screen): without a row the server uses defaults
  (15 minutes, 4 minutes overtime, Commonwealth HQ name and loading screen).

```
INSERT INTO map_object_config(map_object_id,column_name,value,variant_group,variant_id,weight,map_name)
  SELECT map_object_id,column_name,value,variant_group,variant_id,weight,'<NewMap>'
  FROM map_object_config WHERE map_name='<OriginalMap>';
```

Not done yet: registering custom maps in the database and hiding them from players who don't have them.
The plan is to reuse the existing DLC gating.

## 9. How the save hook works (for developers)

Code: `src/GameServer/Utils/MapSaveTest/`, called at the end of `GameEngine__Init`. Addresses are for our
`GlobalAgenda.exe`, image base `0x10900000`.

| Problem | Solution |
|---|---|
| `UWorld::SaveWorld` (`0x10bedb90`) asserts outside the editor | Call `UObject::SavePackage` (`0x11367840`) directly |
| A server skips client-only objects when loading | `GIsClient = 1` during the load |
| Seek-free loading frees texture data before the save | `GUseSeekFreeLoading = 0` during the load |
| Pre-save uses the default material, which a server never loads | Load `EngineMaterials.DefaultMaterial` first |
| Loading terrain (51 of 245 client maps) uses `GEngine->TerrainErrorMaterial`, which a server never loads; crashes at `0x1125ce4a` | Load `EngineMaterials.MaterialError_Mat` first (`push_Ravine_P` saves with this) |
| Terrain pre-save compiles shaders missing from the cache and crashes at `0x10d9b667` (`Raid_Commonwealth_Facility_P`) | Set `GForceMinimalShaderCompilation` (`0x1343393c`) during the save (not run yet) |
| Pre-save crashes on a null `Actor.WorldInfo` | Set it on every actor from `Actors[0]` |
| Loading throws away half of the baked lighting | Patch the branches at `0x111515c7`, `0x11152173`, `0x1115219f` during the load |
| Pre-save clears stored decal geometry | `GIsUCC = 1` during the save |
| Client assert `BulkDataOffsetInFile == Ar.Tell()` on lightmaps | Patch `FUntypedBulkData::Serialize` (`0x1134b151`, `15e`, `16b`, `178`) during the save, so data in separate files keeps its real location |
| SDK `UWorld::PersistentLevel` reads null | Find `PersistentLevel` by name inside the world |

All code patches check the original bytes first and are undone afterwards. The level's actor list is at `ULevelBase + 0x3C`.

New actors: `StaticConstructObject` with the level as outer, set the fields, call `InitExecution`
(`0x112d4050`), append to the actor list.

Compared with the original `1P_CPLab01_P`, the first complete re-save kept all 5,815 actors in order, all
278 game objects, all 622 attachments and all 3,102 path links. Known leftover: the texture streaming list is
rebuilt and shorter. We have not noticed an effect in the game.

`open_map.py` drops the baked data of static mesh and decal components because UDK cannot parse the game's
layout for it.

Trees (`SpeedTreeComponent`) hold baked lighting too: at version 584 UDK expects four lightmaps there, so `open_map.py`
writes four empty ones. Without that UDK stops with "Serial size mismatch" (first seen in `3P_Beachhead2_P`). Under Wine such
an error shows up as a .NET `AccessViolationException`; the real message is in `UDKGame/Logs/Launch.log`.

A component can have an empty property list when it inherits everything from a prefab archetype (5 meshes in
`push_Ravine_P`). Its baked data must still be dropped, or UDK stops with "Serial size mismatch".

## How a payload map is built (read from `push_Ravine_P`)

- `TgObjectiveAttachActor`: the payload itself.
- 3 x `TgMissionObjective_Escort`, priority 1-3. All attach to the same payload (`r_AttachedActor`) and each owns a
  slice of the route's timeline (`m_fStartTime`/`m_fStopTime`: 0-90, 90-180, 180-270).
- One Matinee (`SeqAct_Interp` + `InterpData`) moves the payload along one `InterpTrackMove`: 44 position keys,
  270 s, `IMF_RelativeToInitial` (positions are offsets from where the payload is placed), about 15,200 units long.
- 3 x `TgSeqEvent_ObjectiveMatineeCommander`, one per objective: Play/Reverse/Stop/Pause/ChangeDir go to that Matinee.
- 2 x `TgSeqEvent_ObjectiveCaptured` (first two checkpoints): destroy something and change the music.
- Mode: `map_game_info.game_class = TgGame.TgGame_Escort`.

All `Push_*` maps and `HEX_AVA_Push_Factory1_P` / `HEX_AVA_Push_Lab1_P` have the same 3 objectives, 1 payload and
3 commander events. `HEX_AVA_2pt_Theft_*` have one escort and one proximity objective.

### Changing the route

Routes are written in map coordinates (`frame world` line, `MoveFrame = IMF_World`), not relative to the start like the original
tracks. The engine re-anchors a relative track to the payload's current transform on every restart (`CalcInitialTransform`),
so a restart after a checkpoint on a slope or turn leaves a permanent lean. Confirmed in the game 2026-12-23: the permanent lean is gone.

`mapmaker.py route <NewMap>` writes `payload_route.t3d`: one `Note` per route point, tagged `Payload_010`, `Payload_020`...
To add a point, duplicate a marker and change its `Tag` to a number in between, such as `Payload_021`. (Older files used
`Payload_01`, `Payload_02`; those still work and count as 010, 020.)
Import it in UDK into the edited map, then move, duplicate or delete markers and build as usual. `payload.py` turns the
markers back into track keys and the hook (`SetRoute`) replaces the keys of the original track. The start, the checkpoints
and the end can't be deleted, and the start can't be moved. Each stretch between checkpoints keeps its total time, at an
even pace. The payload faces along each stretch and tilts with it, as in the original maps; `payload.follow_path`
adds a key 100 units before and after each marker, so it turns and tilts there. It must face its direction of travel on a slope:
tilt is applied around the facing, so a payload facing elsewhere leans sideways (built and played 2026-12-23, but the capture ring still leaned, see below). The payload and its escort objectives must also start with the same rotation:
the engine adds the payload's change in pitch and yaw to the attached objectives (`MoveActor`, no hard attach), so with
objectives at yaw 0 under a payload at yaw 88 the capture ring leaned 88 degrees the wrong way (seen in the game 2026-12-23;
`transplant.py` now gives them the same yaw; confirmed fixed in the game the same day). Put a marker at the bottom and the top of each ramp. The payload ignores the ground, walls and rails, so markers need the right height.

After the import UDK asks for a new file name when saving; save under a new name and set `edited` in the project's
`project.json`. Accidental edits can be left out by listing the actor names under `ignore` in the same file.

Status: confirmed in the game on 2026-12-22: the payload followed a moved stretch of the ravine route. Adding extra markers is not tried in the game yet. The route is
found in `push_Ravine_P` and `Push_Toxicity`; the other payload maps wire it differently and are refused for now.

### Giving a map without a payload one (confirmed in the game 2026-12-23 with `3P_Beachhead2_P`)

`mapmaker.py payload <NewMap> [--from push_Ravine_P]` is for maps with ordered `TgMissionObjective_Proximity` points, as many
as the donor has payload stages (3). It writes `payload_route.t3d` with a first route: a start 1500 units before the first
point, then the bot path network through the capture points. Import, drag and build as above. START, CHECKPOINT and END
markers can be moved but not deleted; the payload is placed at START, facing the next marker. Each stage keeps the
donor's 90 seconds, so longer stages move faster.

`build` then has the game load both maps and move objects between them (`UObject::Rename`): `take` for actors (payload,
its light, 3 escort objectives), `script` for the Matinee and commander events, `replace` to delete a capture point and hand its
script events to an escort objective. Moved objects are numbered from 900 (`transplant.py`, `TakeFromDonor`/`ReplaceActor`).
Play the result with `TgGame.TgGame_Escort`.

## 10. What a community release still needs

1. **Play-test the rest of workflow B:** scaling an existing mesh and moving bot factories.
2. **Try everything on Windows:** UDK, the Python tools and the save step.
3. ~~Remove the `unrealscript/` dependency.~~ Done: `open_map.py` uses `stand_ins.json`, which covers every actor
   class placed in the client's 245 maps, and stops if it meets an unknown one.
4. **A save step without a server setup.** Mappers should not have to build the DLL or run a server by hand.
   Options: a small "map builder" download with one command, or an upload service that we run.
5. **Easier to use:** `mapmaker.py` covers existing maps, but from-scratch maps still need separate steps. Ideally a small window.
6. **Map registration, DLC flag and distribution** to players and server hosts, plus a review step for submitted maps.
7. **Game actors:** adding spawns, objectives and bot factories. Without these, new maps can't be proper missions.
8. **Lighting and bot paths** for new or moved geometry.
9. **A guide with screenshots** for people who have never used UDK.

Please don't distribute the patched game packages. Each mapper should create them from their own game
install with `prepare_packages.py`.
