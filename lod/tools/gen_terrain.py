#!/usr/bin/env python3
"""Turns Minecraft's overworld density functions (misode/mcmeta, `data` branch) into C++.
usage: gen_terrain.py <mcmeta>/data/minecraft/worldgen <out.inc>"""
import hashlib, json, sys

root = sys.argv[1]
def load(kind, name):
    return json.load(open(f"{root}/{kind}/{name.split(':', 1)[1]}.json"))

noises = []          # noise names, index = slot
def nid(name):
    if name not in noises:
        noises.append(name)
    return noises.index(name)

FLAT = ["minecraft:shift_x", "minecraft:shift_z", "minecraft:overworld/continents", "minecraft:overworld/erosion",
        "minecraft:overworld/ridges", "minecraft:overworld/ridges_folded", "minecraft:overworld/offset",
        "minecraft:overworld/factor", "minecraft:overworld/jaggedness"]
def var(name):
    return name.split('/')[-1].split(':')[-1]

splines, funcs, done = [], [], set()

def num(v):
    return repr(float(v))

def spline(s):
    if not isinstance(s, dict):
        return num(s) + "f"
    pts = s["points"]
    values = [spline(p["value"]) for p in pts]
    name = f"spline{len(splines)}"
    coord = s["coordinate"]
    assert coord in FLAT
    n = len(pts)
    body = "".join(f"            case {i}: return {v};\n" for i, v in enumerate(values[:-1]))
    splines.append(
        f"static float {name}(const Flat& f) {{\n"
        f"    static const float L[] = {{{', '.join(num(p['location']) + 'f' for p in pts)}}};\n"
        f"    static const float D[] = {{{', '.join(num(p['derivative']) + 'f' for p in pts)}}};\n"
        f"    auto v = [&](int i) -> float {{\n        switch (i) {{\n{body}"
        f"            default: return {values[-1]};\n        }}\n    }};\n"
        f"    return evalSpline(static_cast<float>(f.{var(coord)}), L, D, {n}, v);\n}}\n")
    return f"{name}(f)"

def emit(node, flat_only=False):
    e = lambda x: emit(x, flat_only)
    if isinstance(node, (int, float)):
        return num(node)
    if isinstance(node, str):
        if node in FLAT:
            return "f." + var(node)
        name = "fn_" + var(node)
        if name not in done:
            done.add(name)
            body = emit(load("density_function", node))
            funcs.append(f"static double {name}(Point& p) {{\n    const Flat& f = p.f;\n    (void)f;\n    return {body};\n}}\n")
        return f"{name}(p)"
    t = node["type"].split(':')[1]
    y = "0.0" if flat_only else "p.y"
    if t in ("cache", "blend_density", "upscale"):
        return e(node["input"])
    if t == "blend_alpha":
        return "1.0"
    if t in ("blend_offset", "beardifier"):
        return "0.0"
    if t == "lerp":
        if isinstance(node["alpha"], dict) and node["alpha"]["type"] == "minecraft:blend_alpha":
            return e(node["second"])
        return f"lerp({e(node['alpha'])}, {e(node['first'])}, {e(node['second'])})"
    if t in ("add", "mul", "sub", "div"):
        op = {"add": "+", "mul": "*", "sub": "-", "div": "/"}[t]
        return f"({e(node['left'])} {op} {e(node['right'])})"
    if t in ("min", "max"):
        return f"std::{t}<double>({e(node['left'])}, {e(node['right'])})"
    if t in ("abs", "square", "cube", "half_negative", "quarter_negative", "squeeze"):
        return f"op_{t}({e(node['input'])})"
    if t == "clamp":
        return f"std::clamp<double>({e(node['input'])}, {num(node['min'])}, {num(node['max'])})"
    if t == "gradient":
        assert node["axis"] == "y"
        return f"gradient({y}, {num(node['from_coordinate'])}, {num(node['to_coordinate'])}, {num(node['from_value'])}, {num(node['to_value'])})"
    if t == "spline":
        return f"static_cast<double>({spline(node['spline'])})"
    if t == "noise":
        i = nid(node["noise"])
        xs, ys = num(node["xz_scale"]), num(node["y_scale"])
        px, pz = ("x", "z") if flat_only else ("p.x", "p.z")
        sx = f" + {e(node['shift_x'])}" if "shift_x" in node else ""
        sz = f" + {e(node['shift_z'])}" if "shift_z" in node else ""
        return f"n.at({i}, {px} * {xs}{sx}, {y} * {ys}, {pz} * {xs}{sz})"
    if t in ("shift_a", "shift_b"):
        i = nid(node.get("noise", node.get("argument")))
        args = "x * 0.25, 0.0, z * 0.25" if t == "shift_a" else "z * 0.25, x * 0.25, 0.0"
        return f"(n.at({i}, {args}) * 4.0)"
    if t == "range_choice":
        return (f"rangeChoice({e(node['input'])}, {num(node['min_inclusive'])}, {num(node['max_exclusive'])}, "
                f"[&] {{ return static_cast<double>({e(node['when_in_range'])}); }}, "
                f"[&] {{ return static_cast<double>({e(node['when_out_of_range'])}); }})")
    if t == "interval_select":
        th, fs = node["thresholds"], node["functions"]
        chain = f"return {e(fs[-1])};"
        for i in range(len(th) - 1, -1, -1):
            chain = f"if (v < {num(th[i])}) return {e(fs[i])}; {chain}"
        return f"[&]() -> double {{ const double v = {e(node['input'])}; {chain} }}()"
    if t == "old_blended_noise":
        return "n.blended(p.x, p.y, p.z)"
    raise ValueError(t)

