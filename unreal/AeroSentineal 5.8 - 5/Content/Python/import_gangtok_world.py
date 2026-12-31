"""Import the world built by Blender/scripts/build_gangtok_world.py and assemble L_Gangtok.

    UnrealEditor-Cmd AeroSentineal.uproject -ExecutePythonScript=<path to this file> -unattended -nullrhi
        -EnablePlugins=PythonScriptPlugin,EditorScriptingUtilities

Meshes, textures and the level's contents are replaced on every run. Materials are only created when
missing. Set GANGTOK_LEVEL_ONLY=1 to rebuild the level from meshes that are already imported.
"""
import json
import math
import os

import unreal

PROJECT = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_dir())
SOURCE = os.path.join(PROJECT, "Blender/exports/Gangtok")
TARGET = "/Game/AeroSentinel/World/Gangtok"
LEVEL = "/Game/AeroSentinel/World/Levels/L_Gangtok"
SCREEN = {"terrain": [1.0, 0.55, 0.28, 0.13], "built": [1.0, 0.45, 0.16], "kit": [1.0, 0.16, 0.055], "far": [1.0]}
CULL = {"Shrub": (18000, 24000), "Boulder": (32000, 42000), "Pole": (45000, 60000)}     # cm; trees below
TREE_CULL = (220000, 260000)

MATERIALS = "/Game/AeroSentinel/Disaster/World"              # DefaultEngine.ini redirects the first version of these here
SURFACE = "/Game/AeroSentinel/Disaster/MPC_AeroSurface"     # made by generate_weather_materials.py
WEATHERED = """
float3 c = In.rgb; float rough = In.a, flat = saturate(Up.z);
// Wet ground is darker and a little shinier. Soaked soil and grass stay rough: a mirror would show the sky as snow.
float wet = Wetness * lerp(.45, 1, flat);
c *= lerp(1, .55, wet); rough = lerp(rough, max(rough * .62, .45), wet);
// Fire leaves black ground and stumps behind, with grey ash between.
float2 toFire = Pos.xy - Burn.xy;
float burnt = Burn.w * saturate((Burn.z - length(toFire) + (Fleck.r - .5) * 900) / 500);
c = lerp(c, lerp(float3(.007,.006,.0055), float3(.040,.037,.035), Fleck.b * flat), burnt * .94); rough = lerp(rough, .96, burnt);
// Snow settles on what faces the sky, thin patches first.
float cover = saturate((Snow * 1.5 - (1 - smoothstep(.25, .75, Up.z)) - (1 - Fleck.g) * .45) * 3) * step(.02, Snow);
c = lerp(c, float3(.80,.83,.88), cover * (1 - burnt * .7)); rough = lerp(rough, .72, cover);
return float4(c, rough);"""

assets, mel = unreal.EditorAssetLibrary, unreal.MaterialEditingLibrary
tools = unreal.AssetToolsHelpers.get_asset_tools()
meshes = unreal.get_editor_subsystem(unreal.StaticMeshEditorSubsystem)
actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
with open(os.path.join(SOURCE, "world.json"), encoding="utf-8") as handle:
    WORLD = json.load(handle)


def cm(p):
    """Blender metres, Y north, to Unreal centimetres, Y south."""
    return unreal.Vector(p[0] * 100, -p[1] * 100, p[2] * 100)


def run_import(filename, options=None):
    task = unreal.AssetImportTask()
    task.filename, task.destination_path, task.options = os.path.join(SOURCE, filename), TARGET, options
    task.automated = task.replace_existing = task.replace_existing_settings = True
    tools.import_asset_tasks([task])
    asset = assets.load_asset(f"{TARGET}/{os.path.splitext(filename)[0]}")
    if asset is None:
        raise RuntimeError(f"Import produced no asset for {filename}")
    return asset


def texture(name):
    if ONLY_LEVEL:
        return assets.load_asset(f"{TARGET}/{name}")
    tex = run_import(name + ".png")
    # Distance and mask data: BC7 keeps the gradients that BC1 would band.
    tex.set_editor_property("compression_settings", unreal.TextureCompressionSettings.TC_BC7)
    tex.set_editor_property("srgb", False)
    assets.save_loaded_asset(tex)
    return tex


