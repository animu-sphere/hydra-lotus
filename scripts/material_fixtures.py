#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Write or check the committed material fixtures.

Each fixture is authored here as USD text and PNG images, its materials
UsdPreviewSurface or MaterialX Standard Surface networks, with no OpenUSD
or imaging dependency, and mirrored as a Lotus scene in
adapters/common/material_fixtures.cpp. The Hydra fixture test requires the
two to agree; the headless check renders the mirror against the committed
reference images.
"""

import argparse
import math
from pathlib import Path
import struct
import sys
import zlib

ROOT = Path(__file__).resolve().parents[1]
DIRECTORY = ROOT / "validation" / "materials"

# The unit sphere's tessellation: segments around +Y, rings pole to pole.
SEGMENTS = 32
RINGS = 16


def fixed(value):
    """`value` rounded to a multiple of 1e-6, as the C++ mirror rounds it."""
    units = round(value * 1_000_000)
    sign = "-" if units < 0 else ""
    units = abs(units)
    return f"{sign}{units // 1_000_000}.{units % 1_000_000:06d}"


def sphere(segments=SEGMENTS, rings=RINGS):
    """Points, face vertex counts and indices of the unit sphere.

    Ring i (1..rings-1) is at polar angle pi*i/rings; segment j at azimuth
    2*pi*j/segments, with x = sin(theta)cos(phi) and z = -sin(theta)sin(phi).
    Faces wind counter-clockwise seen from outside: triangles at the poles,
    quads between rings.
    """
    points = [(0.0, 1.0, 0.0)]
    for i in range(1, rings):
        theta = math.pi * i / rings
        for j in range(segments):
            phi = 2 * math.pi * j / segments
            points.append((math.sin(theta) * math.cos(phi), math.cos(theta),
                           -math.sin(theta) * math.sin(phi)))
    points.append((0.0, -1.0, 0.0))
    bottom = len(points) - 1

    def ring(i, j):
        return 1 + (i - 1) * segments + j % segments

    counts, indices = [], []
    for j in range(segments):
        counts.append(3)
        indices += [0, ring(1, j), ring(1, j + 1)]
    for i in range(1, rings - 1):
        for j in range(segments):
            counts.append(4)
            indices += [ring(i, j), ring(i + 1, j), ring(i + 1, j + 1), ring(i, j + 1)]
    for j in range(segments):
        counts.append(3)
        indices += [ring(rings - 1, j), bottom, ring(rings - 1, j + 1)]
    return points, counts, indices


def vectors(values):
    return ", ".join("(" + ", ".join(fixed(c) for c in v) + ")" for v in values)


def integers(values):
    return ", ".join(str(v) for v in values)


# material-basics-v1: the policy's first two audit items, base colour and
# metallic/roughness, on a 4x4 grid of spheres. Rows from the top: base
# colours, dielectric roughness, metal roughness, then partial metallic,
# metallic-workflow ior and the specular workflow. Each entry is the ball's
# name and its UsdPreviewSurface inputs, as authored; out-of-range and
# ignored values are deliberate.
BASICS = [
    [("White", {"diffuseColor": (0.8, 0.8, 0.8)}),
     ("Red", {"diffuseColor": (0.8, 0.1, 0.05)}),
     ("Dark", {"diffuseColor": (0.04, 0.04, 0.04)}),
     ("Clamped", {"diffuseColor": (1.25, 0.5, -0.25), "roughness": 1.5})],
    [("Gloss0", {"diffuseColor": (0.5, 0.5, 0.5), "roughness": 0.0}),
     ("Gloss25", {"diffuseColor": (0.5, 0.5, 0.5), "roughness": 0.25}),
     ("Gloss50", {"diffuseColor": (0.5, 0.5, 0.5), "roughness": 0.5}),
     ("Gloss100", {"diffuseColor": (0.5, 0.5, 0.5), "roughness": 1.0})],
    [("Metal0", {"diffuseColor": (0.95, 0.64, 0.54), "metallic": 1.0, "roughness": 0.0}),
     ("Metal25", {"diffuseColor": (0.95, 0.64, 0.54), "metallic": 1.0, "roughness": 0.25}),
     ("Metal50", {"diffuseColor": (0.95, 0.64, 0.54), "metallic": 1.0, "roughness": 0.5}),
     ("Metal100", {"diffuseColor": (0.95, 0.64, 0.54), "metallic": 1.0, "roughness": 1.0})],
    [("Metallic25", {"diffuseColor": (0.9, 0.6, 0.2), "metallic": 0.25, "roughness": 0.3}),
     ("Metallic75", {"diffuseColor": (0.9, 0.6, 0.2), "metallic": 0.75, "roughness": 0.3}),
     ("Ior25", {"diffuseColor": (0.1, 0.2, 0.6), "roughness": 0.1, "ior": 2.5}),
     ("Specular", {"diffuseColor": (0.05, 0.05, 0.05), "roughness": 0.2,
                   "useSpecularWorkflow": 1, "specularColor": (0.9, 0.6, 0.3),
                   "metallic": 1.0, "ior": 3.0})],
]
# Ball centres: columns left to right, rows top to bottom.
COLUMNS = (-1.35, -0.45, 0.45, 1.35)
ROWS = (1.35, 0.45, -0.45, -1.35)


def number(value):
    return repr(float(value)).removesuffix(".0") if float(value).is_integer() else repr(value)


def shader_input(name, value):
    if name == "useSpecularWorkflow":
        return f"int inputs:{name} = {value}"
    if isinstance(value, tuple):
        return f"color3f inputs:{name} = ({', '.join(number(c) for c in value)})"
    return f"float inputs:{name} = {number(value)}"


def basics():
    points, counts, indices = sphere()
    lines = [
        "#usda 1.0",
        "(",
        '    defaultPrim = "MaterialBasics"',
        "    metersPerUnit = 1",
        '    upAxis = "Y"',
        ")",
        "",
        "# Generated by scripts/material_fixtures.py; edit it there. Mirrored by",
        "# adapters/common/material_fixtures.cpp (SetMaterialBasics).",
        "",
        "# The unit sphere every ball inherits, with its authored vertex normals.",
        'class Mesh "_Ball"',
        "{",
        f"    int[] faceVertexCounts = [{integers(counts)}]",
        f"    int[] faceVertexIndices = [{integers(indices)}]",
        f"    normal3f[] normals = [{vectors(points)}]",
        f"    point3f[] points = [{vectors(points)}]",
        '    uniform token subdivisionScheme = "none"',
        "}",
        "",
        'def Xform "MaterialBasics"',
        "{",
        '    def Camera "Camera"',
        "    {",
        "        float2 clippingRange = (1, 100)",
        "        float focalLength = 50",
        "        float horizontalAperture = 32",
        "        float verticalAperture = 32",
        "        double3 xformOp:translate = (0, 0, 6.5)",
        '        uniform token[] xformOpOrder = ["xformOp:translate"]',
        "    }",
        "",
        '    def DomeLight "Dome"',
        "    {",
        "        float inputs:intensity = 0.5",
        "    }",
        "",
        '    def RectLight "Key"',
        "    {",
        "        float inputs:height = 3",
        "        float inputs:intensity = 4",
        "        float inputs:width = 3",
        "        float xformOp:rotateX = -30",
        "        float xformOp:rotateY = 20",
        "        double3 xformOp:translate = (1.5, 2.5, 4)",
        '        uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:rotateY", "xformOp:rotateX"]',
        "    }",
        "",
        "    # Unbound: lit by its displayColor.",
        '    def Mesh "Backdrop"',
        "    {",
        "        int[] faceVertexCounts = [4]",
        "        int[] faceVertexIndices = [0, 1, 2, 3]",
        "        point3f[] points = [(-3, -3, -1), (3, -3, -1), (3, 3, -1), (-3, 3, -1)]",
        "        color3f[] primvars:displayColor = [(0.5, 0.5, 0.5)]",
        '        uniform token subdivisionScheme = "none"',
        "    }",
        "",
        '    def Scope "Looks"',
        "    {",
    ]
    names = [name for row in BASICS for name, _ in row]
    for row in BASICS:
        for name, inputs in row:
            lines += [
                f'        def Material "{name}"',
                "        {",
                f"            token outputs:surface.connect = </MaterialBasics/Looks/{name}/Surface.outputs:surface>",
                "",
                '            def Shader "Surface"',
                "            {",
                '                uniform token info:id = "UsdPreviewSurface"',
            ]
            lines += [f"                {shader_input(k, inputs[k])}" for k in sorted(inputs)]
            lines += ["                token outputs:surface", "            }", "        }"]
            if name != names[-1]:
                lines.append("")
    lines += ["    }", "", '    def Scope "Balls"', "    {"]
    for y, row in zip(ROWS, BASICS):
        for x, (name, _) in zip(COLUMNS, row):
            lines += [
                f'        def Mesh "{name}" (',
                '            prepend apiSchemas = ["MaterialBindingAPI"]',
                "            prepend inherits = </_Ball>",
                "        )",
                "        {",
                f"            rel material:binding = </MaterialBasics/Looks/{name}>",
                "            float3 xformOp:scale = (0.4, 0.4, 0.4)",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                "        }",
            ]
            if name != names[-1]:
                lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


def png(width, height, channels, texel):
    """An 8-bit PNG of `channels` channels (grey, grey-alpha, RGB or RGBA)
    whose texel at column x and row y from the top is texel(x, y).

    The zlib stream holds stored blocks only, so the bytes depend on no
    compressor version; no gamma or colour-space chunk is written.
    """
    rows = b"".join(b"\0" + bytes(c for x in range(width) for c in texel(x, y))
                    for y in range(height))
    blocks = b""
    for start in range(0, len(rows), 65535):
        block = rows[start:start + 65535]
        final = start + 65535 >= len(rows)
        blocks += struct.pack("<BHH", final, len(block), len(block) ^ 0xFFFF) + block
    stream = b"\x78\x01" + blocks + struct.pack(">I", zlib.adler32(rows))

    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data +
                struct.pack(">I", zlib.crc32(kind + data)))

    colour_type = {1: 0, 2: 4, 3: 2, 4: 6}[channels]
    header = struct.pack(">IIBBBBB", width, height, 8, colour_type, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", stream) +
            chunk(b"IEND", b""))


def cutout_alpha(x, y):
    """cutout.png's alpha at column x and row y from the top, by the squared
    distance of the texel's centre from the image's, in half texels."""
    distance = (2 * x - 7) ** 2 + (2 * y - 7) ** 2
    return 255 if distance <= 26 else 96 if distance <= 50 else 0


# material-textures-v1's images in validation/materials/textures/: width,
# height, channels and each texel's channels as a function of its column x
# and row y from the top. The C++ mirror computes the same values.
IMAGES = {
    # Red by column, green by row, blue alternating: every texel differs.
    "palette.png": (4, 4, 3, lambda x, y: (40 + 60 * x, 40 + 60 * y,
                                           200 if (x + y) % 2 == 0 else 60)),
    "ramp.png": (4, 4, 1, lambda x, y: (15 + 15 * (x + 4 * y),)),
    "grey-alpha.png": (4, 4, 2, lambda x, y: (50 + 60 * x, 230 - 60 * y)),
    "rgba.png": (4, 4, 4, lambda x, y: (220 - 60 * x, 40 + 60 * y,
                                        40 + 60 * ((x + y) % 4), 30 + 65 * x)),
    # One-texel cells, minified about 2.4 times on its card.
    "checker.png": (64, 64, 1, lambda x, y: (255 if (x + y) % 2 == 0 else 0,)),
    # material-normals-v1's normal maps, unsigned 8-bit: a dome tilted towards
    # increasing s on the right and increasing t at the top, and the same
    # dome with green running down, as DirectX-convention maps store it.
    "tilts.png": (4, 4, 3, lambda x, y: (32 + 64 * x, 224 - 64 * y, 200)),
    "tilts-dx.png": (4, 4, 3, lambda x, y: (32 + 64 * x, 31 + 64 * y, 200)),
    # material-alpha-v1's cut-out: a green gradient whose alpha is an opaque
    # disc of 24 texels, a ring of 20 at 96 and 20 transparent ones outside.
    "cutout.png": (8, 8, 4, lambda x, y: (60 + 20 * x, 200 - 15 * y, 60, cutout_alpha(x, y))),
}

# Texture coordinates per face vertex of the card quad, whose points run
# counter-clockwise from the bottom left: the image once, or from -0.5 to
# 1.5 so that every wrap mode shows.
UNIT = ((0, 0), (1, 0), (1, 1), (0, 1))
WIDE = ((-0.5, -0.5), (1.5, -0.5), (1.5, 1.5), (-0.5, 1.5))
# Each input's USD type, by node type.
INPUT_TYPES = {
    "UsdPreviewSurface": {"diffuseColor": "color3f", "emissiveColor": "color3f",
                          "ior": "float", "metallic": "float", "normal": "normal3f",
                          "opacity": "float", "opacityMode": "token",
                          "opacityThreshold": "float", "roughness": "float"},
    "UsdUVTexture": {"bias": "float4", "fallback": "float4", "file": "asset",
                     "scale": "float4", "sourceColorSpace": "token", "st": "float2",
                     "wrapS": "token", "wrapT": "token"},
    "UsdPrimvarReader_float2": {"fallback": "float2", "varname": "string"},
    "UsdPrimvarReader_float3": {"fallback": "float3", "varname": "string"},
    "UsdTransform2d": {"in": "float2", "rotation": "float", "scale": "float2",
                       "translation": "float2"},
}
OUTPUT_TYPES = {"rgb": "float3", "r": "float", "g": "float", "b": "float", "a": "float",
                "result": "float2"}


def output(node, name):
    """A connection to `node`'s output `name`."""
    return ("connect", node, name)


def texture(file, space=None, st=output("Reader", "result"), wrap="clamp", **inputs):
    """A UsdUVTexture node of `file` in validation/materials/textures/, read
    at `st` with `wrap` along both coordinates unless given otherwise."""
    authored = {"st": st, **inputs}
    if file is not None:
        authored["file"] = f"./textures/{file}"
    if space is not None:
        authored["sourceColorSpace"] = space
    if wrap is not None:
        authored.setdefault("wrapS", wrap)
        authored.setdefault("wrapT", wrap)
    return ("UsdUVTexture", authored)


def reader(varname="st", **inputs):
    return ("UsdPrimvarReader_float2", {"varname": varname, **inputs})


def card(surface, **nodes):
    """A material: its UsdPreviewSurface inputs and its other shader nodes."""
    return {"surface": surface, "nodes": nodes}


