# B3 · AeroValley World Builder

Open **L_AeroValley** in the tracked `unreal/AeroSentineal 5.8 - 5` project. It contains a roughly
2 km × 2 km Landscape, the river, three road splines with mesh surfaces, two bridges, a
village and a functional drone dock. The distant ridges and tea plots appear when you
press **Play** with the Darjeeling Highlands profile enabled. [Windows build and playback](../README.md#play-the-darjeeling-highlands-on-windows)

## 1. Find the part of the world you want to edit

In Unreal, stop **Play** and open **Window → World Partition → World Partition Editor**.
Select the area you want to edit and choose **Load Region from Selection**. The map already
uses World Partition. Keep scenery spatially loaded so the engine can stream it by location.
The weather director, lights, and fog are global actors and should stay loaded together.
[Epic's World Partition guide](https://dev.epicgames.com/documentation/en-us/unreal-engine/world-partition-in-unreal-engine)

In **Edit → Plugins**, enable **Python Editor Script Plugin** and restart Unreal if prompted.
Open **Window → Output Log** and change the input dropdown from **Cmd** to **Python**. Run
the import once, then run a `focus` command to move the editor camera.

```python
import aero_world_builder as world_builder
world_builder.focus("dock")
world_builder.focus("river")
```

The other landmark names are `village`, `main`, `ridge`, and `forest`. The camera moves in
the editor viewport. The drone's in-flight camera is controlled by the simulation.

## 2. Edit the Landscape, water, roads, and buildings

| To edit | Find in Unreal |
|---|---|
| Ground slope or terrain height | Use **Landscape → Sculpt** on `Terrain_AeroValley001`. Check nearby houses and road edges after changing heights. |
| River shape or appearance | `River_Centreline` defines the route. `River_Water_Surface_*` are the visible mesh sections. Edit the sections when changing the route. |
| Main, ridge, or forest road | `Road_Main`, `Road_Ridge`, and `Road_Forest` contain the reference splines. Their `_Surface` and `_Bridge` actors are separate geometry. Moving a spline point alone leaves the geometry in its previous position. |
| Village buildings and props | Search `Village_House_` in the Outliner. Add new static mesh assets through the Content Browser or place them with the command below. |
| Takeoff and landing location | Select `DroneDockingStation_Village`. If you relocate it, move its authored airframe with it so the station can adopt it on startup. |

To place an upright prop with its base on the Landscape, run the following in the Python input.
The coordinates are local Unreal world metres. The command uses Landscape collision underneath
the point, so rooftops and bridges do not affect the placement height.

```python
world_builder.place_mesh("/Game/AeroSentinel/World/Vegetation/SM_Veg_Boulder", 370, 1293, yaw=25)
```

Use **Ctrl+Z** to undo. Save the level when the placement looks right. World Partition stores
many actors in their own packages. Include the corresponding `__ExternalActors__` files with
map changes when committing. [Epic's One File Per Actor guide](https://dev.epicgames.com/documentation/en-us/unreal-engine/one-file-per-actor-in-unreal-engine)

## 3. Check the map and fly it

Run this in the Python input after saving your edits.

```python
print(world_builder.inspect_world())
```

The report checks Landscape collision under the dock, the drone and patrol zones, the global
weather director, and mesh and spline coverage for the village, river, roads, and bridges. Look for an empty `problems`
list. It temporarily loads the authored World Partition actors to include cells outside the
current editor view. Then press **Play** and confirm that the drone leaves the pad and takes
the intended patrol route. During Play, `aero.Weather rain` in the game console lets you check
the route and its scenery in rain. Unreal runs this check and flight on its own.

To check the saved map from PowerShell, run the audit through the editor commandlet.

```powershell
$project = (Resolve-Path '.\unreal\AeroSentineal 5.8 - 5\AeroSentineal.uproject').Path
$audit = (Resolve-Path '.\unreal\AeroSentineal 5.8 - 5\Content\Python\aero_world_builder.py').Path
$editor = Join-Path $env:ProgramFiles 'Epic Games\UE_5.8\Engine\Binaries\Win64\UnrealEditor-Cmd.exe'
& $editor $project '-run=pythonscript' "-script=$audit" '-EnablePlugins=PythonScriptPlugin' '-unattended' '-nullrhi' '-stdout'
```