# ------------------------------------------------------------------ materials
class Graph:
    def __init__(self, name):
        path, self.y = f"{MATERIALS}/{name}", 0
        if assets.does_asset_exist(path):
            self.mat = assets.load_asset(path)
            mel.delete_all_material_expressions(self.mat)
        else:
            self.mat = tools.create_asset(name, MATERIALS, unreal.Material, unreal.MaterialFactoryNew())

    def node(self, kind, **props):
        n = mel.create_material_expression(self.mat, getattr(unreal, "MaterialExpression" + kind), -900, self.y)
        self.y += 180
        for k, v in props.items():
            n.set_editor_property(k, v)
        return n

    def wire(self, a, pin, b, name):
        if not mel.connect_material_expressions(a, pin, b, name):
            raise RuntimeError(f"Material link failed: {pin} -> {name}")

    def sample(self, tex, scale=1.0):
        s = self.node("TextureSample", texture=tex, sampler_type=unreal.MaterialSamplerType.SAMPLERTYPE_LINEAR_COLOR)
        self.wire(self.node("TextureCoordinate", u_tiling=scale, v_tiling=scale), "", s, "UVs")
        return s

    def leaves(self):
        s = self.node("TextureSample", texture=TEX["Noise"], sampler_type=unreal.MaterialSamplerType.SAMPLERTYPE_LINEAR_COLOR)
        uv = self.custom("return float2(Pos.x + Pos.y * .61, Pos.z * 1.1 + Pos.y * .37) / 1400;", {"Pos": (self.node("WorldPosition"), "")}, "CMOT_FLOAT2")
        self.wire(uv, "", s, "UVs")
        return s

    def custom(self, code, inputs, output="CMOT_FLOAT4"):
        n, pins = self.node("Custom"), []
        for name in inputs:
            pin = unreal.CustomInput()
            pin.set_editor_property("input_name", name)
            pins.append(pin)
        n.set_editor_property("inputs", pins)
        n.set_editor_property("output_type", getattr(unreal.CustomMaterialOutputType, output))
        n.set_editor_property("code", code)
        for name, (source, pin) in inputs.items():
            self.wire(source, pin, n, name)
        return n

    def finish(self, surface):
        """surface: RGB colour, A roughness. Rain, snow and fire change it on the way out."""
        if assets.does_asset_exist(SURFACE):
            state = {n: (self.node("CollectionParameter", collection=assets.load_asset(SURFACE), parameter_name=n), "") for n in ("Wetness", "Snow", "Burn")}
            surface = self.custom(WEATHERED, {"In": (surface, ""), "Up": (self.node("VertexNormalWS"), ""), "Pos": (self.node("WorldPosition"), ""),
                                              "Fleck": (self.sample(TEX["Noise"], 1.7), "RGB"), **state})
        for code, kind, prop in (("return S.rgb;", "CMOT_FLOAT3", "MP_BASE_COLOR"), ("return S.a;", "CMOT_FLOAT1", "MP_ROUGHNESS")):
            n = self.custom(code, {"S": (surface, "")}, kind)
            if not mel.connect_material_property(n, "", getattr(unreal.MaterialProperty, prop)):
                raise RuntimeError("Material output link failed")
        mel.connect_material_property(self.node("Constant", r=0.25), "", unreal.MaterialProperty.MP_SPECULAR)
        mel.recompile_material(self.mat)
        if not assets.save_loaded_asset(self.mat, False):
            raise RuntimeError(f"Could not save {self.mat.get_name()}; is the project open elsewhere?")
        return self.mat


def material(name, build):
    path = f"{MATERIALS}/{name}"
    return assets.load_asset(path) if assets.does_asset_exist(path) else build(Graph(name))