RGB = output("Texture", "rgb")
# material-textures-v1: the policy's third audit item, textures and UV, on a
# 5x5 grid of cards. Rows from the top: wrap modes; colour spaces and channel
# counts; scalar channels, scale and bias and missing images; texture-
# coordinate sources; then connections the translator does not read, and
# minification. Each entry is the card's name, its material and, where they
# differ from st per face vertex over UNIT, its texture-coordinate primvars
# as (values, interpolation, indices).
TEXTURES = [
    [("UseMetadata", card({"diffuseColor": RGB},
                          Texture=texture("palette.png", "sRGB", wrap=None),
                          Reader=reader()), {"st": (WIDE,)}),
     ("Clamp", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                    Reader=reader()), {"st": (WIDE,)}),
     ("Repeat", card({"diffuseColor": RGB},
                     Texture=texture("palette.png", "sRGB", wrap="repeat"),
                     Reader=reader()), {"st": (WIDE,)}),
     ("Mirror", card({"diffuseColor": RGB},
                     Texture=texture("palette.png", "sRGB", wrap="mirror"),
                     Reader=reader()), {"st": (WIDE,)}),
     ("Mixed", card({"diffuseColor": RGB},
                    Texture=texture("palette.png", "sRGB", wrapS="repeat", wrapT="black"),
                    Reader=reader()), {"st": (WIDE,)})],
    [("Srgb", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                   Reader=reader()), {}),
     ("Raw", card({"diffuseColor": RGB}, Texture=texture("palette.png", "raw"),
                  Reader=reader()), {}),
     ("Auto", card({"diffuseColor": RGB}, Texture=texture("palette.png"),
                   Reader=reader()), {}),
     ("Grey", card({"diffuseColor": RGB}, Texture=texture("ramp.png"),
                   Reader=reader()), {}),
     ("GreyAlpha", card({"diffuseColor": RGB, "roughness": output("Texture", "a")},
                        Texture=texture("grey-alpha.png"), Reader=reader()), {})],
    [("Alpha", card({"diffuseColor": RGB, "roughness": output("Texture", "a")},
                    Texture=texture("rgba.png", "sRGB"), Reader=reader()), {}),
     ("Orm", card({"diffuseColor": (0.95, 0.64, 0.54),
                   "metallic": output("Texture", "b"),
                   "roughness": output("Texture", "g")},
                  Texture=texture("rgba.png", "raw"), Reader=reader()), {}),
     ("ScaleBias", card({"diffuseColor": RGB},
                        Texture=texture("palette.png", "raw", scale=(2, 2, 2, 1),
                                        bias=(-0.5, -0.5, -0.5, 0)),
                        Reader=reader()), {}),
     ("Missing", card({"diffuseColor": RGB},
                      Texture=texture("missing.png", "sRGB", scale=(0.5, 0.5, 0.5, 1),
                                      fallback=(0.9, 0.2, 0.6, 1)),
                      Reader=reader()), {}),
     ("NoFile", card({"diffuseColor": RGB},
                     Texture=texture(None, fallback=(0.2, 0.6, 0.9, 1)),
                     Reader=reader()), {})],
    [("Vertex", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                     Reader=reader()), {"st": (UNIT, "vertex")}),
     ("Indexed", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                      Reader=reader()),
      {"st": (((0, 0), (1, 0), (0, 1), (1, 1)), "faceVarying", (1, 0, 2, 3))}),
     ("Named", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                    Reader=reader("uv1")),
      {"st": (UNIT,), "uv1": (((1, 0), (1, 1), (0, 1), (0, 0)),)}),
     ("Constant", card({"diffuseColor": RGB},
                       Texture=texture("palette.png", "sRGB", st=(0.6, 0.3))), {}),
     ("Absent", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                     Reader=reader("absent", fallback=(0.1, 0.9))), {})],
    [("Transform2d", card({"diffuseColor": RGB},
                          Texture=texture("palette.png", "sRGB",
                                          st=output("Transform", "result")),
                          Transform=("UsdTransform2d",
                                     {"in": output("Reader", "result"), "rotation": 30,
                                      "scale": (2, 2), "translation": (0.25, 0)}),
                          Reader=reader()), {}),
     ("SecondSource", card({"diffuseColor": RGB, "metallic": output("Ramp", "r")},
                           Texture=texture("palette.png", "sRGB"),
                           Ramp=texture("ramp.png", "raw", st=output("Second", "result")),
                           Reader=reader(), Second=reader("uv1")),
      {"st": (UNIT,), "uv1": (((1, 0), (1, 1), (0, 1), (0, 0)),)}),
     ("ColourOnScalar", card({"diffuseColor": (0.3, 0.5, 0.7), "roughness": RGB},
                             Texture=texture("palette.png", "raw"), Reader=reader()), {}),
     ("ScalarOnColour", card({"diffuseColor": output("Texture", "r")},
                             Texture=texture("ramp.png", "raw"), Reader=reader()), {}),
     ("Minified", card({"diffuseColor": RGB},
                       Texture=texture("checker.png", "raw", wrap="repeat"),
                       Reader=reader()), {})],
]
CARD_COLUMNS = (-1.6, -0.8, 0, 0.8, 1.6)
CARD_ROWS = (1.6, 0.8, 0, -0.8, -1.6)


def value(kind, authored):
    if kind == "asset":
        return f"@{authored}@"
    if kind in ("string", "token"):
        return f'"{authored}"'
    if kind == "bool":
        return "true" if authored else "false"
    if isinstance(authored, tuple):
        return f"({', '.join(number(c) for c in authored)})"
    return number(authored)


def shader(material, name, kind, inputs):
    """A Shader prim's lines, inputs in name order, then the outputs that
    other nodes of `material` read."""
    lines = [f'            def Shader "{name}"', "            {",
             f'                uniform token info:id = "{kind}"']
    for key in sorted(inputs):
        authored = inputs[key]
        prefix = f"{INPUT_TYPES[kind][key]} inputs:{key}"
        if isinstance(authored, tuple) and authored and authored[0] == "connect":
            lines.append(f"                {prefix}.connect = "
                         f"<{material}/{authored[1]}.outputs:{authored[2]}>")
        else:
            lines.append(f"                {prefix} = {value(INPUT_TYPES[kind][key], authored)}")
    return lines


def primvar(name, values, interpolation="faceVarying", indices=None):
    lines = [f"            texCoord2f[] primvars:{name} = [{vectors(values)}] (",
             f'                interpolation = "{interpolation}"', "            )"]
    if indices is not None:
        lines.append(f"            int[] primvars:{name}:indices = [{integers(indices)}]")
    return lines


CARD_CLASS = [
    "# The unit card every card inherits, facing +Z, without normals.",
    'class Mesh "_Card"',
    "{",
    "    int[] faceVertexCounts = [4]",
    "    int[] faceVertexIndices = [0, 1, 2, 3]",
    "    point3f[] points = [(-0.5, -0.5, 0), (0.5, -0.5, 0), (0.5, 0.5, 0), (-0.5, 0.5, 0)]",
    '    uniform token subdivisionScheme = "none"',
    "}",
]


def header(root, mirror, classes):
    """A fixture's layer metadata, the classes its prims inherit and the
    opening of its default prim `root`, holding material-basics-v1's camera,
    lights and backdrop."""
    lines = [
        "#usda 1.0",
        "(",
        f'    defaultPrim = "{root}"',
        "    metersPerUnit = 1",
        '    upAxis = "Y"',
        ")",
        "",
        "# Generated by scripts/material_fixtures.py; edit it there. Mirrored by",
        f"# adapters/common/material_fixtures.cpp ({mirror}).",
        "",
        *classes,
        "",
        f'def Xform "{root}"',
        "{",
    ]
    shared = basics().splitlines()
    start = shared.index('    def Camera "Camera"')
    return lines + shared[start:shared.index('    def Scope "Looks"')]


def looks(root, materials):
    """The Looks scope of `root`'s (name, material) pairs."""
    lines = ['    def Scope "Looks"', "    {"]
    for index, (name, material) in enumerate(materials):
        path = f"/{root}/Looks/{name}"
        used = {}
        for authored in [*material["surface"].values(),
                         *(v for _, inputs in material["nodes"].values()
                           for v in inputs.values())]:
            if isinstance(authored, tuple) and authored and authored[0] == "connect":
                used.setdefault(authored[1], set()).add(authored[2])
        lines += [
            f'        def Material "{name}"',
            "        {",
            f"            token outputs:surface.connect = <{path}/Surface.outputs:surface>",
            "",
        ]
        lines += shader(path, "Surface", "UsdPreviewSurface", material["surface"])
        lines += ["                token outputs:surface", "            }"]
        for node in sorted(material["nodes"]):
            kind, inputs = material["nodes"][node]
            lines += [""] + shader(path, node, kind, inputs)
            lines += [f"                {'float3' if kind == 'UsdPrimvarReader_float3' else OUTPUT_TYPES[o]}"
                      f" outputs:{o}" for o in sorted(used.get(node, ()))]
            lines.append("            }")
        lines.append("        }")
        if index + 1 < len(materials):
            lines.append("")
    return lines + ["    }"]


def textures():
    lines = header("MaterialTextures", "SetMaterialTextures", CARD_CLASS)
    lines += looks("MaterialTextures",
                   [(name, material) for row in TEXTURES for name, material, _ in row])
    names = [name for row in TEXTURES for name, _, _ in row]
    lines += ["", '    def Scope "Cards"', "    {"]
    for y, row in zip(CARD_ROWS, TEXTURES):
        for x, (name, _, primvars) in zip(CARD_COLUMNS, row):
            lines += [
                f'        def Mesh "{name}" (',
                '            prepend apiSchemas = ["MaterialBindingAPI"]',
                "            prepend inherits = </_Card>",
                "        )",
                "        {",
                f"            rel material:binding = </MaterialTextures/Looks/{name}>",
            ]
            for set_name, layout in sorted((primvars or {"st": (UNIT,)}).items()):
                lines += primvar(set_name, *layout)
            lines += [
                "            float3 xformOp:scale = (0.7, 0.7, 0.7)",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                "        }",
            ]
            if name != names[-1]:
                lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


# material-normals-v1's sphere: coarse, so that faceting shows.
COARSE_SEGMENTS = 16
COARSE_RINGS = 8


def latlong(scale):
    """The coarse sphere's (s, t) per face vertex, in face order: s from 0 to
    1 with the azimuth, t from 1 at the top pole to 0, both times `scale`.
    A pole corner takes its triangle's middle s; the seam repeats s = 0 as 1.
    """
    segments, rings = COARSE_SEGMENTS, COARSE_RINGS

    def st(s, t):
        return (s * scale[0], t * scale[1])

    values = []
    for j in range(segments):
        values += [st((j + 0.5) / segments, 1), st(j / segments, 1 - 1 / rings),
                   st((j + 1) / segments, 1 - 1 / rings)]
    for i in range(1, rings - 1):
        for j in range(segments):
            top, bottom = 1 - i / rings, 1 - (i + 1) / rings
            values += [st(j / segments, top), st(j / segments, bottom),
                       st((j + 1) / segments, bottom), st((j + 1) / segments, top)]
    for j in range(segments):
        values += [st(j / segments, 1 / rings), st((j + 0.5) / segments, 0),
                   st((j + 1) / segments, 1 / rings)]
    return values


def face_normals():
    """The coarse sphere's unit face-centroid directions, one per face."""
    points, counts, indices = sphere(COARSE_SEGMENTS, COARSE_RINGS)
    normals, first = [], 0
    for count in counts:
        centre = [sum(points[i][k] for i in indices[first:first + count]) for k in range(3)]
        first += count
        length = math.sqrt(sum(c * c for c in centre))
        normals.append(tuple(c / length for c in centre))
    return normals


def sphere_class():
    """The class of the coarse unit sphere, without normals."""
    points, counts, indices = sphere(COARSE_SEGMENTS, COARSE_RINGS)
    return [
        "# The coarse unit sphere the spheres inherit, without normals.",
        'class Mesh "_Sphere"',
        "{",
        f"    int[] faceVertexCounts = [{integers(counts)}]",
        f"    int[] faceVertexIndices = [{integers(indices)}]",
        f"    point3f[] points = [{vectors(points)}]",
        '    uniform token subdivisionScheme = "none"',
        "}",
        "",
    ]


def normal_map(file, space="raw", wrap="clamp", st=output("Reader", "result"), **inputs):
    """A UsdUVTexture node reading an unsigned normal map, decoded to signed
    by scale 2 and bias -1 unless given otherwise."""
    inputs.setdefault("scale", (2, 2, 2, 1))
    inputs.setdefault("bias", (-1, -1, -1, 0))
    return texture(file, space, st=st, wrap=wrap, **inputs)


GREY = (0.7, 0.7, 0.7)
COPPER = (0.95, 0.64, 0.54)
NORMAL = output("Texture", "rgb")
# A tangent-space constant, as authored; normalized in the shader.
TILTED = (0.4, 0.3, 0.866)
# material-normals-v1's materials. Smooth shades the mesh-normal rows; the
# others perturb the mesh normal, by a map or a constant.
NORMAL_LOOKS = [
    ("Smooth", card({"diffuseColor": (0.6, 0.6, 0.6), "roughness": 0.3})),
    ("Mapped", card({"diffuseColor": GREY, "roughness": 0.4, "normal": NORMAL},
                    Texture=normal_map("tilts.png"), Reader=reader())),
    ("Auto", card({"diffuseColor": GREY, "roughness": 0.4, "normal": NORMAL},
                  Texture=normal_map("tilts.png", None), Reader=reader())),
    ("Unscaled", card({"diffuseColor": GREY, "roughness": 0.4, "normal": NORMAL},
                      Texture=texture("tilts.png", "raw"), Reader=reader())),
    ("DirectX", card({"diffuseColor": GREY, "roughness": 0.4, "normal": NORMAL},
                     Texture=normal_map("tilts-dx.png", scale=(2, -2, 2, 1),
                                        bias=(-1, 1, -1, 0)),
                     Reader=reader())),
    ("Constant", card({"diffuseColor": GREY, "roughness": 0.4, "normal": TILTED})),
    ("AbsentSet", card({"diffuseColor": GREY, "roughness": 0.4, "normal": NORMAL},
                       Texture=normal_map("tilts.png"),
                       Reader=reader("absent", fallback=(0.25, 0.75)))),
    ("SphereMapped", card({"diffuseColor": GREY, "roughness": 0.4, "normal": NORMAL},
                          Texture=normal_map("tilts.png", wrap="repeat"), Reader=reader())),
    ("SphereGlossy", card({"diffuseColor": COPPER, "metallic": 1, "roughness": 0.25,
                           "normal": NORMAL},
                          Texture=normal_map("tilts.png", wrap="repeat"), Reader=reader())),
]