flat = []
for name in FLAT:
    body = emit(load("density_function", name), flat_only=True)
    flat.append(f"    f.{var(name)} = {body};\n")

final = load("density_function", "minecraft:overworld/final_density")
# final_density = min(squeeze(upscale(mul(blend_density(X), 0.64))), noodle caves) + beardifier.
inner = final["left"]["left"]["input"]["input"]["left"]
top = emit(inner)

params = []
for name in noises:
    d = load("noise", name)
    md = hashlib.md5(name.encode()).digest()
    amps = d.get("amplitudes") or d.get("amplitude_modifiers") or [1.0] * d.get("octave_count", 1)
    first = d["firstOctave"] if "firstOctave" in d else d["base_octave"]
    assert 0 < len(amps) <= 16 and -16 <= first <= 0, name
    params.append(f"    {{0x{md[:8].hex()}ULL, 0x{md[8:].hex()}ULL, {first}, {len(amps)}, {{{', '.join(num(a) for a in amps)}}}}},  // {name}\n")
jag = noises.index("minecraft:jagged")
tm = hashlib.md5(b"minecraft:terrain").digest()

out = ["// Generated by tools/gen_terrain.py from Minecraft's overworld density functions. Do not edit.\n",
       f"static constexpr int kNoiseCount = {len(noises)};\n",
       f"static constexpr int kJaggedNoise = {jag};\n",
       f"static constexpr uint64_t kTerrainLo = 0x{tm[:8].hex()}ULL, kTerrainHi = 0x{tm[8:].hex()}ULL;\n",
       "static const NoiseParam kNoiseParams[kNoiseCount] = {\n", *params, "};\n\n",
       "struct Flat {\n", "".join(f"    double {var(n)}{{0}};\n" for n in FLAT), "};\n",
       "struct Point {\n    const Noises& n;\n    const Flat& f;\n    double x, y, z;\n};\n\n",
       *splines, "\n",
       "static void computeFlat(const Noises& n, double x, double z, Flat& f) {\n", *flat, "}\n\n",
       "".join(f.replace("    return ", "    const Noises& n = p.n;\n    (void)n;\n    return ", 1) for f in funcs),
       "static double terrainDensity(Point& p) {\n    const Flat& f = p.f;\n    const Noises& n = p.n;\n    (void)f;\n    (void)n;\n",
       f"    return {top};\n}}\n"]
open(sys.argv[2], "w").write("".join(out))