def terrain_material(g):
    ways, broad, fine = g.sample(TEX["Ways"]), g.sample(TEX["Noise"], 70), g.sample(TEX["Noise"], 900)
    return g.finish(g.custom("""
// Cover: R woodland, G farm and gardens, B bare rock. Ways holds signed distances: paved, footpath, water.
float n = Broad.r * 0.65 + Fine.r * 0.35, d = Fine.g;
float3 c = lerp(float3(.055,.080,.026), float3(.120,.125,.048), saturate(n * 1.5 - .25));
c = lerp(c, lerp(float3(.026,.040,.016), float3(.052,.060,.028), d), Cover.r);
float step = Pos.z / 240.0, w = fwidth(step), terrace = smoothstep(.62, .80, frac(step)) * saturate(1.4 - w * 3);
float3 field = lerp(float3(.135,.140,.048), float3(.205,.170,.075), Broad.g);
c = lerp(c, field * (1 - .5 * terrace), Cover.g * .62);
c = lerp(c, lerp(float3(.105,.098,.085), float3(.255,.238,.205), Fine.r * .6 + Broad.b * .4), saturate(Cover.b * 1.5 - .5 * d));
float rough = .92;
float3 m = (Ways.rgb - .5) * 16;
float3 aa = max(fwidth(m), .12);
float path = saturate((m.y + .1) / aa.y + .5);
c = lerp(c, lerp(float3(.17,.13,.09), float3(.25,.20,.15), d), path * .9);
float verge = saturate((m.x + 1.1 + d * .8) / max(aa.x, .4));
c = lerp(c, lerp(float3(.19,.165,.13), float3(.27,.24,.19), d), verge * .85);
float water = saturate((m.z + (d - .5) * 1.4) / max(aa.z, .3) + .5);
float foam = saturate((.93 - Up.z) * 9 + (Fine.b - .55) * 2.2);
c = lerp(c, lerp(float3(.022,.040,.036), float3(.62,.68,.68), foam * .8), water); rough = lerp(rough, .14 + .5 * foam, water);
float road = saturate(m.x / aa.x + .5), edge = road * saturate(1 - abs(m.x - .32) / max(aa.x, .07)) * saturate(1.2 - aa.x * 1.5);
c = lerp(c, lerp(float3(.040,.040,.042), float3(.070,.069,.067), Fine.r), road); rough = lerp(rough, .78, road);
c = lerp(c, .42, edge * .55 * step(.35, d));
return float4(c, rough);""".replace("float step = ", "float lvl = ").replace("fwidth(step)", "fwidth(lvl)").replace("frac(step)", "frac(lvl)"),
        {"Cover": (g.node("VertexColor"), ""), "Ways": (ways, "RGB"), "Broad": (broad, "RGB"), "Fine": (fine, "RGB"),
         "Pos": (g.node("WorldPosition"), ""), "Up": (g.node("VertexNormalWS"), "")}))


def built_material(g):
    return g.finish(g.custom("""
// Pattern.x: below .3 plain, near .5 ribbed roofing, above .7 a facade of windows. Colour is the paint.
float3 c = Paint.rgb * lerp(.80, 1.06, Dirt.r); float rough = .85;
float tin = step(.3, Pattern.x) * step(Pattern.x, .7), wall = step(.7, Pattern.x);
float rib = UV.x * 5, fade = saturate(1.3 - fwidth(rib) * 2);
c *= 1 - tin * fade * .38 * pow(abs(sin(rib * 3.14159)), 6); rough = lerp(rough, .48, tin);
float below = step(UV.y, 0), glass = Facade.r * wall * (1 - below), trim = Facade.g * wall * (1 - below);
c *= lerp(1, Facade.b, wall * (1 - below)); c = lerp(c, .55, trim);
c = lerp(c, lerp(float3(.018,.026,.032), float3(.05,.07,.08), Dirt.g), saturate(glass)); rough = lerp(rough, .12, saturate(glass));
return float4(c, rough);""", {"Paint": (g.node("VertexColor"), ""), "Pattern": (g.node("TextureCoordinate", coordinate_index=1), ""), "UV": (g.node("TextureCoordinate"), ""),
                             "Facade": (g.sample(TEX["Facade"]), "RGB"), "Dirt": (g.sample(TEX["Noise"], 1.3), "RGB")}))


