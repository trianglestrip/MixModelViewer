"""Generate a textured ASCII FBX (cube + material + texture) for testing.

The converter's texture path (WIC decode -> FVM texture table) needs a source
asset that actually references an image. No shipped asset carries one, so this
tool writes a minimal scene:

  - one cube Geometry,
  - one Phong Material with a DiffuseColor property,
  - one Texture connected to the material's DiffuseColor,
  - one Video holding the image, either embedded as base64 `Content` or as an
    external PNG file next to the FBX.

The PNG is written by the same script (pure Python, zlib) so the test has no
binary dependency.
"""

import argparse
import base64
import struct
import zlib
from pathlib import Path


def write_png(path, width, height, pixels):
    """Write an RGBA8 PNG. pixels: bytes of width*height*4 (top-left origin)."""
    raw = b"".join(b"\x00" + pixels[y * width * 4:(y + 1) * width * 4]
                   for y in range(height))

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff))

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    blob = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
            chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
    Path(path).write_bytes(blob)
    return blob


def fmt_array(values, per_line=12):
    lines = []
    for i in range(0, len(values), per_line):
        lines.append(",".join(f"{v:.6g}" for v in values[i:i + per_line]))
    return ",\n".join(lines)


CUBE_VERTS = [
    -1, -1, -1, 1, -1, -1, 1, 1, -1, -1, 1, -1,
    -1, -1, 1, 1, -1, 1, 1, 1, 1, -1, 1, 1,
]
CUBE_FACES = [
    0, 3, 2, -2,
    4, 5, 6, -8,
    0, 1, 5, -5,
    3, 7, 6, -3,
    0, 4, 7, -4,
    1, 2, 6, -6,
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", help="output .fbx path")
    parser.add_argument("--embed", action="store_true",
                        help="embed the PNG in the FBX (base64 Content) "
                             "instead of referencing an external file")
    parser.add_argument("--size", type=int, default=8, help="texture size (px)")
    parser.add_argument("--uv-set", type=int, default=0,
                        help="UV set the texture samples (0 or 1)")
    parser.add_argument("--normal", action="store_true",
                        help="add a constant-tilt normal map to the material")
    parser.add_argument("--alpha", type=float, default=1.0,
                        help="material alpha (<1 writes a TransparentColor)")
    args = parser.parse_args()

    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    png_path = output.with_suffix(".png")

    # 2x2 checker of red/green/blue/yellow, upscaled to --size.
    size = max(2, args.size)
    # --alpha < 1 makes the texture translucent, which the viewer's upload
    # classifies as a transparent geometry (RGBA8 texel alpha scan).
    ta = max(0, min(255, int(round(args.alpha * 255))))
    colors = [(255, 0, 0, ta), (0, 255, 0, ta), (0, 0, 255, ta), (255, 255, 0, ta)]
    pixels = bytearray(size * size * 4)
    for y in range(size):
        for x in range(size):
            c = colors[(2 if y >= size // 2 else 0) + (1 if x >= size // 2 else 0)]
            i = (y * size + x) * 4
            pixels[i:i + 4] = bytes(c)
    png = write_png(png_path, size, size, bytes(pixels))
    png_name = png_path.name

    parts = []
    parts.append("; FBX 7.3.0 project file\n")
    parts.append("FBXHeaderExtension:  {\n")
    parts.append("\tFBXHeaderVersion: 1003\n\tFBXVersion: 7300\n")
    parts.append('\tCreator: "fvmViewer textured test generator 1.0"\n}\n')
    parts.append("GlobalSettings:  {\n\tVersion: 1000\n")
    parts.append('\tProperties70:  {\n\t\tP: "UpAxis", "int", "Integer", "",1\n\t}\n}\n')
    parts.append("Definitions:  {\n\tCount: 5\n")
    parts.append('\tObjectType: "Geometry" {\n\t\tCount: 1\n\t}\n')
    parts.append('\tObjectType: "Model" {\n\t\tCount: 1\n\t}\n')
    parts.append('\tObjectType: "Material" {\n\t\tCount: 1\n\t}\n')
    want_normal = args.normal
    parts.append('\tObjectType: "Texture" {\n\t\tCount: %d\n\t}\n' % (2 if want_normal else 1))
    parts.append('\tObjectType: "Video" {\n\t\tCount: %d\n\t}\n}\n' % (2 if want_normal else 1))
    parts.append("Objects:  {\n")

    # Ids: Geometry 1, Model 2, Material 3, Texture 4, Video 5.
    parts.append('\tGeometry: 1, "Geometry::TexturedCube", "Mesh" {\n')
    parts.append("\t\tVertices: *24 {\n\t\t\ta: %s\n\t\t}\n" % fmt_array(CUBE_VERTS))
    parts.append("\t\tPolygonVertexIndex: *24 {\n\t\t\ta: %s\n\t\t}\n" % fmt_array(CUBE_FACES))
    parts.append("\t\tLayerElementUV: 0 {\n")
    parts.append("\t\t\tVersion: 101\n\t\t\tName: \"UVChannel_1\"\n")
    parts.append("\t\t\tMappingInformationType: \"ByPolygonVertex\"\n")
    parts.append("\t\t\tReferenceInformationType: \"IndexToDirect\"\n")
    uvs = []
    for _ in range(6):
        uvs.extend([0.0, 0.0, 1.0, 0.0, 1.0, 1.0, 0.0, 1.0])
    uv_index = list(range(len(uvs) // 2))
    parts.append("\t\t\tUV: *%d {\n\t\t\t\ta: %s\n\t\t\t}\n" % (len(uvs), fmt_array(uvs)))
    parts.append("\t\t\tUVIndex: *%d {\n\t\t\t\ta: %s\n\t\t\t}\n" % (len(uv_index), fmt_array(uv_index)))
    parts.append("\t\t}\n")
    # UV set 1 mirrors the coordinates so a texture that samples UV1 is
    # visibly different from one sampling UV0 (the converter must honour
    # ufbx_texture.uv_set).
    uvs2 = []
    for i in range(0, len(uvs), 2):
        uvs2.extend([1.0 - uvs[i], 1.0 - uvs[i + 1]])
    parts.append("\t\tLayerElementUV: 1 {\n")
    parts.append("\t\t\tVersion: 101\n\t\t\tName: \"UVChannel_2\"\n")
    parts.append("\t\t\tMappingInformationType: \"ByPolygonVertex\"\n")
    parts.append("\t\t\tReferenceInformationType: \"IndexToDirect\"\n")
    parts.append("\t\t\tUV: *%d {\n\t\t\t\ta: %s\n\t\t\t}\n" % (len(uvs2), fmt_array(uvs2)))
    parts.append("\t\t\tUVIndex: *%d {\n\t\t\t\ta: %s\n\t\t\t}\n" % (len(uv_index), fmt_array(uv_index)))
    parts.append("\t\t}\n")
    parts.append("\t\tLayerElementMaterial: 0 {\n")
    parts.append("\t\t\tVersion: 101\n")
    parts.append("\t\t\tMappingInformationType: \"AllSame\"\n")
    parts.append("\t\t\tReferenceInformationType: \"IndexToDirect\"\n")
    parts.append("\t\t\tMaterials: *1 {\n\t\t\t\ta: 0\n\t\t\t}\n")
    parts.append("\t\t}\n")
    parts.append("\t\tLayer: 0 {\n\t\t\tVersion: 100\n")
    parts.append("\t\t\tLayerElement:  {\n\t\t\t\tType: \"LayerElementUV\"\n")
    parts.append("\t\t\t\tTypedIndex: 0\n\t\t\t}\n")
    parts.append("\t\t\tLayerElement:  {\n\t\t\t\tType: \"LayerElementMaterial\"\n")
    parts.append("\t\t\t\tTypedIndex: 0\n\t\t\t}\n\t\t}\n")
    parts.append("\t}\n")

    parts.append('\tModel: 2, "Model::TexturedCube", "Mesh" {\n')
    parts.append("\t\tVersion: 232\n")
    parts.append('\t\tProperties70:  {\n\t\t\tP: "Lcl Translation", "Lcl Translation", "", "A",0,0,0\n\t\t}\n\t}\n')

    parts.append('\tMaterial: 3, "Material::CheckerMat", "" {\n')
    parts.append("\t\tVersion: 102\n")
    parts.append('\t\tShadingModel: "phong"\n')
    parts.append("\t\tProperties70:  {\n")
    parts.append('\t\t\tP: "DiffuseColor", "Color", "", "A",1,1,1\n')
    if args.alpha < 1.0:
        # Legacy transparency factor: sampleMaterial reads
        # fbx.transparency_factor into the instance alpha.
        tr = 1.0 - args.alpha
        parts.append(f'\t\t\tP: "TransparencyFactor", "Number", "", {tr:.6g}\n')
    parts.append(f'\t\t\tP: "Opacity", "double", "Number", "", {args.alpha:.6g}\n')
    if args.alpha < 1.0:
        # Legacy transparency: ufbx folds TransparentColor into opacity,
        # which the converter samples into the instance alpha (transparent pass).
        tr = 1.0 - args.alpha
        parts.append(f'\t\t\tP: "TransparentColor", "Color", "", "A",'
                     f'{tr:.6g},{tr:.6g},{tr:.6g}\n')
    parts.append("\t\t}\n\t}\n")

    parts.append('\tTexture: 4, "Texture::Checker", "" {\n')
    if args.uv_set > 0:
        parts.append("\t\tProperties70:  {\n")
        parts.append(f'\t\t\tP: "UVSet", "KString", "", "", "UVChannel_{args.uv_set + 1}"\n')
        parts.append("\t\t}\n")
    parts.append("\t\tType: \"TextureVideoClip\"\n\t\tVersion: 202\n")
    parts.append('\t\tTextureName: "Texture::Checker"\n')
    parts.append('\t\tMedia: "Video::Checker"\n')
    parts.append('\t\tFileName: "%s"\n' % png_name)
    parts.append('\t\tRelativeFilename: "%s"\n' % png_name)
    parts.append("\t}\n")

    if want_normal:
        # Constant-tilt tangent-space normal map: a flat surface lit by it is
        # clearly different from the geometric normal, which makes the A/B
        # unambiguous.
        nsz = max(2, args.size)
        npx = bytearray()
        for _ in range(nsz * nsz):
            npx.extend((196, 128, 255, 255))  # normalized (0.54, 0, 0.84)
        write_png(output.with_name("normal.png"), nsz, nsz, bytes(npx))
        parts.append('\tTexture: 6, "Texture::Normal", "" {\n')
        parts.append("\t\tType: \"TextureVideoClip\"\n\t\tVersion: 202\n")
        parts.append('\t\tTextureName: "Texture::Normal"\n')
        parts.append('\t\tMedia: "Video::Normal"\n')
        parts.append('\t\tFileName: "normal.png"\n')
        parts.append('\t\tRelativeFilename: "normal.png"\n')
        parts.append("\t}\n")
        parts.append('\tVideo: 7, "Video::Normal", "Clip" {\n')
        parts.append("\t\tType: \"Clip\"\n")
        parts.append('\t\tRelativeFilename: "normal.png"\n')
        parts.append("\t}\n")

    parts.append('\tVideo: 5, "Video::Checker", "Clip" {\n')
    parts.append("\t\tType: \"Clip\"\n")
    parts.append('\t\tRelativeFilename: "%s"\n' % png_name)
    if args.embed:
        encoded = base64.b64encode(png).decode("ascii")
        # ASCII FBX writes binary payloads as a comma-prefixed base64 string;
        # ufbx accepts it quoted (`Content: , "..."`), matching real exporters.
        parts.append('\t\tContent: , "%s"\n' % encoded)
    parts.append("\t}\n")
    parts.append("}\n")

    parts.append("Connections:  {\n")
    parts.append('\tC: "OO",2,0\n')            # Model -> root
    parts.append('\tC: "OO",1,2\n')            # Geometry -> Model
    parts.append('\tC: "OO",3,2\n')            # Material -> Model
    parts.append('\tC: "OO",5,4\n')            # Video -> Texture
    parts.append('\tC: "OP",4,3, "DiffuseColor"\n')  # Texture -> Material map
    if want_normal:
        parts.append('\tC: "OO",7,6\n')                 # Video -> Texture
        parts.append('\tC: "OP",6,3, "NormalMap"\n')    # Texture -> Material normal
    parts.append("}\n")

    output.write_text("".join(parts), encoding="ascii")
    print("Generated %s%s (%d bytes), texture %s (%d bytes)"
          % (output, " [embedded]" if args.embed else " [external]",
             output.stat().st_size, png_path.name, len(png)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