def normal_attribute(name, values, interpolation=None, indices=None):
    lines = [f"            normal3f[] {name} = [{vectors(values)}]"]
    if interpolation is not None:
        lines[0] += " ("
        lines += [f'                interpolation = "{interpolation}"', "            )"]
    if indices is not None:
        lines.append(f"            int[] {name}:indices = [{integers(indices)}]")
    return lines


def normals():
    points, counts, indices = sphere(COARSE_SEGMENTS, COARSE_RINGS)
    # Each face's vertices in reverse: clockwise seen from outside.
    reversed_indices, first = [], 0
    for count in counts:
        reversed_indices += indices[first:first + count][::-1]
        first += count
    catmull_clark = ['            uniform token subdivisionScheme = "catmullClark"']
    vertex = normal_attribute("normals", points)
    mapped_st = primvar("st", latlong((4, 2)))
    # Rows from the top: mesh-normal interpolations; fallbacks for meshes
    # without usable normals, and inward normals; normal-map encodings and a
    # constant; tangent frames; normal maps on spheres. Each entry is the
    # object's name, the class it inherits, its material, the lines it adds
    # and its scale.
    sphere_scale, card_scale = (0.35, 0.35, 0.35), (0.7, 0.7, 0.7)
    unit_st = primvar("st", UNIT)
    rows = [
        [("Faceted", "_Sphere", "Smooth", [], sphere_scale),
         ("Vertex", "_Sphere", "Smooth", vertex, sphere_scale),
         ("FaceVarying", "_Sphere", "Smooth",
          normal_attribute("primvars:normals", points, "faceVarying", indices), sphere_scale),
         ("Uniform", "_Sphere", "Smooth",
          normal_attribute("normals", face_normals(), "uniform"), sphere_scale),
         ("Primvar", "_Sphere", "Smooth",
          normal_attribute("normals", [(0, 0, 1)] * len(points)) +
          normal_attribute("primvars:normals", points, "vertex"), sphere_scale)],
        [("Computed", "_Sphere", "Smooth", catmull_clark, sphere_scale),
         ("LeftHanded", "_Sphere", "Smooth",
          [f"            int[] faceVertexIndices = [{integers(reversed_indices)}]",
           '            uniform token orientation = "leftHanded"', *catmull_clark],
          sphere_scale),
         ("Malformed", "_Sphere", "Smooth",
          normal_attribute("normals", points[:3]) + catmull_clark, sphere_scale),
         ("Bilinear", "_Sphere", "Smooth",
          ['            uniform token subdivisionScheme = "bilinear"'], sphere_scale),
         ("Inward", "_Sphere", "Smooth",
          normal_attribute("normals", [tuple(-c for c in p) for p in points]), sphere_scale)],
        [("Mapped", "_Card", "Mapped", unit_st, card_scale),
         ("Auto", "_Card", "Auto", unit_st, card_scale),
         ("Unscaled", "_Card", "Unscaled", unit_st, card_scale),
         ("DirectX", "_Card", "DirectX", unit_st, card_scale),
         ("Constant", "_Card", "Constant", unit_st, card_scale)],
        [("MirroredS", "_Card", "Mapped",
          primvar("st", ((1, 0), (0, 0), (0, 1), (1, 1))), card_scale),
         ("Rotated", "_Card", "Mapped",
          primvar("st", ((1, 0), (1, 1), (0, 1), (0, 0))), card_scale),
         ("MirroredTransform", "_Card", "Mapped", unit_st, (-0.7, 0.7, 0.7)),
         ("Stretched", "_Card", "Mapped", unit_st, (0.7, 0.35, 0.7)),
         ("AbsentSet", "_Card", "AbsentSet", unit_st, card_scale)],
        [("SphereVertex", "_Sphere", "SphereMapped", vertex + mapped_st, sphere_scale),
         ("SphereFaceted", "_Sphere", "SphereMapped", mapped_st, sphere_scale),
         ("SphereComputed", "_Sphere", "SphereMapped", catmull_clark + mapped_st,
          sphere_scale),
         ("SphereGlossy", "_Sphere", "SphereGlossy", vertex + mapped_st, sphere_scale),
         ("SphereConstant", "_Sphere", "Constant", vertex + mapped_st, sphere_scale)],
    ]
    lines = header("MaterialNormals", "SetMaterialNormals", sphere_class() + CARD_CLASS)
    lines += looks("MaterialNormals", NORMAL_LOOKS)
    lines += ["", '    def Scope "Objects"', "    {"]
    for y, row in zip(CARD_ROWS, rows):
        for x, (name, base, material, extra, scale) in zip(CARD_COLUMNS, row):
            lines += [
                f'        def Mesh "{name}" (',
                '            prepend apiSchemas = ["MaterialBindingAPI"]',
                f"            prepend inherits = </{base}>",
                "        )",
                "        {",
                f"            rel material:binding = </MaterialNormals/Looks/{material}>",
                *extra,
                f"            float3 xformOp:scale = ({', '.join(number(c) for c in scale)})",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                "        }",
            ]
            if (x, y) != (CARD_COLUMNS[-1], CARD_ROWS[-1]):
                lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


def radiance(width, height, texel):
    """A Radiance RGBE image whose texel at column x and row y from the top
    has the bytes texel(x, y): three mantissas and a shared exponent, so it
    decodes to mantissa * 2^(exponent - 136) exactly. Scanlines are flat, as
    they must be below a width of 8."""
    header = f"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {height} +X {width}\n".encode()
    return header + bytes(c for y in range(height) for x in range(width) for c in texel(x, y))


# material-emission-v1's HDR image: red falling and green rising with the
# column, constant blue, doubling down each row, from at most 0.47 on the
# top row to 3.75 on the bottom one.
GLOW = (4, 4, lambda x, y: (240 - 50 * x, 80 + 50 * x, 160, 127 + y))

WARM = (1, 0.6, 0.2)
# material-emission-v1's materials. Unless stated, base colour and the other
# inputs take their defaults; textured emission reads the palette under
# clamp at st.
EMISSION_LOOKS = [
    ("Warm", card({"emissiveColor": WARM})),
    ("Bright", card({"emissiveColor": (6, 6, 6)})),
    ("Dim", card({"emissiveColor": (0.05, 0.1, 0.2)})),
    ("Clamped", card({"emissiveColor": (2, -1, 0.5)})),
    ("NonFinite", card({"emissiveColor": (math.inf, 1, 1)})),
    ("Metal", card({"diffuseColor": COPPER, "metallic": 1, "roughness": 0.25,
                    "emissiveColor": (0.6, 0.2, 0.1)})),
    ("Cool", card({"emissiveColor": (0.4, 0.8, 1)})),
    ("Srgb", card({"emissiveColor": RGB}, Texture=texture("palette.png", "sRGB"),
                  Reader=reader())),
    ("Raw", card({"emissiveColor": RGB}, Texture=texture("palette.png", "raw"),
                 Reader=reader())),
    ("Auto", card({"emissiveColor": RGB}, Texture=texture("palette.png"), Reader=reader())),
    ("Grey", card({"emissiveColor": RGB}, Texture=texture("ramp.png"), Reader=reader())),
    ("ScaleBias", card({"emissiveColor": RGB},
                       Texture=texture("palette.png", "raw", scale=(3, 3, 3, 1),
                                       bias=(0.2, 0.1, 0, 0)),
                       Reader=reader())),
    ("Missing", card({"emissiveColor": RGB},
                     Texture=texture("missing.png", "sRGB", fallback=(2, 1, 0.5, 1)),
                     Reader=reader())),
    ("Inverted", card({"emissiveColor": RGB},
                      Texture=texture("palette.png", "raw", scale=(-1, -1, -1, 1),
                                      bias=(1, 1, 1, 0)),
                      Reader=reader())),
    ("Hdr", card({"emissiveColor": RGB}, Texture=texture("glow.hdr", "raw"), Reader=reader())),
    ("HdrAuto", card({"emissiveColor": RGB}, Texture=texture("glow.hdr"), Reader=reader())),
    ("HdrSrgb", card({"emissiveColor": RGB}, Texture=texture("glow.hdr", "sRGB"),
                     Reader=reader())),
    ("SphereTextured", card({"emissiveColor": RGB},
                            Texture=texture("palette.png", "sRGB", wrap="repeat"),
                            Reader=reader())),
    ("Shared", card({"diffuseColor": RGB, "emissiveColor": RGB},
                    Texture=texture("palette.png", "sRGB"), Reader=reader())),
    # An unlit asset: no diffuse, and ior 1 removes the specular interface.
    ("Unlit", card({"diffuseColor": (0, 0, 0), "ior": 1, "emissiveColor": RGB},
                   Texture=texture("palette.png", "sRGB"), Reader=reader())),
    ("Base", card({"diffuseColor": (0.6, 0.6, 0.6), "roughness": 0.3})),
]


def quoted(token):
    return f'"{token}"'


def emission():
    unit_st = primvar("st", UNIT)
    sphere_scale, card_scale = (0.35, 0.35, 0.35), (0.7, 0.7, 0.7)
    # A card of two quads, left and right, whose right face a GeomSubset
    # binds to an emissive material over the mesh's grey.
    split = [
        "            int[] faceVertexCounts = [4, 4]",
        "            int[] faceVertexIndices = [0, 1, 4, 5, 1, 2, 3, 4]",
        "            point3f[] points = [(-0.5, -0.5, 0), (0, -0.5, 0), (0.5, -0.5, 0), "
        "(0.5, 0.5, 0), (0, 0.5, 0), (-0.5, 0.5, 0)]",
        '            uniform token subsetFamily:materialBind:familyType = "nonOverlapping"',
    ]
    panel = [
        "",
        '            def GeomSubset "Panel" (',
        '                prepend apiSchemas = ["MaterialBindingAPI"]',
        "            )",
        "            {",
        '                uniform token elementType = "face"',
        '                uniform token familyName = "materialBind"',
        "                int[] indices = [1]",
        "                rel material:binding = </MaterialEmission/Looks/Warm>",
        "            }",
    ]
    # Rows from the top: constant emission; emitters' surfaces, sides and
    # transforms; 8-bit emission maps; fallbacks and HDR maps; then a tilted
    # emitter, a textured sphere and arrangements real assets use. Each entry
    # is the object's name, the class it inherits, its material, the lines it
    # adds before its transform, its scale, its rotation about X in degrees
    # and the lines it adds after.
    rows = [
        [("Warm", "_Card", "Warm", [], card_scale, None, []),
         ("Bright", "_Card", "Bright", [], card_scale, None, []),
         ("Dim", "_Card", "Dim", [], card_scale, None, []),
         ("Clamped", "_Card", "Clamped", [], card_scale, None, []),
         ("NonFinite", "_Card", "NonFinite", [], card_scale, None, [])],
        [("Metal", "_Sphere", "Metal", normal_attribute(
            "normals", sphere(COARSE_SEGMENTS, COARSE_RINGS)[0]), sphere_scale, None, []),
         ("Back", "_Card", "Warm", ["            int[] faceVertexIndices = [0, 3, 2, 1]"],
          card_scale, None, []),
         ("Mirrored", "_Card", "Warm", [], (-0.7, 0.7, 0.7), None, []),
         ("Stretched", "_Card", "Warm", [], (0.7, 0.35, 0.7), None, []),
         ("Sphere", "_Sphere", "Cool", [], sphere_scale, None, [])],
        [(name, "_Card", name, unit_st, card_scale, None, [])
         for name in ("Srgb", "Raw", "Auto", "Grey", "ScaleBias")],
        [(name, "_Card", name, unit_st, card_scale, None, [])
         for name in ("Missing", "Inverted", "Hdr", "HdrAuto", "HdrSrgb")],
        [("Tilted", "_Card", "Warm", [], card_scale, 60, []),
         ("TexturedSphere", "_Sphere", "SphereTextured", primvar("st", latlong((4, 2))),
          sphere_scale, None, []),
         ("Shared", "_Card", "Shared", unit_st, card_scale, None, []),
         ("Unlit", "_Card", "Unlit", unit_st, card_scale, None, []),
         ("Subset", "_Card", "Base", split, card_scale, None, panel)],
    ]
    lines = header("MaterialEmission", "SetMaterialEmission", sphere_class() + CARD_CLASS)
    lines += looks("MaterialEmission", EMISSION_LOOKS)
    lines += ["", '    def Scope "Objects"', "    {"]
    for y, row in zip(CARD_ROWS, rows):
        for x, (name, base, material, extra, scale, rotate_x, after) in zip(CARD_COLUMNS, row):
            ops = ["xformOp:translate", "xformOp:scale"]
            rotation = []
            if rotate_x is not None:
                ops.insert(1, "xformOp:rotateX")
                rotation = [f"            float xformOp:rotateX = {number(rotate_x)}"]
            lines += [
                f'        def Mesh "{name}" (',
                '            prepend apiSchemas = ["MaterialBindingAPI"]',
                f"            prepend inherits = </{base}>",
                "        )",
                "        {",
                f"            rel material:binding = </MaterialEmission/Looks/{material}>",
                *extra,
                *rotation,
                f"            float3 xformOp:scale = ({', '.join(number(c) for c in scale)})",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                f"            uniform token[] xformOpOrder = [{', '.join(map(quoted, ops))}]",
                *after,
                "        }",
            ]
            if (x, y) != (CARD_COLUMNS[-1], CARD_ROWS[-1]):
                lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


TEAL = (0.2, 0.6, 0.7)
ALPHA = output("Texture", "a")


def masked(file, space="sRGB", threshold=0.5, **inputs):
    """A material whose base colour and coverage are an image's RGB and
    alpha, read at st under `threshold`."""
    surface = {"diffuseColor": RGB, "opacity": ALPHA}
    if threshold:
        surface["opacityThreshold"] = threshold
    return card(surface, Texture=texture(file, space, **inputs), Reader=reader())