def foliage_material(g):
    g.mat.set_editor_property("used_with_instanced_static_meshes", True)
    return g.finish(g.custom("""
// Leaf clumps from noise projected along the face, so low-polygon crowns do not read as flat shapes.
float3 tint = lerp(float3(.78,.88,.72), float3(1.25,1.12,.90), Random);
float leaf = Leaf.b * .55 + Leaf.g * .45;
return float4(Paint.rgb * tint * lerp(.75, 1.2, frac(Random * 7.31)) * lerp(.35, 1.6, smoothstep(.25, .75, leaf)), .9);""",
                             {"Leaf": (g.leaves(), "RGB"), "Paint": (g.node("VertexColor"), ""), "Random": (g.node("PerInstanceRandom"), "")}))


def far_material(g):
    return g.finish(g.custom("return float4(Paint.rgb, .95);", {"Paint": (g.node("VertexColor"), "")}))


# ------------------------------------------------------------------ meshes
def import_mesh(name, info, mat):
    ui = unreal.FbxImportUI()
    ui.import_mesh, ui.import_as_skeletal, ui.import_animations = True, False, False
    ui.import_materials = ui.import_textures = False
    ui.mesh_type_to_import = unreal.FBXImportType.FBXIT_STATIC_MESH
    data = ui.static_mesh_import_data
    # Without auto_generate_collision the importer also ignores the authored UCX_ hulls.
    data.combine_meshes, data.auto_generate_collision, data.generate_lightmap_u_vs = True, info["hulls"] > 0, False
    data.normal_import_method = unreal.FBXNormalImportMethod.FBXNIM_IMPORT_NORMALS
    data.vertex_color_import_option = unreal.VertexColorImportOption.REPLACE
    asset = run_import(name + ".fbx", ui)
    asset.set_editor_property("support_ray_tracing", False)
    for lod in range(1, info["lods"]):
        if meshes.import_lod(asset, lod, os.path.join(SOURCE, f"{name}_LOD{lod}.fbx")) != lod:
            raise RuntimeError(f"{name}: LOD{lod} did not import")
    for lod in range(info["lods"]):
        build = meshes.get_lod_build_settings(asset, lod)
        build.set_editor_property("generate_lightmap_u_vs", False)
        build.set_editor_property("distance_field_resolution_scale", 0.0)
        # One 0-1 UV square spans five kilometres of terrain; half floats would smear its roads.
        build.set_editor_property("use_full_precision_u_vs", info["kind"] in ("terrain", "built"))
        meshes.set_lod_build_settings(asset, lod, build)
    for slot in range(len(asset.static_materials)):
        asset.set_material(slot, mat)
    meshes.set_lod_screen_sizes(asset, SCREEN[info["kind"]][:info["lods"]])
    if info["kind"] == "terrain":
        asset.get_editor_property("body_setup").set_editor_property("collision_trace_flag", unreal.CollisionTraceFlag.CTF_USE_COMPLEX_AS_SIMPLE)
    hulls = meshes.get_convex_collision_count(asset)
    if hulls != info["hulls"]:
        raise RuntimeError(f"{name}: {info['hulls']} collision hulls authored, {hulls} imported")
    got = [asset.get_num_triangles(i) for i in range(asset.get_num_lods())]
    if len(got) != info["lods"] or got[0] < 0.97 * info["tris"][0]:
        raise RuntimeError(f"{name}: triangles {got}, authored {info['tris']}")
    assets.save_loaded_asset(asset, False)
    return got


# ------------------------------------------------------------------ level
def spawn(cls, label, at, folder, yaw=0.0):
    a = actors.spawn_actor_from_class(cls, at, unreal.Rotator(roll=0, pitch=0, yaw=yaw))
    a.set_actor_label(label)
    a.set_folder_path(folder)
    return a


