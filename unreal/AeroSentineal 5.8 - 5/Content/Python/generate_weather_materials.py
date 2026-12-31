"""Create the hazard materials and make the Gangtok materials react to rain, snow and fire.

    UnrealEditor-Cmd AeroSentineal.uproject -ExecutePythonScript=<path to this file> -unattended -nullrhi
        -EnablePlugins=PythonScriptPlugin,EditorScriptingUtilities

Safe to run again: materials are rebuilt in place, so everything that uses them keeps working.
"""
import os

import unreal

os.environ["GANGTOK_MATERIALS_ONLY"] = "1"
import import_gangtok_world as world  # noqa: E402

FOLDER = "/Game/AeroSentinel/Disaster"
Graph, mel, assets, tools = world.Graph, world.mel, world.assets, world.tools
Property = unreal.MaterialProperty


class Hazard(Graph):
    """A material of the Disaster folder, emptied first when it already exists."""

    def __init__(self, name, **settings):
        path = f"{FOLDER}/{name}"
        self.y = 0
        if assets.does_asset_exist(path):
            self.mat = assets.load_asset(path)
            mel.delete_all_material_expressions(self.mat)
        else:
            self.mat = tools.create_asset(name, FOLDER, unreal.Material, unreal.MaterialFactoryNew())
        for key, value in settings.items():
            self.mat.set_editor_property(key, value)

    def piece(self):
        """The four numbers each instance carries: colour and strength."""
        value = self.node("PerInstanceCustomData3Vector", data_index=0)
        strength = self.node("PerInstanceCustomData", data_index=3)
        return {"Colour": (value, ""), "Strength": (strength, "")}

    def outputs(self, surface, **links):
        """surface packs colour in RGB and one more number in A; links maps outputs to code reading it."""
        for prop, (code, kind) in links.items():
            node = self.custom(code, {"S": (surface, "")}, kind)
            if not mel.connect_material_property(node, "", getattr(Property, prop)):
                raise RuntimeError(f"Material output link failed: {prop}")
        mel.recompile_material(self.mat)
        if not assets.save_loaded_asset(self.mat, False):
            raise RuntimeError(f"Could not save {self.mat.get_name()}; is the project open elsewhere?")


RGB, ONE = "CMOT_FLOAT3", "CMOT_FLOAT1"
NOISE = {"texture": world.TEX["Noise"], "sampler_type": unreal.MaterialSamplerType.SAMPLERTYPE_LINEAR_COLOR}


def noise(g, code, inputs):
    sample = g.node("TextureSample", **NOISE)
    g.wire(g.custom(code, inputs, "CMOT_FLOAT2"), "", sample, "UVs")
    return sample, "RGB"


def puff():
    """Smoke and dust: a sphere whose rim fades to nothing and whose body is eaten away by noise."""
    g = Hazard("M_AeroHazardPuff", used_with_instanced_static_meshes=True, blend_mode=unreal.BlendMode.BLEND_TRANSLUCENT,
               shading_model=unreal.MaterialShadingModel.MSM_UNLIT)
    pos, clock = (g.node("WorldPosition"), ""), (g.clock(), "")
    n = noise(g, "return float2(P.x + P.z * .7, P.y - P.z * .6) / 1900 + T.x * float2(.013, -.021);", {"P": pos, "T": clock})
    s = g.custom("""
float rim = saturate(abs(dot(normalize(N), normalize(V))));
float body = smoothstep(.05, .95, rim * rim * 1.25 - (1 - A.b) * .45);
// Lit by the hour and the weather: Clock.z is the light that falls on open ground.
return float4(Colour * lerp(.7, 1.2, A.r) * lerp(.55, 1.1, N.z * .5 + .5) * T.z * .42, saturate(body * Strength));""",
                 {"N": (g.node("VertexNormalWS"), ""), "V": (g.node("CameraVectorWS"), ""), "A": n, "T": clock, **g.piece()})
    fade = g.node("DepthFade", fade_distance_default=250.0)
    g.wire(g.custom("return S.a;", {"S": (s, "")}, ONE), "", fade, "Opacity")
    mel.connect_material_property(fade, "", Property.MP_OPACITY)
    g.outputs(s, MP_EMISSIVE_COLOR=("return S.rgb;", RGB))