# material-alpha-v1's materials. Constant cards are teal; masks threshold at
# 0.5 unless stated.
ALPHA_LOOKS = [
    ("Half", card({"diffuseColor": TEAL, "opacity": 0.5})),
    ("Quarter", card({"diffuseColor": TEAL, "opacity": 0.25})),
    ("Zero", card({"diffuseColor": TEAL, "opacity": 0})),
    ("Presence", card({"diffuseColor": TEAL, "opacity": 0.5, "opacityMode": "presence"})),
    ("Clamped", card({"diffuseColor": TEAL, "opacity": 1.5, "opacityThreshold": 2})),
    ("Below", card({"diffuseColor": TEAL, "opacity": 0.4, "opacityThreshold": 0.5})),
    ("Equal", card({"diffuseColor": TEAL, "opacity": 0.5, "opacityThreshold": 0.5})),
    ("Above", card({"diffuseColor": TEAL, "opacity": 0.6, "opacityThreshold": 0.5})),
    ("NonFinite", card({"diffuseColor": TEAL, "opacity": -math.inf,
                        "opacityThreshold": math.inf})),
    # The specification makes the threshold interface-only: not a texture input.
    ("ThresholdMap", card({"diffuseColor": TEAL, "opacity": 0.5,
                           "opacityThreshold": output("Ramp", "r")},
                          Ramp=texture("ramp.png", "raw"), Reader=reader())),
    ("Alpha", masked("rgba.png")),
    ("Cutout", masked("cutout.png")),
    ("GreyAlpha", masked("grey-alpha.png", None)),
    ("Ramp", card({"diffuseColor": TEAL, "opacity": output("Texture", "r"),
                   "opacityThreshold": 0.5},
                  Texture=texture("ramp.png", "raw"), Reader=reader())),
    ("NoAlpha", masked("palette.png")),
    ("Fractional", masked("cutout.png", threshold=0)),
    ("Inverted", card({"diffuseColor": TEAL, "opacity": ALPHA, "opacityThreshold": 0.5},
                      Texture=texture("cutout.png", "sRGB", scale=(1, 1, 1, -1),
                                      bias=(0, 0, 0, 1)),
                      Reader=reader())),
    ("BlackBorder", masked("palette.png", wrap="black")),
    ("Missing", masked("missing.png", threshold=0, fallback=(0.9, 0.2, 0.6, 0.3))),
    ("Minified", card({"diffuseColor": TEAL, "opacity": output("Texture", "r"),
                       "opacityThreshold": 0.5},
                      Texture=texture("checker.png", "raw", wrap="repeat"), Reader=reader())),
    ("SphereCutout", masked("cutout.png", wrap="repeat")),
    ("GlowingMask", card({"emissiveColor": WARM, "opacity": ALPHA, "opacityThreshold": 0.5},
                         Texture=texture("cutout.png", "sRGB"), Reader=reader())),
    ("GlowingHalf", card({"emissiveColor": WARM, "opacity": 0.5})),
]


def alpha():
    unit_st = primvar("st", UNIT)
    sphere_scale, card_scale = (0.35, 0.35, 0.35), (0.7, 0.7, 0.7)
    # Two quads, the back one the unit card and a smaller one 0.4 in front of
    # it, overlapping its upper right.
    stacked = [
        "            int[] faceVertexCounts = [4, 4]",
        "            int[] faceVertexIndices = [0, 1, 2, 3, 4, 5, 6, 7]",
        "            point3f[] points = [(-0.5, -0.5, 0), (0.5, -0.5, 0), (0.5, 0.5, 0), "
        "(-0.5, 0.5, 0), (-0.15, -0.15, 0.4), (0.45, -0.15, 0.4), (0.45, 0.45, 0.4), "
        "(-0.15, 0.45, 0.4)]",
    ]
    # Unbound, as geometry without a material is authored for Storm.
    display = [
        "            color3f[] primvars:displayColor = [(0.2, 0.6, 0.7)]",
        "            float[] primvars:displayOpacity = [0.3]",
    ]
    points = sphere(COARSE_SEGMENTS, COARSE_RINGS)[0]
    # Rows from the top: constant coverage; constant thresholds; masks by
    # channel and image; lookups' coverage, inversion, borders, fallbacks and
    # minification; then arrangements real assets use. Each entry is the
    # object's name, the class it inherits, its material (None for unbound),
    # the lines it adds and its scale.
    rows = [
        [(name, "_Card", name, [], card_scale)
         for name in ("Half", "Quarter", "Zero", "Presence", "Clamped")],
        [(name, "_Card", name, unit_st if name == "ThresholdMap" else [], card_scale)
         for name in ("Below", "Equal", "Above", "NonFinite", "ThresholdMap")],
        [(name, "_Card", name, unit_st, card_scale)
         for name in ("Alpha", "Cutout", "GreyAlpha", "Ramp", "NoAlpha")],
        [("Fractional", "_Card", "Fractional", unit_st, card_scale),
         ("Inverted", "_Card", "Inverted", unit_st, card_scale),
         ("BlackBorder", "_Card", "BlackBorder", primvar("st", WIDE), card_scale),
         ("Missing", "_Card", "Missing", unit_st, card_scale),
         ("Minified", "_Card", "Minified", unit_st, card_scale)],
        [("Stacked", "_Card", "Half", stacked, card_scale),
         ("SphereCutout", "_Sphere", "SphereCutout",
          normal_attribute("normals", points) + primvar("st", latlong((4, 2))), sphere_scale),
         ("GlowingMask", "_Card", "GlowingMask", unit_st, card_scale),
         ("GlowingHalf", "_Card", "GlowingHalf", [], card_scale),
         ("DisplayOpacity", "_Card", None, display, card_scale)],
    ]
    lines = header("MaterialAlpha", "SetMaterialAlpha", sphere_class() + CARD_CLASS)
    lines += looks("MaterialAlpha", ALPHA_LOOKS)
    lines += ["", '    def Scope "Objects"', "    {"]
    for y, row in zip(CARD_ROWS, rows):
        for x, (name, base, material, extra, scale) in zip(CARD_COLUMNS, row):
            if material is None:
                lines += [f'        def Mesh "{name}" (', f"            prepend inherits = </{base}>",
                          "        )", "        {"]
            else:
                lines += [
                    f'        def Mesh "{name}" (',
                    '            prepend apiSchemas = ["MaterialBindingAPI"]',
                    f"            prepend inherits = </{base}>",
                    "        )",
                    "        {",
                    f"            rel material:binding = </MaterialAlpha/Looks/{material}>",
                ]
            lines += [
                *extra,
                f"            float3 xformOp:scale = ({', '.join(number(c) for c in scale)})",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                "        }",
            ]
            if (x, y) != (CARD_COLUMNS[-1], CARD_ROWS[-1]):
                lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


# The MaterialX fixtures' node inputs' and outputs' USD types, by node
# definition, as usdMtlx converts them.
MTLX_INPUT_TYPES = {
    "ND_open_pbr_surface_surfaceshader": {
        "base_color": "color3f", "base_weight": "float", "base_metalness": "float",
        "specular_roughness": "float", "coat_weight": "float", "coat_darkening": "float",
        "geometry_coat_normal": "float3", "fuzz_weight": "float", "fuzz_color": "color3f"},
    "ND_standard_surface_surfaceshader": {
        "base": "float", "base_color": "color3f", "coat": "float", "emission": "float",
        "emission_color": "color3f", "metalness": "float", "normal": "float3",
        "opacity": "color3f", "sheen": "float", "specular": "float",
        "specular_IOR": "float", "specular_roughness": "float", "subsurface": "float",
        "thin_walled": "bool", "transmission": "float", "transmission_color": "color3f",
        "transmission_depth": "float", "transmission_dispersion": "float",
        "transmission_scatter": "color3f", "transmission_extra_roughness": "float",
        "diffuse_roughness": "float", "specular_color": "color3f",
        "specular_anisotropy": "float", "coat_anisotropy": "float",
        "coat_color": "color3f", "coat_IOR": "float", "coat_normal": "float3",
        "coat_affect_color": "float", "coat_affect_roughness": "float",
        "sheen_color": "color3f", "sheen_roughness": "float", "thin_film_thickness": "float"},
    "ND_gltf_pbr_surfaceshader": {
        "alpha": "float", "alpha_cutoff": "float", "alpha_mode": "int",
        "anisotropy_strength": "float", "base_color": "color3f", "clearcoat": "float",
        "clearcoat_normal": "float3", "clearcoat_roughness": "float",
        "emissive": "color3f", "emissive_strength": "float", "ior": "float",
        "iridescence": "float", "metallic": "float", "normal": "float3",
        "roughness": "float", "sheen_color": "color3f", "sheen_roughness": "float",
        "specular": "float", "specular_color": "color3f", "thickness": "float",
        "transmission": "float"},
    "ND_image_vector4": {"file": "asset"},
    "ND_extract_vector4": {"in": "float4", "index": "int"},
    "ND_geompropvalue_color3": {"geomprop": "string"},
    "ND_image_color3": {"default": "color3f", "file": "asset", "texcoord": "float2",
                        "uaddressmode": "string", "vaddressmode": "string"},
    "ND_image_float": {"file": "asset"},
    "ND_image_vector3": {"file": "asset"},
    "ND_tiledimage_color3": {"file": "asset", "uvtiling": "float2"},
    "ND_geompropvalue_vector2": {"geomprop": "string"},
    "ND_extract_vector3": {"in": "float3", "index": "int"},
    "ND_convert_vector3_color3": {"in": "float3"},
    "ND_normalmap_vector2": {"in": "float3", "scale": "float2"},
    "ND_multiply_color3FA": {"in1": "color3f", "in2": "float"},
    "ND_power_color3FA": {"in1": "color3f", "in2": "float"},
    "ND_image_color4": {"file": "asset"},
    "ND_gltf_colorimage": {"color": "color4f", "file": "asset", "offset": "float2",
                           "rotate": "float", "scale": "float2"},
    "ND_gltf_image_color3_color3_1_0": {
        "default": "color3f", "factor": "color3f", "file": "asset", "offset": "float2",
        "rotate": "float", "scale": "float2"},
    "ND_gltf_normalmap_vector3_1_0": {"file": "asset"},
    "ND_texcoord_vector2": {},
    "ND_place2d_vector2": {"offset": "float2", "operationorder": "int", "pivot": "float2",
                           "rotate": "float", "scale": "float2", "texcoord": "float2"},
    "ND_multiply_vector2": {"in1": "float2", "in2": "float2"},
    "ND_add_vector2": {"in1": "float2", "in2": "float2"},
    "ND_normalmap_float": {"in": "float3"},
    "ND_separate3_vector3": {"in": "float3"},
    "ND_separate3_color3": {"in": "color3f"},
    "ND_combine3_color3": {"in1": "float", "in2": "float", "in3": "float"},
    "ND_multiply_float": {"in1": "float", "in2": "float"},
    "ND_multiply_color3": {"in1": "color3f", "in2": "color3f"},
    "ND_add_color3": {"in1": "color3f", "in2": "color3f"},
    "ND_add_color3FA": {"in1": "color3f", "in2": "float"},
    "ND_mix_color3": {"bg": "color3f", "fg": "color3f", "mix": "float"},
    "ND_invert_color3": {"in": "color3f"},
    "ND_clamp_color3": {"in": "color3f"},
    "ND_convert_color4_color3": {"in": "color4f"},
    "ND_extract_color4": {"in": "color4f", "index": "int"},
}
MTLX_INPUT_TYPES["ND_tiledimage_color3"]["uvoffset"] = "float2"
MTLX_OUTPUT_TYPES = {
    "ND_image_vector4": "float4", "ND_extract_vector4": "float",
    "ND_geompropvalue_color3": "color3f",
    "ND_image_color3": "color3f", "ND_image_float": "float", "ND_image_vector3": "float3",
    "ND_tiledimage_color3": "color3f", "ND_geompropvalue_vector2": "float2",
    "ND_extract_vector3": "float", "ND_convert_vector3_color3": "color3f",
    "ND_normalmap_vector2": "float3", "ND_multiply_color3FA": "color3f",
    "ND_power_color3FA": "color3f", "ND_image_color4": "color4f",
    "ND_gltf_colorimage": (("outa", "float"), ("outcolor", "color3f")),
    "ND_gltf_image_color3_color3_1_0": "color3f", "ND_gltf_normalmap_vector3_1_0": "float3",
    "ND_texcoord_vector2": "float2", "ND_place2d_vector2": "float2",
    "ND_multiply_vector2": "float2", "ND_add_vector2": "float2",
    "ND_normalmap_float": "float3",
    "ND_separate3_vector3": (("outx", "float"), ("outy", "float"), ("outz", "float")),
    "ND_separate3_color3": (("outb", "float"), ("outg", "float"), ("outr", "float")),
    "ND_combine3_color3": "color3f", "ND_multiply_float": "float",
    "ND_multiply_color3": "color3f", "ND_add_color3": "color3f", "ND_add_color3FA": "color3f",
    "ND_mix_color3": "color3f", "ND_invert_color3": "color3f", "ND_clamp_color3": "color3f",
    "ND_convert_color4_color3": "color3f", "ND_extract_color4": "float",
}
OUT = "out"


def image(kind, file=None, space=None, **inputs):
    """An ND_image node of output type `kind` reading
    validation/materials/textures/<file>, in the MaterialX colour space
    `space` when given."""
    authored = dict(inputs)
    if file is not None:
        authored["file"] = f"./textures/{file}"
    if space is not None:
        authored["colorSpace"] = space
    return (f"ND_image_{kind}", authored)


def mtlx(surface, preview=None, spaces=None, **nodes):
    """A material: its Standard Surface inputs, the UsdPreviewSurface inputs
    of a universal surface beside it, the colour spaces of the surface inputs
    authored in one (`spaces`), and its other MaterialX nodes."""
    return {"surface": surface, "preview": preview, "spaces": spaces or {}, "nodes": nodes}