def place(name, info):
    kind, far = info["kind"], info["kind"] == "far"
    a = spawn(unreal.StaticMeshActor, name, cm(info["at"]), "Gangtok/" + kind.capitalize())
    c = a.static_mesh_component
    c.set_static_mesh(assets.load_asset(f"{TARGET}/{name}"))
    c.set_editor_property("affect_distance_field_lighting", False)
    if kind == "terrain":
        c.set_editor_property("component_tags", ["AeroTerrain"])
    if far:
        c.set_collision_enabled(unreal.CollisionEnabled.NO_COLLISION)
        c.set_cast_shadow(False)


def component(actor, cls):
    sub = unreal.get_engine_subsystem(unreal.SubobjectDataSubsystem)
    lib = unreal.SubobjectDataBlueprintFunctionLibrary
    root = sub.k2_gather_subobject_data_for_instance(actor)[0]
    handle, why = sub.add_new_subobject(unreal.AddNewSubobjectParams(parent_handle=root, new_class=cls))
    c = lib.get_associated_object(sub.k2_find_subobject_data_from_handle(handle))
    if c is None:
        raise RuntimeError(f"Could not add a component: {why}")
    return c


def scatter():
    dock, groups = WORLD["dock"]["at"], {}
    for name, rows in WORLD["scatter"].items():
        for r in rows:
            near = math.hypot(r[0] - dock[0], r[1] - dock[1]) < WORLD["near"]
            tile = (int((r[0] + WORLD["half"]) // 640), int((r[1] + WORLD["half"]) // 640))
            groups.setdefault(tile, {}).setdefault((name, near), []).append(r)
    total = 0
    for (i, j), parts in sorted(groups.items()):
        a = spawn(unreal.Actor, f"Scatter_{i}{j}", unreal.Vector(), "Gangtok/Scatter")   # instances are in world space
        for (name, near), rows in sorted(parts.items()):
            c = component(a, unreal.HierarchicalInstancedStaticMeshComponent)
            c.set_static_mesh(assets.load_asset(f"{TARGET}/SM_Gangtok_{name}"))
            tree = name not in CULL
            start, end = CULL.get(name, TREE_CULL)
            c.set_cull_distances(start, end)
            solid = near and name != "Shrub"
            c.set_collision_profile_name("BlockAll" if solid else "NoCollision")
            c.set_editor_property("cast_shadow", near and name != "Shrub")
            c.set_editor_property("affect_distance_field_lighting", False)
            c.set_editor_property("affect_dynamic_indirect_lighting", False)
            c.set_editor_property("generate_overlap_events", False)
            c.set_mobility(unreal.ComponentMobility.STATIC)
            c.add_instances([unreal.Transform(cm(r[:3]), unreal.Rotator(roll=0, pitch=0, yaw=-r[3]), unreal.Vector(r[4], r[4], r[4])) for r in rows], False, True)
            at = c.get_instance_transform(len(rows) - 1, True).translation if c.get_instance_count() == len(rows) else None
            if at is None or at.distance(cm(rows[-1][:3])) > 5:
                raise RuntimeError(f"Scatter_{i}{j} {name}: {c.get_instance_count()} of {len(rows)} instances, last at {at}")
            total += len(rows)
    return total


def lights():
    sun = spawn(unreal.DirectionalLight, "Sun_Directional", unreal.Vector(0, 0, 60000), "Lighting")
    sun.set_actor_rotation(unreal.Rotator(roll=0, pitch=-46, yaw=-35), False)
    c = sun.light_component
    c.set_mobility(unreal.ComponentMobility.MOVABLE)
    for k, v in dict(use_temperature=True, temperature=5800.0, atmosphere_sun_light=True, dynamic_shadow_distance_movable_light=60000.0).items():
        c.set_editor_property(k, v)
    spawn(unreal.SkyAtmosphere, "SkyAtmosphere", unreal.Vector(), "Lighting")
    sky = spawn(unreal.SkyLight, "SkyLight", unreal.Vector(0, 0, 60000), "Lighting")
    s = sky.get_component_by_class(unreal.SkyLightComponent)
    s.set_mobility(unreal.ComponentMobility.MOVABLE)
    s.set_editor_property("real_time_capture", True)
    spawn(unreal.ExponentialHeightFog, "HeightFog", unreal.Vector(0, 0, -60000), "Lighting")
    w = spawn(unreal.AeroWeatherDirector, "WeatherDirector", unreal.Vector(), "Simulation")


def simulation():
    geo = spawn(unreal.GeoReferencingSystem, "GeoReferencingSystem", unreal.Vector(), "Simulation")
    o = WORLD["origin"]
    for k, v in dict(projected_crs="EPSG:32645", origin_at_planet_center=False, origin_location_in_projected_crs=False,
                     origin_latitude=o["lat"], origin_longitude=o["lon"], origin_altitude=o["alt"]).items():
        try:
            geo.set_editor_property(k, v)
        except Exception as exc:        # applied from DefaultGame.ini at play time in any case
            unreal.log_warning(f"GANGTOK georeference {k}: {exc}")
    # Without the project's game mode Unreal spawns its default ball-shaped pawn on top of the docked drone.
    settings = unreal.get_editor_subsystem(unreal.UnrealEditorSubsystem).get_editor_world().get_world_settings()
    settings.set_editor_property("default_game_mode", unreal.AeroSentinealGameModeBase)
    dock = cm(WORLD["dock"]["at"])
    spawn(unreal.AeroDockingStation, "DroneDockingStation_Gangtok", dock + unreal.Vector(0, 0, 25), "Simulation")
    spawn(unreal.PlayerStart, "PlayerStart_Dock", dock + unreal.Vector(0, 0, 120), "Simulation")
    names = dict(Forest=("FOREST", "Forest", 0), RiverFloodplain=("RIVER_FLOODPLAIN", "River Floodplain", 10), Village=("VILLAGE", "Village", 5),
                 Hilly=("HILLY", "Hilly Region", 0), Industrial=("INDUSTRIAL", "Industrial", 6))
    for key, (enum, label, priority) in names.items():
        z = WORLD["zones"][key]
        a = spawn(unreal.AeroZoneVolume, "Zone_" + key, cm(z["centre"]), "Simulation/Zones")
        a.set_editor_property("zone_id", getattr(unreal.AeroZoneId, enum))
        a.set_editor_property("zone_display_name", label)
        a.set_editor_property("priority", priority)
        a.get_editor_property("zone_bounds").set_box_extent(unreal.Vector(z["half"] * 100, z["half"] * 100, 40000))


def build_level():
    if assets.does_asset_exist(LEVEL):
        levels.load_level(LEVEL)
        actors.destroy_actors([a for a in actors.get_all_level_actors() if not isinstance(a, (unreal.WorldSettings, unreal.Brush))])
    elif not levels.new_level(LEVEL, False):
        raise RuntimeError("Could not create the level")
    for name, info in WORLD["meshes"].items():
        if info["kind"] != "kit":
            place(name, info)
    count = scatter()
    lights()
    simulation()
    if not levels.save_current_level():
        raise RuntimeError("Could not save the level")
    unreal.log(f"GANGTOK level saved: {len(actors.get_all_level_actors())} actors, {count} instances")


ONLY_LEVEL = os.environ.get("GANGTOK_LEVEL_ONLY") == "1"
TEX = {k: texture("T_Gangtok_" + k) for k in ("Ways", "Facade", "Noise")}
MAT = dict(terrain=material("M_Gangtok_Terrain", terrain_material), built=material("M_Gangtok_Built", built_material),
           kit=material("M_Gangtok_Foliage", foliage_material), far=material("M_Gangtok_Far", far_material))
MATERIALS_ONLY = os.environ.get("GANGTOK_MATERIALS_ONLY") == "1"
if not ONLY_LEVEL and not MATERIALS_ONLY:
    for mesh_name, mesh_info in WORLD["meshes"].items():
        triangles = import_mesh(mesh_name, mesh_info, MAT[mesh_info["kind"]])
        if mesh_info["kind"] in ("kit", "far"):
            unreal.log(f"GANGTOK {mesh_name} triangles {triangles}")
if not MATERIALS_ONLY:
    build_level()
    unreal.log("GANGTOK import complete")