def flame():
    """A tongue of fire: hot at the foot, torn apart by rising noise towards its tip."""
    g = Hazard("M_AeroHazardFlame", used_with_instanced_static_meshes=True, blend_mode=unreal.BlendMode.BLEND_TRANSLUCENT,
               shading_model=unreal.MaterialShadingModel.MSM_UNLIT, two_sided=False)
    pos, clock, piece = (g.node("WorldPosition"), ""), (g.clock(), ""), g.piece()
    n = noise(g, "return float2((P.x + P.y) / 900 + C.x * 7.3, P.z / 1100 + T.x * .85 + C.x * 3.1);", {"P": pos, "T": clock, "C": piece["Colour"]})
    s = g.custom("""
float height = 1 - UV.y;                               // 0 at the foot, 1 at the tip
float rim = saturate(abs(dot(normalize(N), normalize(V))));
float torn = rim * 1.7 - height * .95 - (1 - A.b) * .95;
float heat = saturate(torn * 2.2);
float3 c = lerp(float3(1, .10, .008), float3(1, .42, .06), saturate(heat * 1.6));
c = lerp(c, float3(1, .80, .38), saturate(heat * 2 - 1.1) * (1 - height));
return float4(c * lerp(.35, 1.5, heat) * (.6 + T.z * .8), smoothstep(.0, .35, torn) * saturate(Strength * 1.6));""",
                 {"UV": (g.node("TextureCoordinate"), ""), "N": (g.node("VertexNormalWS"), ""), "V": (g.node("CameraVectorWS"), ""),
                  "A": n, "T": clock, "Strength": piece["Strength"]})
    g.outputs(s, MP_EMISSIVE_COLOR=("return S.rgb;", RGB), MP_OPACITY=("return S.a;", ONE))


def solid():
    """Rock, rubble, walls and branches: the colour of the piece with grain over it."""
    g = Hazard("M_AeroHazardSolid", used_with_instanced_static_meshes=True)
    n = noise(g, "return float2(P.x + P.z * .8, P.y + P.z * .6) / 420;", {"P": (g.node("WorldPosition"), "")})
    s = g.custom("return float4(Colour * lerp(.55, 1.35, A.b * .6 + A.g * .4), .88);", {"A": n, "Colour": g.piece()["Colour"]})
    g.outputs(s, MP_BASE_COLOR=("return S.rgb;", RGB), MP_ROUGHNESS=("return S.a;", ONE), MP_SPECULAR=("return .25;", ONE))


def earth(name, low, high, rough):
    g = Hazard(name, two_sided=True)
    uv = (g.node("TextureCoordinate"), "")
    broad, fine = noise(g, "return UV * .8;", {"UV": uv}), noise(g, "return UV * 4.3;", {"UV": uv})
    s = g.custom(f"""
float grain = Fine.b * .6 + Broad.r * .4;
float clod = smoothstep(.35, .75, Fine.g);
return float4(Paint.rgb * lerp({low}, {high}, grain) * lerp(.82, 1.1, clod), {rough});""",
                 {"Broad": broad, "Fine": fine, "Paint": (g.node("VertexColor"), "")})
    g.outputs(s, MP_BASE_COLOR=("return S.rgb;", RGB), MP_ROUGHNESS=("return S.a;", ONE), MP_SPECULAR=("return .2;", ONE))


def water():
    """Muddy flood water: streaks and foam carried along by the current. Vertex colour holds the flow and the depth."""
    g = Hazard("M_AeroHazardWater", two_sided=True)
    vertex = g.node("VertexColor")
    uv, clock, flow = (g.node("TextureCoordinate"), ""), (g.clock(), ""), (vertex, "")
    # Two copies half a cycle apart, faded into each other, so the current never stretches the pattern.
    moving = "float2 d = (F.rg * 2 - 1) * F.b * 2; float2 a = float2(dot(UV, d.yx * float2(-1, 1)), dot(UV, d)); if (dot(d, d) < .01) a = UV; return a * float2(.55, .16) - float2(0, frac(T.x * .16 + %s) * 1.4) + %s * .37;"
    one = noise(g, moving % ("0", "0"), {"UV": uv, "T": clock, "F": flow})
    two = noise(g, moving % (".5", "1"), {"UV": uv, "T": clock, "F": flow})
    fine = noise(g, "return UV * 1.9 + T.x * float2(.05, .032);", {"UV": uv, "T": clock})
    s = g.custom("""
float w = abs(frac(T.x * .16) * 2 - 1);
float3 n = lerp(One.rgb, Two.rgb, w);
float edge = 1 - saturate(Deep * 5);
float foam = smoothstep(.60, .80, n.b * .65 + Fine.g * .35 + edge * .16);
float3 c = lerp(float3(.075,.048,.024), float3(.150,.102,.056), n.r);
return float4(lerp(c, float3(.34,.29,.22), foam * .7), lerp(.42, .75, foam));""",
                 {"One": one, "Two": two, "Fine": fine, "T": clock, "Deep": (vertex, "A")})
    g.outputs(s, MP_BASE_COLOR=("return S.rgb;", RGB), MP_ROUGHNESS=("return S.a;", ONE), MP_SPECULAR=("return .18;", ONE))