SRGB_PALETTE = image("color3", "palette.png", "srgb_texture")
PALETTE_LOOKUP = {"base_color": output("Image", OUT)}
# material-mtlx-v1's materials. Constant cards are teal.
MTLX_LOOKS = [
    ("Defaults", mtlx({})),
    ("Weighted", mtlx({"base": 0.5, "base_color": (0.9, 0.3, 0.1)})),
    ("Metal", mtlx({"base_color": (0.95, 0.64, 0.54), "metalness": 1,
                    "specular_roughness": 0.3})),
    ("Ior", mtlx({"base_color": (0.1, 0.2, 0.6), "specular_IOR": 2.5,
                  "specular_roughness": 0.1})),
    ("NoSpecular", mtlx({"base_color": (0.6, 0.6, 0.6), "specular": 0,
                         "specular_roughness": 0.1})),
    ("Emissive", mtlx({"base_color": (0, 0, 0), "emission": 2, "emission_color": WARM})),
    ("Opacity", mtlx({"base_color": TEAL, "opacity": (0.5, 0.5, 0.5)})),
    ("Clamped", mtlx({"base": 1.5, "base_color": (1, 0.5, -0.25), "metalness": -1,
                      "specular_roughness": 1.5})),
    # Lobes the material IR lacks are reported and ignored.
    ("Lobes", mtlx({"base_color": TEAL, "coat": 1, "sheen": 0.5, "subsurface": 1})),
    # Both surfaces: the MaterialX one wins.
    ("Precedence", mtlx({"base_color": (0.1, 0.2, 0.8)},
                        preview={"diffuseColor": (0.8, 0.1, 0.05)})),
    ("Srgb", mtlx(PALETTE_LOOKUP, Image=SRGB_PALETTE)),
    ("Raw", mtlx(PALETTE_LOOKUP, Image=image("color3", "palette.png"))),
    ("WeightedImage", mtlx({"base": 0.5, **PALETTE_LOOKUP}, Image=SRGB_PALETTE)),
    ("Channels", mtlx({"base_color": (0.95, 0.64, 0.54),
                       "metalness": output("Metal", OUT),
                       "specular_roughness": output("Ramp", OUT)},
                      Metal=("ND_extract_vector3", {"in": output("Orm", OUT), "index": 2}),
                      Orm=image("vector3", "rgba.png"), Ramp=image("float", "ramp.png"))),
    ("EmissionMap", mtlx({"base_color": (0, 0, 0), "emission": 1,
                          "emission_color": output("Glow", OUT)},
                         Glow=("ND_convert_vector3_color3", {"in": output("Image", OUT)}),
                         Image=image("vector3", "palette.png"))),
    ("Clamp", mtlx(PALETTE_LOOKUP, Image=image("color3", "palette.png", "srgb_texture",
                                               uaddressmode="clamp", vaddressmode="clamp"))),
    ("Mirror", mtlx(PALETTE_LOOKUP, Image=image("color3", "palette.png", "srgb_texture",
                                                uaddressmode="mirror", vaddressmode="mirror"))),
    ("Constant", mtlx(PALETTE_LOOKUP,
                      Image=image("color3", "palette.png", "srgb_texture",
                                  uaddressmode="constant", vaddressmode="constant"))),
    ("Named", mtlx(PALETTE_LOOKUP,
                   Image=image("color3", "palette.png", "srgb_texture",
                               texcoord=output("Coords", OUT)),
                   Coords=("ND_geompropvalue_vector2", {"geomprop": "uv1"}))),
    ("NormalMap", mtlx({"base_color": (0.7, 0.7, 0.7), "normal": output("Normal", OUT),
                        "specular_roughness": 0.4},
                       Normal=("ND_normalmap_vector2", {"in": output("Bumps", OUT)}),
                       Bumps=image("vector3", "tilts.png"))),
    ("NormalScale", mtlx({"base_color": (0.7, 0.7, 0.7), "normal": output("Normal", OUT),
                          "specular_roughness": 0.4},
                         Normal=("ND_normalmap_vector2",
                                 {"in": output("Bumps", OUT), "scale": (0.5, 0.5)}),
                         Bumps=image("vector3", "tilts.png"))),
    ("Tiled", mtlx(PALETTE_LOOKUP,
                   Image=("ND_tiledimage_color3", {"file": "./textures/palette.png",
                                                   "colorSpace": "srgb_texture",
                                                   "uvtiling": (1, 1)}))),
    ("Fileless", mtlx(PALETTE_LOOKUP, Image=image("color3", default=(0.2, 0.6, 0.9)))),
    # A graph the translator does not fold, a power of a lookup: the input
    # keeps its default.
    ("Untranslated", mtlx({"base_color": output("Power", OUT)},
                          Power=("ND_power_color3FA",
                                 {"in1": output("Image", OUT), "in2": 0.5}),
                          Image=SRGB_PALETTE)),
]


def mtlx_shader(material, name, kind, inputs, outputs):
    """A MaterialX Shader prim's lines, inputs in name order, an image's
    file with its colour space (`colorSpace`) and another input with its own
    (`colorSpace:<input>`), then `outputs` (name, type) pairs."""
    lines = [f'            def Shader "{name}"', "            {",
             f'                uniform token info:id = "{kind}"']
    for key in sorted(inputs):
        if key.startswith("colorSpace"):
            continue
        authored = inputs[key]
        space = inputs.get("colorSpace" if key == "file" else f"colorSpace:{key}")
        prefix = f"{MTLX_INPUT_TYPES[kind][key]} inputs:{key}"
        if isinstance(authored, tuple) and authored and authored[0] == "connect":
            lines.append(f"                {prefix}.connect = "
                         f"<{material}/{authored[1]}.outputs:{authored[2]}>")
        elif space is not None:
            lines += [f"                {prefix} = "
                      f"{value(MTLX_INPUT_TYPES[kind][key], authored)} (",
                      f'                    colorSpace = "{space}"',
                      "                )"]
        else:
            lines.append(f"                {prefix} = "
                         f"{value(MTLX_INPUT_TYPES[kind][key], authored)}")
    lines += [f"                {output_type} outputs:{output_name}"
              for output_name, output_type in outputs]
    return lines + ["            }"]


def mtlx_looks(root, materials):
    """The Looks scope of `root`'s (name, MaterialX material) pairs."""
    lines = ['    def Scope "Looks"', "    {"]
    for index, (name, material) in enumerate(materials):
        path = f"/{root}/Looks/{name}"
        lines += [
            f'        def Material "{name}"',
            "        {",
            f"            token outputs:mtlx:surface.connect = <{path}/Surface.outputs:out>",
        ]
        if material["preview"] is not None:
            lines.append(f"            token outputs:surface.connect = "
                         f"<{path}/Preview.outputs:surface>")
            lines += [""] + shader(path, "Preview", "UsdPreviewSurface", material["preview"])
            lines += ["                token outputs:surface", "            }"]
        lines += [""] + mtlx_shader(path, "Surface",
                                    material.get("kind", "ND_standard_surface_surfaceshader"),
                                    {**material["surface"],
                                     **{f"colorSpace:{key}": space
                                        for key, space in material["spaces"].items()}},
                                    [("out", "token")])
        for node in sorted(material["nodes"]):
            kind, inputs = material["nodes"][node]
            outputs = MTLX_OUTPUT_TYPES[kind]
            lines += [""] + mtlx_shader(path, node, kind, inputs,
                                        [("out", outputs)] if isinstance(outputs, str)
                                        else outputs)
        lines.append("        }")
        if index + 1 < len(materials):
            lines.append("")
    return lines + ["    }"]


def materialx():
    unit_st = primvar("st", UNIT)
    wide_st = primvar("st", WIDE)
    named_st = unit_st + primvar("uv1", ((1, 0), (1, 1), (0, 1), (0, 0)))
    sphere_scale, card_scale = (0.35, 0.35, 0.35), (0.7, 0.7, 0.7)
    smooth = normal_attribute("normals", sphere(COARSE_SEGMENTS, COARSE_RINGS)[0])
    # Rows from the top: constants on spheres; constants on cards, ignored
    # lobes and surface precedence; images, weights and channels; address
    # modes over WIDE and a named coordinate set; then normal maps, an
    # identity tiled image, an image without a file and an untranslated
    # node. Each entry is the object's name, the class it inherits, its
    # material, the lines it adds and its scale.
    rows = [
        [(name, "_Sphere", name, smooth, sphere_scale)
         for name in ("Defaults", "Weighted", "Metal", "Ior", "NoSpecular")],
        [(name, "_Card", name, [], card_scale)
         for name in ("Emissive", "Opacity", "Clamped", "Lobes", "Precedence")],
        [(name, "_Card", name, unit_st, card_scale)
         for name in ("Srgb", "Raw", "WeightedImage", "Channels", "EmissionMap")],
        [("Periodic", "_Card", "Srgb", wide_st, card_scale),
         ("Clamp", "_Card", "Clamp", wide_st, card_scale),
         ("Mirror", "_Card", "Mirror", wide_st, card_scale),
         ("Constant", "_Card", "Constant", wide_st, card_scale),
         ("Named", "_Card", "Named", named_st, card_scale)],
        [("NormalMap", "_Sphere", "NormalMap", smooth + primvar("st", latlong((4, 2))),
          sphere_scale),
         ("NormalScale", "_Card", "NormalScale", unit_st, card_scale),
         ("Tiled", "_Card", "Tiled", unit_st, card_scale),
         ("Fileless", "_Card", "Fileless", [], card_scale),
         ("Untranslated", "_Card", "Untranslated", unit_st, card_scale)],
    ]
    lines = header("MaterialMtlx", "SetMaterialMtlx", sphere_class() + CARD_CLASS)
    lines += mtlx_looks("MaterialMtlx", MTLX_LOOKS)
    lines += ["", '    def Scope "Objects"', "    {"]
    for y, row in zip(CARD_ROWS, rows):
        for x, (name, base, material, extra, scale) in zip(CARD_COLUMNS, row):
            lines += [
                f'        def Mesh "{name}" (',
                '            prepend apiSchemas = ["MaterialBindingAPI"]',
                f"            prepend inherits = </{base}>",
                "        )",
                "        {",
                f"            rel material:binding = </MaterialMtlx/Looks/{material}>",
                *extra,
                f"            float3 xformOp:scale = ({', '.join(number(c) for c in scale)})",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                "        }",
            ]
            if (x, y) != (CARD_COLUMNS[-1], CARD_ROWS[-1]):
                lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


# material-transmission-v1's materials, every one a Standard Surface whose
# transmission is a constant unless named otherwise.
AMBER = (0.9, 0.45, 0.15)

def float32(value):
    """`value` rounded to single precision, as a USD float attribute holds
    it."""
    return struct.unpack("f", struct.pack("f", value))[0]


def srgb_to_linear(value):
    """MaterialX's srgb_texture decoding of a single-precision component."""
    value = float32(value)
    return float32(value / 12.92 if value <= 0.04045 else ((value + 0.055) / 1.055) ** 2.4)


COPPER = (0.95, 0.64, 0.54)
GREY_CARD = {"base_color": (0.7, 0.7, 0.7), "specular_roughness": 0.4}
SRGB_ORANGE = (0.8, 0.4, 0.2)
PALETTE_FILE = {"file": "./textures/palette.png", "colorSpace": "srgb_texture"}
HALF = ("ND_multiply_color3FA", {"in1": output("Image", OUT), "in2": 0.5})
# One placement, through ND_place2d in both orders and through glTF's.
PLACED = {"scale": (2, 1), "rotate": 30, "offset": (0.1, 0.2)}


def placed(order):
    return mtlx(PALETTE_LOOKUP,
                Image=image("color3", "palette.png", "srgb_texture",
                            texcoord=output("Place", OUT)),
                Place=("ND_place2d_vector2",
                       {"texcoord": output("Coords", OUT), "pivot": (0.5, 0.5),
                        "operationorder": order, **PLACED}),
                Coords=("ND_texcoord_vector2", {}))


# material-graphs-v1's materials (docs/design/MATERIALX_TRANSLATION.md
# section 7), a row of five to each subject: colour spaces and channels;
# arithmetic; coordinates; normals and more arithmetic; defaults, constant
# folding and a graph that is diagnosed.
GRAPH_LOOKS = [
    ("SrgbConstant", mtlx({"base_color": SRGB_ORANGE},
                          spaces={"base_color": "srgb_texture"})),
    ("LinearConstant", mtlx({"base_color": tuple(srgb_to_linear(c) for c in SRGB_ORANGE)})),
    ("SrgbImage", mtlx(PALETTE_LOOKUP, Image=SRGB_PALETTE)),
    ("RawImage", mtlx(PALETTE_LOOKUP, Image=image("color3", "palette.png"))),
    ("Separate", mtlx({"base_color": COPPER, "metalness": output("Split", "outz"),
                       "specular_roughness": output("Split", "outy")},
                      Split=("ND_separate3_vector3", {"in": output("Orm", OUT)}),
                      Orm=image("vector3", "rgba.png"))),

    ("ColorImage", mtlx({"base_color": output("Image", "outcolor")},
                        Image=("ND_gltf_colorimage",
                               {**PALETTE_FILE, "color": (1, 0.5, 0.25, 1)}))),
    # The same half-bright image three ways.
    ("Multiply", mtlx({"base_color": output("Half", OUT)}, Half=HALF, Image=SRGB_PALETTE)),
    ("Mix", mtlx({"base_color": output("Half", OUT)},
                 Half=("ND_mix_color3", {"fg": output("Image", OUT), "bg": (0, 0, 0),
                                         "mix": 0.5}),
                 Image=SRGB_PALETTE)),
    ("Weighted", mtlx({"base": 0.5, **PALETTE_LOOKUP}, Image=SRGB_PALETTE)),
    ("Add", mtlx({"base_color": output("Lifted", OUT)},
                 Lifted=("ND_add_color3FA", {"in1": output("Half", OUT), "in2": 0.1}),
                 Half=HALF, Image=SRGB_PALETTE)),

    ("Tiled", mtlx(PALETTE_LOOKUP,
                   Image=("ND_tiledimage_color3",
                          {**PALETTE_FILE, "uvtiling": (2, 3), "uvoffset": (0.25, 0.5)}))),
    ("PlaceSrt", placed(0)),
    ("PlaceTrs", placed(1)),
    ("GltfRotated", mtlx(PALETTE_LOOKUP,
                         Image=("ND_gltf_image_color3_color3_1_0",
                                {**PALETTE_FILE, **PLACED}))),
    ("CoordinateMath", mtlx(PALETTE_LOOKUP,
                            Image=image("color3", "palette.png", "srgb_texture",
                                        texcoord=output("Shifted", OUT)),
                            Shifted=("ND_add_vector2",
                                     {"in1": output("Scaled", OUT), "in2": (0.25, 0)}),
                            Scaled=("ND_multiply_vector2",
                                    {"in1": output("Coords", OUT), "in2": (2, 2)}),
                            Coords=("ND_geompropvalue_vector2", {"geomprop": "st"}))),

    # The same normal map two ways.
    ("GltfNormal", mtlx({**GREY_CARD, "normal": output("Normal", OUT)},
                        Normal=("ND_gltf_normalmap_vector3_1_0",
                                {"file": "./textures/tilts.png"}))),
    ("NormalMap", mtlx({**GREY_CARD, "normal": output("Normal", OUT)},
                       Normal=("ND_normalmap_float", {"in": output("Bumps", OUT)}),
                       Bumps=image("vector3", "tilts.png"))),
    ("Invert", mtlx({"base_color": output("Negative", OUT)},
                    Negative=("ND_invert_color3", {"in": output("Image", OUT)}),
                    Image=SRGB_PALETTE)),
    ("Combine", mtlx({"base_color": output("Joined", OUT)},
                     Joined=("ND_combine3_color3",
                             {"in1": output("Dim", OUT), "in2": output("Split", "outg"),
                              "in3": output("Split", "outb")}),
                     Dim=("ND_multiply_float", {"in1": output("Split", "outr"), "in2": 0.5}),
                     Split=("ND_separate3_color3", {"in": output("Image", OUT)}),
                     Image=SRGB_PALETTE)),
    # A clamp to the input's own range changes nothing: SrgbImage again.
    ("Clamp", mtlx({"base_color": output("Clamped", OUT)},
                   Clamped=("ND_clamp_color3", {"in": output("Image", OUT)}),
                   Image=SRGB_PALETTE)),

    # An unconnected mix weight is 0: the background.
    ("MixDefault", mtlx({"base_color": output("Mixed", OUT)},
                        Mixed=("ND_mix_color3", {"fg": output("Image", OUT),
                                                 "bg": (0.2, 0.6, 0.9)}),
                        Image=SRGB_PALETTE)),
    # An image without a file is its default, here times glTF's factor.
    ("Fileless", mtlx({"base_color": output("Image", OUT)},
                      Image=("ND_gltf_image_color3_color3_1_0",
                             {"default": (0.5, 0.5, 0.5), "factor": (0.4, 1, 1.6)}))),
    ("Folded", mtlx({"base_color": output("Squared", OUT)},
                    Squared=("ND_power_color3FA", {"in1": output("Sum", OUT), "in2": 2}),
                    Sum=("ND_add_color3", {"in1": (0.2, 0.3, 0.4), "in2": (0.1, 0.1, 0.1)}))),
    ("Alpha", mtlx({"base_color": output("Rgb", OUT), "specular_roughness": output("A", OUT)},
                   Rgb=("ND_convert_color4_color3", {"in": output("Image", OUT)}),
                   A=("ND_extract_color4", {"in": output("Image", OUT), "index": 3}),
                   Image=image("color4", "rgba.png"))),
    # Two lookups under one node do not fold: the input keeps its default.
    ("Diagnosed", mtlx({"base_color": output("Product", OUT)},
                       Product=("ND_multiply_color3",
                                {"in1": output("Image", OUT), "in2": output("Other", OUT)}),
                       Image=SRGB_PALETTE, Other=image("color3", "palette.png"))),
]