def around_the_camera():
    """Rain and snow for every camera at once: each quad is moved to its place in a box that travels with the camera."""
    g = Hazard("M_AeroFalling", blend_mode=unreal.BlendMode.BLEND_TRANSLUCENT, shading_model=unreal.MaterialShadingModel.MSM_UNLIT, two_sided=True)
    fallen = g.node("VectorParameter", parameter_name="Fallen")
    way = g.node("VectorParameter", parameter_name="Way", default_value=unreal.LinearColor(0, 0, -900, 1))
    corner, place, more = (g.node("TextureCoordinate", coordinate_index=i) for i in range(3))
    shared = {"Corner": (corner, ""), "Fallen": (fallen, ""), "Snow": (fallen, "A"), "Way": (way, ""), "Amount": (way, "A"), "More": (more, "")}
    move = g.custom("""
float box = 5000;
float3 at = (frac((float3(Place, More.x) * box + Fallen - Eye) / box) - .5) * box;      // from the camera
if (Snow > .5) at.xy += sin(More.y * 900 + Fallen.z * .02 + float2(0, 1.6)) * 18;
float far = max(length(at), 1);
float3 along = Snow > .5 ? normalize(cross(at, float3(.31, .17, 1))) : normalize(Way);
float3 side = normalize(cross(along, at));
// Never thinner than about one pixel: a thin line would flicker. The opacity makes up for it.
float wide = max(Snow > .5 ? 3.2 : .5, far * .0016), tall = Snow > .5 ? wide : 85;
float shown = More.y < Amount ? 1 : 0;
return Eye + at + shown * (side * (Corner.x - .5) * wide + along * (Corner.y - .5) * tall) - World;""",
                    {**shared, "Place": (place, ""), "Eye": (g.node("CameraPositionWS"), ""),
                     "World": (g.node("WorldPosition", world_position_shader_offset=unreal.WorldPositionIncludedOffsets.WPT_EXCLUDE_ALL_SHADER_OFFSETS), "")}, RGB)
    if not mel.connect_material_property(move, "", Property.MP_WORLD_POSITION_OFFSET):
        raise RuntimeError("Material output link failed: world position offset")
    s = g.custom("""
float near = smoothstep(80, 350, Depth), ending = 1 - smoothstep(1700, 2450, Depth);
float2 c = abs(Corner - .5) * 2;
float shape = Snow > .5 ? smoothstep(1, .3, length(c)) * .9 : (1 - c.x * .6) * smoothstep(1, .4, c.y) * lerp(.42, .20, saturate(Depth / 1800));
return float2(shape * near * ending, .03 + T.z * .55);""", {**shared, "Depth": (g.node("PixelDepth"), ""), "T": (g.clock(), "")}, "CMOT_FLOAT2")
    g.outputs(s, MP_EMISSIVE_COLOR=("return float3(.70, .76, .82) * S.g;", RGB), MP_OPACITY=("return S.r;", ONE))


def parameters():
    path = f"{FOLDER}/MPC_AeroSurface"
    if not assets.does_asset_exist(path):
        tools.create_asset("MPC_AeroSurface", FOLDER, unreal.MaterialParameterCollection, unreal.MaterialParameterCollectionFactoryNew())
    collection = assets.load_asset(path)
    if len(collection.get_editor_property("scalar_parameters")) != 2 or len(collection.get_editor_property("vector_parameters")) != 2:
        scalars, vectors = [], []
        for name in ("Wetness", "Snow"):
            p = unreal.CollectionScalarParameter()
            p.set_editor_property("parameter_name", name)
            scalars.append(p)
        for name in ("Burn", "Clock"):
            p = unreal.CollectionVectorParameter()
            p.set_editor_property("parameter_name", name)
            p.set_editor_property("default_value", unreal.LinearColor(0, 0, 0, 0))
            vectors.append(p)
        collection.set_editor_property("scalar_parameters", scalars)
        collection.set_editor_property("vector_parameters", vectors)
        assets.save_loaded_asset(collection, False)
    return collection


SURFACE = parameters()
Graph.clock = lambda g: g.node("CollectionParameter", collection=SURFACE, parameter_name="Clock")
puff()
flame()
solid()
earth("M_AeroHazardEarth", .55, 1.45, .93)
earth("M_AeroHazardSnow", .82, 1.10, .75)
water()
around_the_camera()
for name, build in (("M_Gangtok_Terrain", world.terrain_material), ("M_Gangtok_Built", world.built_material),
                    ("M_Gangtok_Foliage", world.foliage_material), ("M_Gangtok_Far", world.far_material)):
    build(Graph(name))
unreal.log("GANGTOK weather materials complete")