def graphs():
    unit_st = primvar("st", UNIT)
    lines = header("MaterialGraphs", "SetMaterialGraphs", CARD_CLASS)
    lines += mtlx_looks("MaterialGraphs", GRAPH_LOOKS)
    lines += ["", '    def Scope "Objects"', "    {"]
    for index, (name, _) in enumerate(GRAPH_LOOKS):
        x, y = CARD_COLUMNS[index % 5], CARD_ROWS[index // 5]
        lines += [
            f'        def Mesh "{name}" (',
            '            prepend apiSchemas = ["MaterialBindingAPI"]',
            "            prepend inherits = </_Card>",
            "        )",
            "        {",
            f"            rel material:binding = </MaterialGraphs/Looks/{name}>",
            *unit_st,
            "            float3 xformOp:scale = (0.7, 0.7, 0.7)",
            f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
            '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
            "        }",
        ]
        if index + 1 < len(GRAPH_LOOKS):
            lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


def gltf(surface, spaces=None, **nodes):
    """A material whose surface is MaterialX's glTF PBR."""
    return {**mtlx(surface, None, spaces, **nodes), "kind": "ND_gltf_pbr_surfaceshader"}


# A glTF base colour texture as usd-gltf-plugins authors it: a colour-4
# image, its colour and, for a factor, a product.
GLTF_PALETTE = {"Image": image("color4", "palette.png", "srgb_texture"),
                "Rgb": ("ND_convert_color4_color3", {"in": output("Image", OUT)})}
GLTF_DIELECTRIC = {"metallic": 0, "roughness": 0.6}
GLTF_FACTOR = (1, 0.5, 0.25)
GLTF_GREY = {"base_color": (0.7, 0.7, 0.7), "metallic": 0, "roughness": 0.4}
GLTF_TEAL = {"base_color": TEAL, "metallic": 0, "roughness": 0.5}
GLTF_RED = {"base_color": (0.8, 0.2, 0.1), "metallic": 0, "roughness": 0.5}
GLTF_CUTOUT = {"Image": image("color4", "cutout.png", "srgb_texture"),
               "Rgb": ("ND_convert_color4_color3", {"in": output("Image", OUT)}),
               "A": ("ND_extract_color4", {"in": output("Image", OUT), "index": 3})}
# material-gltf-v1's materials (docs/design/GLTF_PBR.md section 8.3), a row
# of five to each subject: constants; textures; normals and emission; alpha;
# then an unlit material and inputs the model does not represent
# (docs/design/GLTF_PBR_EXTENSIONS.md section 7.4).
GLTF_LOOKS = [
    ("Defaults", gltf({})),
    ("Dielectric", gltf(GLTF_RED)),
    ("Glossy", gltf({"base_color": (0.5, 0.5, 0.5), "metallic": 0, "roughness": 0.1})),
    ("Metal", gltf({"base_color": COPPER, "metallic": 1, "roughness": 0.3})),
    ("Mixed", gltf({"base_color": (0.9, 0.6, 0.2), "metallic": 0.5, "roughness": 0.3})),

    ("Image", gltf({**GLTF_DIELECTRIC, "base_color": output("Rgb", OUT)}, **GLTF_PALETTE)),
    # The same tinted image in the plugin's nodes and in glTF's own.
    ("Factor", gltf({**GLTF_DIELECTRIC, "base_color": output("Tint", OUT)},
                    Tint=("ND_multiply_color3", {"in1": output("Rgb", OUT),
                                                 "in2": GLTF_FACTOR}),
                    **GLTF_PALETTE)),
    ("ColorImage", gltf({**GLTF_DIELECTRIC, "base_color": output("Image", "outcolor")},
                        Image=("ND_gltf_colorimage",
                               {**PALETTE_FILE, "color": (*GLTF_FACTOR, 1)}))),
    # Roughness from green and metallic from blue of one image.
    ("Packed", gltf({"base_color": COPPER, "metallic": output("Metallic", OUT),
                     "roughness": output("Roughness", OUT)},
                    Metallic=("ND_extract_vector4", {"in": output("Orm", OUT), "index": 2}),
                    Roughness=("ND_extract_vector4", {"in": output("Orm", OUT), "index": 1}),
                    Orm=image("vector4", "rgba.png"))),
    ("Rotated", gltf({**GLTF_DIELECTRIC, "base_color": output("Image", "outcolor")},
                     Image=("ND_gltf_colorimage", {**PALETTE_FILE, **PLACED}))),

    # The same normal map two ways, and on a metal.
    ("GltfNormal", gltf({**GLTF_GREY, "normal": output("Normal", OUT)},
                        Normal=("ND_gltf_normalmap_vector3_1_0",
                                {"file": "./textures/tilts.png"}))),
    ("NormalMap", gltf({**GLTF_GREY, "normal": output("Normal", OUT)},
                       Normal=("ND_normalmap_float", {"in": output("Bumps", OUT)}),
                       Bumps=image("vector3", "tilts.png"))),
    ("NormalMetal", gltf({"base_color": COPPER, "metallic": 1, "roughness": 0.25,
                          "normal": output("Normal", OUT)},
                         Normal=("ND_gltf_normalmap_vector3_1_0",
                                 {"file": "./textures/tilts.png"}))),
    ("Emissive", gltf({**GLTF_GREY, "emissive": WARM})),
    ("EmissiveMap", gltf({**GLTF_GREY, "emissive": output("Image", OUT),
                          "emissive_strength": 2},
                         Image=SRGB_PALETTE)),

    # OPAQUE does not read its alpha.
    ("Opaque", gltf({**GLTF_TEAL, "alpha": 0.3})),
    ("Mask", gltf({**GLTF_DIELECTRIC, "base_color": output("Rgb", OUT),
                   "alpha": output("A", OUT), "alpha_mode": 1}, **GLTF_CUTOUT)),
    # Every alpha passes a cutoff of 0, and none one above 1.
    ("MaskZero", gltf({**GLTF_TEAL, "alpha": 0.2, "alpha_mode": 1, "alpha_cutoff": 0})),
    ("MaskAll", gltf({**GLTF_TEAL, "alpha_mode": 1, "alpha_cutoff": 1.5})),
    ("Blend", gltf({**GLTF_DIELECTRIC, "base_color": output("Rgb", OUT),
                    "alpha": output("A", OUT), "alpha_mode": 2}, **GLTF_CUTOUT)),

    # Inputs the model does not represent leave the rest of the material.
    ("Iridescence", gltf({**GLTF_RED, "iridescence": 1})),
    ("Thickness", gltf({**GLTF_RED, "thickness": 1})),
    # As the plugin authors KHR_materials_unlit: without a reflection lobe.
    ("Unlit", gltf({"base_color": (0, 0, 0), "metallic": 0, "roughness": 1,
                    "specular": 0, "emissive": TEAL})),
    ("Anisotropy", gltf({**GLTF_RED, "anisotropy_strength": 1})),
    # Vertex colour is not translated: base_color keeps its default.
    ("VertexColor", gltf({**GLTF_DIELECTRIC, "base_color": output("Tint", OUT)},
                         Tint=("ND_multiply_color3", {"in1": output("Color", OUT),
                                                      "in2": GLTF_FACTOR}),
                         Color=("ND_geompropvalue_color3", {"geomprop": "displayColor"}))),
]


# One scalar image for every textured weight: rgba.png's channels.
GLTF_SCALARS = {"Scalars": image("vector4", "rgba.png")}


def gltf_scalar(index):
    return ("ND_extract_vector4", {"in": output("Scalars", OUT), "index": index})


GLTF_COAT_NORMAL = {"CoatNormal": ("ND_gltf_normalmap_vector3_1_0",
                                   {"file": "./textures/tilts.png"})}
GLTF_DARK = {"base_color": (0.05, 0.05, 0.08), "metallic": 0, "roughness": 0.8}
GLTF_GLASS = {"base_color": (1, 1, 1), "metallic": 0, "transmission": 1}
# material-gltf-extensions-v1's materials (docs/design/GLTF_PBR_EXTENSIONS.md
# section 7.4), a row of five to each subject: the dielectric's reflection;
# transmission; clearcoat; sheen; then everything together, textured
# weights and inputs the model does not represent.
GLTF_EXTENSION_LOOKS = [
    # An index of 1 reflects nothing; 2.4 four times the default's.
    ("IorOne", gltf({**GLTF_RED, "roughness": 0.2, "ior": 1})),
    ("IorHigh", gltf({**GLTF_RED, "roughness": 0.2, "ior": 2.4})),
    ("SpecularHalf", gltf({**GLTF_RED, "roughness": 0.2, "specular": 0.5})),
    # A coloured reflection dims the base by its largest channel.
    ("SpecularTint", gltf({"base_color": (0.6, 0.6, 0.6), "metallic": 0, "roughness": 0.2,
                           "ior": 2.4, "specular_color": (1, 0.3, 0.1)})),
    ("SpecularMap", gltf({**GLTF_RED, "roughness": 0.2, "ior": 2.4,
                          "specular": output("Specular", OUT)},
                         Specular=gltf_scalar(0), **GLTF_SCALARS)),

    # A thin surface: light passes straight through, tinted by base_color.
    ("Glass", gltf({**GLTF_GLASS, "roughness": 0})),
    ("GlassRough", gltf({**GLTF_GLASS, "roughness": 0.4})),
    ("GlassTinted", gltf({**GLTF_GLASS, "base_color": TEAL, "roughness": 0})),
    ("GlassHalf", gltf({**GLTF_GLASS, "base_color": (0.9, 0.6, 0.2), "roughness": 0.3,
                        "transmission": 0.5})),
    ("GlassMap", gltf({**GLTF_GLASS, "roughness": 0.1,
                       "transmission": output("Transmission", OUT)},
                      Transmission=gltf_scalar(1), **GLTF_SCALARS)),

    ("Coat", gltf({**GLTF_RED, "roughness": 0.7, "clearcoat": 1})),
    ("CoatMetal", gltf({"base_color": COPPER, "metallic": 1, "roughness": 0.4,
                        "clearcoat": 0.5})),
    ("CoatRough", gltf({**GLTF_RED, "roughness": 0.7, "clearcoat": 1,
                        "clearcoat_roughness": 0.5})),
    # A normal-mapped base under a smooth coat: the coat keeps the mesh's
    # normal.
    ("CoatOverBumps", gltf({**GLTF_RED, "roughness": 0.7, "clearcoat": 1,
                            "normal": output("Normal", OUT)},
                           Normal=("ND_gltf_normalmap_vector3_1_0",
                                   {"file": "./textures/tilts.png"}))),
    # And a smooth base under a coat with a map of its own.
    ("CoatNormal", gltf({**GLTF_RED, "roughness": 0.7, "clearcoat": 1,
                         "clearcoat_normal": output("CoatNormal", OUT)},
                        **GLTF_COAT_NORMAL)),

    ("Sheen", gltf({**GLTF_DARK, "sheen_color": (1, 1, 1), "sheen_roughness": 0.7})),
    ("SheenColor", gltf({**GLTF_DARK, "sheen_color": (0.9, 0.4, 0.1),
                         "sheen_roughness": 0.5})),
    ("SheenRough", gltf({**GLTF_DARK, "sheen_color": (0.5, 0.5, 0.5),
                         "sheen_roughness": 1})),
    ("SheenMap", gltf({**GLTF_DARK, "sheen_color": output("Rgb", OUT),
                       "sheen_roughness": output("Roughness", OUT)},
                      Roughness=gltf_scalar(1), **GLTF_SCALARS, **GLTF_PALETTE)),
    ("SheenCoat", gltf({**GLTF_DARK, "sheen_color": (0.9, 0.4, 0.1), "sheen_roughness": 0.5,
                        "clearcoat": 1})),

    ("All", gltf({"base_color": (0.9, 0.6, 0.2), "metallic": 0.3, "roughness": 0.4,
                  "ior": 1.8, "specular": 0.8, "specular_color": (1, 0.8, 0.6),
                  "transmission": 0.4, "clearcoat": 0.7, "clearcoat_roughness": 0.2,
                  "sheen_color": (0.3, 0.5, 0.8), "sheen_roughness": 0.6})),
    ("CoatMap", gltf({**GLTF_RED, "roughness": 0.7, "clearcoat": output("Coat", OUT),
                      "clearcoat_roughness": output("CoatRoughness", OUT)},
                     Coat=gltf_scalar(0), CoatRoughness=gltf_scalar(2), **GLTF_SCALARS)),
    ("SpecularColorMap", gltf({"base_color": (0.6, 0.6, 0.6), "metallic": 0,
                               "roughness": 0.2, "ior": 2.4,
                               "specular_color": output("Rgb", OUT)}, **GLTF_PALETTE)),
    # Volume is not represented: the surface stays thin.
    ("Thickness", gltf({**GLTF_GLASS, "base_color": TEAL, "roughness": 0, "thickness": 1})),
    # Nor are a thin film and anisotropy, under a coat that is.
    ("Diagnosed", gltf({**GLTF_RED, "roughness": 0.7, "clearcoat": 1, "iridescence": 1,
                        "anisotropy_strength": 1})),
]
# The looks drawn on coarse spheres; those with a lookup wrap the sphere in
# (s, t). The rest are cards at the unit square.
GLTF_SPHERES = {"Defaults", "Dielectric", "Glossy", "Metal", "Mixed", "NormalMetal"}
GLTF_WRAPPED = {"NormalMetal"}
GLTF_EXTENSION_SPHERES = {
    "IorOne", "IorHigh", "SpecularHalf", "SpecularTint", "SpecularMap", "Coat", "CoatMetal",
    "CoatRough", "CoatOverBumps", "CoatNormal", "Sheen", "SheenColor", "SheenRough",
    "SheenMap", "SheenCoat", "All", "CoatMap", "SpecularColorMap", "Diagnosed"}
GLTF_EXTENSION_WRAPPED = {"SpecularMap", "CoatOverBumps", "CoatNormal", "SheenMap", "CoatMap",
                          "SpecularColorMap"}


def gltf_pbr():
    return material_grid("MaterialGltf", "SetMaterialGltf", GLTF_LOOKS, GLTF_SPHERES,
                     GLTF_WRAPPED)


def gltf_extensions():
    return material_grid("MaterialGltfExtensions", "SetMaterialGltfExtensions",
                     GLTF_EXTENSION_LOOKS, GLTF_EXTENSION_SPHERES, GLTF_EXTENSION_WRAPPED)


def material_grid(root, mirror, materials, spheres, wrapped, *,
                  positions=None, diameter=0.7):
    unit_st = primvar("st", UNIT)
    sphere_scale, card_scale = (diameter / 2,) * 3, (diameter,) * 3
    smooth = normal_attribute("normals", sphere(COARSE_SEGMENTS, COARSE_RINGS)[0])
    lines = header(root, mirror, sphere_class() + CARD_CLASS)
    lines += mtlx_looks(root, materials)
    lines += ["", '    def Scope "Objects"', "    {"]
    for index, (name, _) in enumerate(materials):
        x, y = (positions[index] if positions is not None else
                (CARD_COLUMNS[index % 5], CARD_ROWS[index // 5]))
        if name in wrapped:
            extra = smooth + primvar("st", latlong((4, 2)))
        else:
            extra = smooth if name in spheres else unit_st
        scale = sphere_scale if name in spheres else card_scale
        lines += [
            f'        def Mesh "{name}" (',
            '            prepend apiSchemas = ["MaterialBindingAPI"]',
            f"            prepend inherits = </{'_Sphere' if name in spheres else '_Card'}>",
            "        )",
            "        {",
            f"            rel material:binding = </{root}/Looks/{name}>",
            *extra,
            f"            float3 xformOp:scale = ({', '.join(number(c) for c in scale)})",
            f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
            '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
            "        }",
        ]
        if index + 1 < len(materials):
            lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


def open_pbr():
    def look(inputs, **nodes):
        return {**mtlx(inputs, **nodes), "kind": "ND_open_pbr_surface_surfaceshader"}

    coat = dict(base_color=TEAL, coat_weight=1)
    layers = dict(coat, fuzz_weight=0.7, fuzz_color=WARM)
    spheres = [
        ("Base", look(dict(base_color=TEAL))),
        ("Coat", look(coat)),
        ("FuzzOverCoat", look(layers)),
        ("Metal", look(dict(layers, base_metalness=1))),
        ("CoatNormal", look(dict(coat, geometry_coat_normal=output("Normal", OUT)),
                            Normal=("ND_normalmap_float", {"in": output("Bumps", OUT)}),
                            Bumps=image("vector3", "tilts.png"))),
    ]
    cards = [(name, look(dict(layers, **{key: output("Ramp", OUT)}) | PALETTE_LOOKUP,
                         Ramp=image("float", "ramp.png"), Image=SRGB_PALETTE))
             for name, key in (("BaseMap", "base_weight"), ("Roughness", "specular_roughness"),
                               ("CoatMap", "coat_weight"), ("Darkening", "coat_darkening"),
                               ("FuzzMap", "fuzz_weight"))]
    positions = [(x, y) for y in (0.45, -0.45) for x in CARD_COLUMNS]
    return material_grid("MaterialOpenPbr", "SetMaterialOpenPbr", spheres + cards,
                         {name for name, _ in spheres}, {"CoatNormal"}, positions=positions)


def standard_surface_rows():
    """STANDARD_SURFACE §7.4. Keep comparisons within a row at the same height."""
    metal = dict(base_color=(0.95, 0.64, 0.54), metalness=1)
    rough = dict(base_color=TEAL, specular_roughness=0.65)
    coat = dict(rough, coat=1)
    sheen = dict(base_color=(0.04, 0.04, 0.04), sheen=1)
    emitter = dict(base=0, emission=2, emission_color=WARM, coat=1)
    glass = dict(transmission=1, specular_roughness=0)
    return [
        [(name, mtlx(dict(base_color=TEAL, diffuse_roughness=r)))
         for name, r in (("Diffuse", 0), ("DiffuseHalf", 0.5), ("DiffuseRough", 1))] + [
            ("BaseMaps", mtlx(dict(base=output("Weight", OUT), **PALETTE_LOOKUP),
                              Weight=image("float", "ramp.png"), Image=SRGB_PALETTE)),
            ("Metal", mtlx(metal)),
            ("TintedEdge", mtlx(dict(metal, specular_color=TEAL)))],
        [(name, mtlx(dict(base_color=TEAL, **inputs))) for name, inputs in (
            ("SpecOff", dict(specular=0)), ("SpecHalf", dict(specular=0.5)),
            ("SpecFull", dict(specular=1)), ("Saturated", dict(specular_color=(1, 0, 0))),
            ("Matched", dict(specular_IOR=1)), ("Dense", dict(specular_IOR=2.4)))],
        [("HalfCoat", mtlx(dict(rough, coat=0.5))), ("FullCoat", mtlx(coat)),
         ("HalfMetalCoat", mtlx(dict(metal, coat=0.5))),
         ("FullMetalCoat", mtlx(dict(metal, coat=1))),
         ("TintedCoat", mtlx(dict(coat, coat_color=WARM))),
         ("DenseCoat", mtlx(dict(coat, coat_IOR=1.8))),
         ("CoatNormal", mtlx(dict(coat, coat_normal=output("Normal", OUT)),
                             Normal=("ND_normalmap_float", {"in": output("Bumps", OUT)}),
                             Bumps=image("vector3", "tilts.png"))),
         ("CoatEffects", mtlx(dict(coat, coat_affect_color=1, coat_affect_roughness=1)))],
        [(prefix + suffix, mtlx(dict(sheen, sheen_color=color, sheen_roughness=r)))
         for prefix, color in (("White", (1, 1, 1)), ("Warm", WARM))
         for suffix, r in (("Smooth", 0), ("Half", 0.5), ("Rough", 1))] + [
            ("NoReflection", mtlx(dict(sheen, sheen_roughness=0.5, specular=0))),
            ("CoatedSheen", mtlx(dict(sheen, sheen_color=WARM, coat=1, coat_color=TEAL)))],
        [("ClearEmitter", mtlx(emitter)), ("TintedEmitter", mtlx(dict(emitter, coat_color=TEAL))),
         ("TransmissionMap", mtlx(dict(glass, transmission=output("Weight", OUT), thin_walled=True),
                                  Weight=image("float", "ramp.png"))),
         ("RoughGlass", mtlx(dict(glass, transmission_extra_roughness=0.3))),
         ("NoSpecular", mtlx(dict(glass, specular=0)))],
        [("Subsurface", mtlx(dict(subsurface=1))), ("Film", mtlx(dict(thin_film_thickness=500))),
         ("Anisotropy", mtlx(dict(specular_anisotropy=0.8))),
         ("CoatAnisotropy", mtlx(dict(coat=1, coat_anisotropy=0.8)))],
    ]


def standard_surface():
    rows = standard_surface_rows()
    materials = [item for row in rows for item in row]
    positions = [((x - (len(row) - 1) / 2) * 0.5, (2.5 - y) * 0.64)
                 for y, row in enumerate(rows) for x in range(len(row))]
    cards = {"BaseMaps", "TransmissionMap", "CoatedSheen"}
    spheres = {name for name, _ in materials} - cards
    return material_grid("MaterialStandardSurface", "SetMaterialStandardSurface",
                         materials, spheres, {"CoatNormal"}, positions=positions, diameter=0.44)


TRANSMISSION_LOOKS = [
    ("Smooth", mtlx({"transmission": 1, "specular_roughness": 0})),
    ("Rough", mtlx({"transmission": 1, "specular_roughness": 0.35})),
    ("Tinted", mtlx({"transmission": 1, "transmission_color": AMBER,
                     "specular_roughness": 0})),
    # Index 1: straight through, tinted, at any roughness.
    ("Matched", mtlx({"transmission": 1, "transmission_color": (0.5, 0.8, 0.9),
                      "specular_IOR": 1, "specular_roughness": 0.4})),
    ("Partial", mtlx({"transmission": 0.5, "base_color": TEAL, "metalness": 0.25,
                      "specular_roughness": 0.15})),
    ("ThinSmooth", mtlx({"transmission": 1, "thin_walled": True,
                         "specular_roughness": 0})),
    ("ThinRough", mtlx({"transmission": 1, "thin_walled": True,
                        "specular_roughness": 0.4})),
    ("ThinTinted", mtlx({"transmission": 1, "thin_walled": True,
                         "transmission_color": (0.3, 0.7, 0.9), "specular_roughness": 0.1})),
    ("ThinMatched", mtlx({"transmission": 1, "thin_walled": True,
                          "transmission_color": (0.9, 0.6, 0.3), "specular_IOR": 1})),
    ("ThinDense", mtlx({"transmission": 1, "thin_walled": True, "specular_IOR": 2.42,
                        "specular_roughness": 0})),
    # Under a positive depth the colour is absorption, which is not
    # represented: the light stays untinted.
    ("Depth", mtlx({"transmission": 1, "transmission_color": AMBER,
                    "transmission_depth": 0.5, "specular_roughness": 0})),
    # specular 0 keeps specular_IOR to refract with.
    ("NoSpecular", mtlx({"transmission": 1, "specular": 0, "specular_IOR": 1.5,
                         "specular_roughness": 0.2})),
    # The medium's scattering and dispersion are ignored.
    ("Ignored", mtlx({"transmission": 1, "transmission_scatter": (0.5, 0.2, 0.1),
                      "transmission_dispersion": 20, "specular_roughness": 0.1})),
    # A graph-driven transmission keeps its default, 0.
    ("Graph", mtlx({"transmission": output("Ramp", OUT), "base_color": TEAL,
                    "specular_roughness": 0.3},
                   Ramp=image("float", "ramp.png"))),
]


def transmission():
    sphere_scale, card_scale = (0.35, 0.35, 0.35), (0.7, 0.7, 0.7)
    smooth = normal_attribute("normals", sphere(COARSE_SEGMENTS, COARSE_RINGS)[0])
    # Rows from the top, at the grid's middle three rows: solid spheres;
    # thin-walled cards; then a mirrored sphere and inputs that are not
    # represented. Each entry is the object's name, the class it inherits,
    # its material, the lines it adds and its scale.
    rows = [
        [(name, "_Sphere", name, smooth, sphere_scale)
         for name in ("Smooth", "Rough", "Tinted", "Matched", "Partial")],
        [(name, "_Card", name, [], card_scale)
         for name in ("ThinSmooth", "ThinRough", "ThinTinted", "ThinMatched", "ThinDense")],
        [("Mirrored", "_Sphere", "Smooth", smooth, (-0.35, 0.35, 0.35))] +
        [(name, "_Sphere", name, smooth, sphere_scale)
         for name in ("Depth", "NoSpecular", "Ignored", "Graph")],
    ]
    lines = header("MaterialTransmission", "SetMaterialTransmission",
                   sphere_class() + CARD_CLASS)
    lines += mtlx_looks("MaterialTransmission", TRANSMISSION_LOOKS)
    lines += ["", '    def Scope "Objects"', "    {"]
    for y, row in zip(CARD_ROWS[1:4], rows):
        for x, (name, base, material, extra, scale) in zip(CARD_COLUMNS, row):
            lines += [
                f'        def Mesh "{name}" (',
                '            prepend apiSchemas = ["MaterialBindingAPI"]',
                f"            prepend inherits = </{base}>",
                "        )",
                "        {",
                f"            rel material:binding = </MaterialTransmission/Looks/{material}>",
                *extra,
                f"            float3 xformOp:scale = ({', '.join(number(c) for c in scale)})",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                "        }",
            ]
            if (x, y) != (CARD_COLUMNS[-1], CARD_ROWS[3]):
                lines.append("")
    lines += ["    }", "}", ""]
    return "\n".join(lines)


def transform(**inputs):
    """A UsdTransform2d of the reader's st unless `in` says otherwise."""
    return ("UsdTransform2d", {"in": output("Reader", "result"), **inputs})


TRANSFORMED = output("Transform", "result")


def placed_palette(**inputs):
    """A base colour from the repeating palette under one transform."""
    return card({"diffuseColor": RGB},
                Texture=texture("palette.png", "sRGB", st=TRANSFORMED, wrap="repeat"),
                Transform=transform(**inputs), Reader=reader())


def placed_tilts(**inputs):
    """A normal map under one transform: its tangent frame must follow it."""
    return card({"diffuseColor": (0.7, 0.7, 0.7), "roughness": 0.4, "normal": RGB},
                Texture=texture("tilts.png", "raw", st=TRANSFORMED, wrap="repeat",
                                scale=(2, 2, 2, 1), bias=(-1, -1, -1, 0)),
                Transform=transform(**inputs), Reader=reader())


# material-transforms-v1's materials, whose names are their cards', on the
# grid's middle three rows. Rows from the top: a base colour under each part
# of the transform; normal maps, lookups with different transforms, a chain
# and an emission map; then coordinates that do not come from a mesh set,
# coverage, the identity and a connected parameter.
TRANSFORM_ROWS = [
    [("Scale", placed_palette(scale=(2, 2))),
     ("Rotate", placed_palette(rotation=30)),
     ("Translate", placed_palette(translation=(0.25, 0.5))),
     ("Combined", placed_palette(rotation=30, scale=(2, 1), translation=(0.25, 0))),
     ("Flip", placed_palette(scale=(-1, 1)))],
    [("NormalTurned", placed_tilts(rotation=90)),
     ("NormalTiled", placed_tilts(scale=(3, 3))),
     ("PerInput", card({"diffuseColor": RGB, "roughness": output("Ramp", "r")},
                       Texture=texture("palette.png", "sRGB", wrap="repeat"),
                       Ramp=texture("ramp.png", "raw", st=TRANSFORMED, wrap="repeat"),
                       Transform=transform(scale=(4, 4)), Reader=reader())),
     ("Chain", card({"diffuseColor": RGB},
                    Texture=texture("palette.png", "sRGB", st=TRANSFORMED, wrap="repeat"),
                    Transform=transform(**{"in": output("Inner", "result")}, rotation=45),
                    Inner=transform(scale=(2, 2)), Reader=reader())),
     ("Emission", card({"diffuseColor": (0, 0, 0), "emissiveColor": RGB},
                       Texture=texture("palette.png", "sRGB", st=TRANSFORMED, wrap="repeat"),
                       Transform=transform(rotation=60), Reader=reader()))],
    [("ConstantIn", card({"diffuseColor": RGB},
                         Texture=texture("palette.png", "sRGB", st=TRANSFORMED),
                         Transform=("UsdTransform2d", {"in": (0.5, 0.25),
                                                       "translation": (0.125, 0.5)}))),
     ("Absent", card({"diffuseColor": RGB},
                     Texture=texture("palette.png", "sRGB", st=TRANSFORMED),
                     Transform=transform(scale=(2, 2)),
                     Reader=reader("absent", fallback=(0.125, 0.25)))),
     ("Coverage", card({"diffuseColor": TEAL, "opacity": ALPHA, "opacityThreshold": 0.5},
                       Texture=texture("cutout.png", "sRGB", st=TRANSFORMED, wrap="repeat"),
                       Transform=transform(rotation=45), Reader=reader())),
     ("Identity", placed_palette()),
     # The parameter's connection leaves the lookup untranslated: it warns.
     ("Connected", card({"diffuseColor": RGB},
                        Texture=texture("palette.png", "sRGB", st=TRANSFORMED),
                        Transform=transform(rotation=output("Ramp", "r")),
                        Ramp=texture("ramp.png", "raw"), Reader=reader()))],
]


def objects(root, rows, ys):
    """The Objects scope: each entry is the mesh's name, the class it
    inherits, its material (None for unbound), the lines it adds, its scale
    and the lines it adds after its transform."""
    lines = ['    def Scope "Objects"', "    {"]
    for y, row in zip(ys, rows):
        for x, (name, base, material, extra, scale, after) in zip(CARD_COLUMNS, row):
            schemas = [] if material is None else ['            prepend apiSchemas = ["MaterialBindingAPI"]']
            binding = [] if material is None else [f"            rel material:binding = </{root}/Looks/{material}>"]
            lines += [
                f'        def Mesh "{name}" (',
                *schemas,
                f"            prepend inherits = </{base}>",
                "        )",
                "        {",
                *binding,
                *extra,
                f"            float3 xformOp:scale = ({', '.join(number(c) for c in scale)})",
                f"            double3 xformOp:translate = ({number(x)}, {number(y)}, 0)",
                '            uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:scale"]',
                *after,
                "        }",
            ]
            if (x, y) != (CARD_COLUMNS[-1], ys[-1]):
                lines.append("")
    return lines + ["    }"]


CARD_SCALE = (0.7, 0.7, 0.7)
SPHERE_SCALE = (0.35, 0.35, 0.35)
MIDDLE_ROWS = CARD_ROWS[1:4]


def transforms():
    unit_st = primvar("st", UNIT)
    rows = [[(name, "_Card", name, [] if name == "ConstantIn" else unit_st, CARD_SCALE, [])
             for name, _ in row] for row in TRANSFORM_ROWS]
    lines = header("MaterialTransforms", "SetMaterialTransforms", CARD_CLASS)
    lines += looks("MaterialTransforms", [look for row in TRANSFORM_ROWS for look in row])
    lines += [""] + objects("MaterialTransforms", rows, MIDDLE_ROWS)
    lines += ["}", ""]
    return "\n".join(lines)


# Two quads side by side: face 0 on the left, face 1 on the right. Their
# points run left to right along the bottom, then right to left along the top.
SPLIT_CLASS = [
    "# A card of two quads, left and right.",
    'class Mesh "_Split"',
    "{",
    "    int[] faceVertexCounts = [4, 4]",
    "    int[] faceVertexIndices = [0, 1, 4, 5, 1, 2, 3, 4]",
    "    point3f[] points = [(-0.5, -0.5, 0), (0, -0.5, 0), (0.5, -0.5, 0), "
    "(0.5, 0.5, 0), (0, 0.5, 0), (-0.5, 0.5, 0)]",
    '    uniform token subdivisionScheme = "none"',
    "}",
]
# st over the split card's faces, and uv1 with s and t exchanged.
SPLIT_ST = ((0, 0), (0.5, 0), (0.5, 1), (0, 1), (0.5, 0), (1, 0), (1, 1), (0.5, 1))
SPLIT_UV1 = tuple((t, s) for s, t in SPLIT_ST)
RED, BLUE, GREY = (0.8, 0.1, 0.05), (0.1, 0.2, 0.8), (0.6, 0.6, 0.6)


def color_primvar(name, values, interpolation="constant", indices=None, kind="color3f"):
    lines = [f"            {kind}[] primvars:{name} = [{vectors(values)}] (",
             f'                interpolation = "{interpolation}"', "            )"]
    if indices is not None:
        lines.append(f"            int[] primvars:{name}:indices = [{integers(indices)}]")
    return lines


def color_reader(varname, **inputs):
    """A material whose diffuseColor reads a colour primvar."""
    return card({"diffuseColor": output("Colors", "result"), "roughness": 0.4},
                Colors=("UsdPrimvarReader_float3", {"varname": varname, **inputs}))


SUBSET_LOOKS = [
    ("Grey", card({"diffuseColor": GREY, "roughness": 0.3})),
    ("Red", card({"diffuseColor": RED, "roughness": 0.3})),
    ("Blue", card({"diffuseColor": BLUE, "roughness": 0.3})),
    ("Glow", card({"emissiveColor": (2, 1, 0.5)})),
    ("Half", card({"diffuseColor": RED, "opacity": 0.5})),
    ("Palette", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                     Reader=reader())),
    ("Turned", card({"diffuseColor": RGB}, Texture=texture("palette.png", "sRGB"),
                    Reader=reader("uv1"))),
    ("Tint", color_reader("tint")),
]


def subset(root, name, indices, material=None, family="materialBind"):
    """A GeomSubset of faces, bound to `material` when one is given."""
    schemas = "" if material is None else ' (\n                prepend apiSchemas = ["MaterialBindingAPI"]\n            )'
    lines = ["", f'            def GeomSubset "{name}"{schemas}', "            {",
             '                uniform token elementType = "face"',
             f'                uniform token familyName = "{family}"',
             f"                int[] indices = [{integers(indices)}]"]
    if material is not None:
        lines.append(f"                rel material:binding = </{root}/Looks/{material}>")
    return lines + ["            }"]


def subsets():
    root = "MaterialSubsets"
    teal = [f"            color3f[] primvars:displayColor = [({', '.join(number(c) for c in TEAL)})]"]
    points = sphere(COARSE_SEGMENTS, COARSE_RINGS)[0]
    smooth = normal_attribute("normals", points)
    # The sphere's top two rings of faces: 16 triangles and 16 quads.
    top = list(range(32))
    tint = color_primvar("tint", ((1, 0, 0), (1, 0.5, 0), (1, 1, 0), (0, 1, 0), (0, 1, 1), (0, 0, 1)),
                         "vertex")
    rows = [
        [("Partial", "_Split", "Grey", [], CARD_SCALE, subset(root, "Right", [1], "Red")),
         ("Full", "_Split", "Grey", [], CARD_SCALE,
          subset(root, "Left", [0], "Red") + subset(root, "Right", [1], "Blue")),
         ("Unbound", "_Split", None, teal, CARD_SCALE, subset(root, "Right", [1], "Red")),
         ("NoBinding", "_Split", "Blue", [], CARD_SCALE, subset(root, "Right", [1])),
         ("OtherFamily", "_Split", "Blue", [], CARD_SCALE,
          subset(root, "Right", [1], "Red", "other"))],
        [("Sets", "_Split", "Turned", primvar("st", SPLIT_ST) + primvar("uv1", SPLIT_UV1),
          CARD_SCALE, subset(root, "Right", [1], "Palette")),
         ("Emitter", "_Split", "Grey", [], CARD_SCALE, subset(root, "Right", [1], "Glow")),
         ("Covered", "_Split", "Grey", [], CARD_SCALE, subset(root, "Right", [1], "Half")),
         # The first subset keeps the shared face, which leaves Second empty.
         ("Overlap", "_Split", "Grey", [], CARD_SCALE,
          subset(root, "First", [0, 1], "Red") + subset(root, "Second", [1], "Blue")),
         ("OutOfRange", "_Split", "Grey", [], CARD_SCALE, subset(root, "Right", [1, 7], "Red"))],
        [("Sphere", "_Sphere", "Grey", smooth, SPHERE_SCALE, subset(root, "Top", top, "Red")),
         ("Hole", "_Split", "Grey", ["            int[] holeIndices = [0]"], CARD_SCALE,
          subset(root, "Right", [1], "Red")),
         ("Shared", "_Split", "Grey", [], CARD_SCALE,
          subset(root, "Left", [0], "Red") + subset(root, "Right", [1], "Red")),
         ("Colored", "_Split", "Grey", tint, CARD_SCALE, subset(root, "Right", [1], "Tint")),
         ("Mirrored", "_Split", "Grey", [], (-0.7, 0.7, 0.7), subset(root, "Right", [1], "Red"))],
    ]
    lines = header(root, "SetMaterialSubsets", sphere_class() + SPLIT_CLASS)
    lines += looks(root, SUBSET_LOOKS)
    lines += [""] + objects(root, rows, MIDDLE_ROWS)
    lines += ["}", ""]
    return "\n".join(lines)


PRIMVAR_LOOKS = [
    ("Tint", color_reader("tint")),
    ("Display", color_reader("displayColor")),
    ("Absent", color_reader("absent", fallback=(1.5, 0.25, -0.5))),
    ("Unnamed", color_reader("tint", fallback=(0.25, 0.5, 0.75))),
    # Only the base colour reads a set: emission's connection warns.
    ("Glowing", card({"diffuseColor": (0.5, 0.5, 0.5),
                      "emissiveColor": output("Colors", "result")},
                     Colors=("UsdPrimvarReader_float3", {"varname": "tint"}))),
]
# A colour per point of the card: red, yellow, cyan, blue counter-clockwise
# from the bottom left, in eighths so that they parse exactly.
CARD_COLORS = ((1, 0, 0), (1, 1, 0), (0, 1, 1), (0, 0, 1))


def primvars():
    root = "MaterialPrimvars"
    vertex = color_primvar("tint", CARD_COLORS, "vertex")
    indexed = color_primvar("tint", CARD_COLORS, "faceVarying", (3, 2, 1, 0))
    uniform = ((1, 0.5, 0), (0, 0.5, 1))
    teal = [f"            color3f[] primvars:displayColor = [({', '.join(number(c) for c in TEAL)})]"]
    rows = [
        [("Vertex", "_Card", "Tint", vertex, CARD_SCALE, []),
         ("Varying", "_Card", "Tint", color_primvar("tint", CARD_COLORS, "varying"), CARD_SCALE, []),
         ("FaceVarying", "_Card", "Tint", indexed, CARD_SCALE, []),
         ("Uniform", "_Split", "Tint", color_primvar("tint", uniform, "uniform"), CARD_SCALE, []),
         ("Constant", "_Card", "Tint", color_primvar("tint", ((0.25, 0.75, 0.5),)), CARD_SCALE, [])],
        [("ReadDisplay", "_Card", "Display", teal, CARD_SCALE, []),
         ("Absent", "_Card", "Absent", [], CARD_SCALE, []),
         # Out of range: the shader clamps. A float3 set; a point3f is no colour.
         ("Clamped", "_Card", "Unnamed",
          color_primvar("tint", ((1.5, -0.5, 0.5),), "constant", None, "float3") +
          color_primvar("rest", CARD_COLORS, "vertex", None, "point3f"), CARD_SCALE, []),
         ("Glowing", "_Card", "Glowing", vertex, CARD_SCALE, []),
         ("DisplayVertex", "_Card", None, color_primvar("displayColor", CARD_COLORS, "vertex"),
          CARD_SCALE, [])],
        [("DisplayUniform", "_Split", None, color_primvar("displayColor", uniform, "uniform"),
          CARD_SCALE, []),
         ("DisplayIndexed", "_Card", None,
          color_primvar("displayColor", CARD_COLORS, "faceVarying", (3, 2, 1, 0)), CARD_SCALE, []),
         ("OpacityColor", "_Card", None, teal + ["            float[] primvars:displayOpacity = [0.25]"],
          CARD_SCALE, []),
         ("OpacityOnly", "_Card", None, ["            float[] primvars:displayOpacity = [0.5]"],
          CARD_SCALE, []),
         # Only constant coverage is read: it warns and stays opaque.
         ("OpacityVertex", "_Card", None,
          teal + ["            float[] primvars:displayOpacity = [0.25, 0.5, 0.75, 1] (",
                  '                interpolation = "vertex"', "            )"], CARD_SCALE, [])],
    ]
    lines = header(root, "SetMaterialPrimvars", CARD_CLASS + [""] + SPLIT_CLASS)
    lines += looks(root, PRIMVAR_LOOKS)
    lines += [""] + objects(root, rows, MIDDLE_ROWS)
    lines += ["}", ""]
    return "\n".join(lines)


# Every committed file, relative to DIRECTORY: USD text or image bytes.
FIXTURES = {
    "material-basics-v1.usda": basics,
    "material-textures-v1.usda": textures,
    "material-normals-v1.usda": normals,
    "material-emission-v1.usda": emission,
    "material-alpha-v1.usda": alpha,
    "material-mtlx-v1.usda": materialx,
    "material-standard-surface-v1.usda": standard_surface,
    "material-openpbr-v1.usda": open_pbr,
    "material-graphs-v1.usda": graphs,
    "material-gltf-v1.usda": gltf_pbr,
    "material-gltf-extensions-v1.usda": gltf_extensions,
    "material-transmission-v1.usda": transmission,
    "material-transforms-v1.usda": transforms,
    "material-subsets-v1.usda": subsets,
    "material-primvars-v1.usda": primvars,

    **{f"textures/{name}": (lambda image=image: png(*image)) for name, image in IMAGES.items()},
    "textures/glow.hdr": lambda: radiance(*GLOW),
}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=("write", "check"))
    args = parser.parse_args(argv)
    stale = []
    for name, generate in FIXTURES.items():
        path = DIRECTORY / name
        content = generate()
        if args.command == "write":
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(content, str):
                path.write_text(content, encoding="utf-8", newline="\n")
            else:
                path.write_bytes(content)
        elif not path.exists() or (path.read_text(encoding="utf-8")
                                   if isinstance(content, str)
                                   else path.read_bytes()) != content:
            stale.append(name)
    for name in stale:
        print(f"{name} differs from scripts/material_fixtures.py", file=sys.stderr)
    return 1 if stale else 0


if __name__ == "__main__":
    sys.exit(main())
