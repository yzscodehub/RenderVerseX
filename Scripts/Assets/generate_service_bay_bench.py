"""Generate the original B03 maintenance bench, in metres, facing +Z.

The geometry, wood grain and B03 lettering are generated here without external assets.
Run: python -B Scripts/Assets/generate_service_bay_bench.py --output <new-directory>
"""
import argparse
import json
import math
import struct
import zlib
from pathlib import Path

from generate_external_asset_catalog_v4 import asset_content_id, dependency_identity, sha256, sorted_records


AUTHOR = "RenderVerseX contributors"
ATTRIBUTION = "Original procedural service bay bench by RenderVerseX contributors (CC0-1.0)."
LICENSE = (
    "B03 service bay bench\n" + ATTRIBUTION + "\n"
    "All generated geometry, materials, wood grain and lettering are original.\n"
    "To the extent possible under law, the authors waive all copyright and related\n"
    "rights in these generated assets under CC0 1.0 Universal.\n"
    "https://creativecommons.org/publicdomain/zero/1.0/\n"
)


def material(name, color, metal, roughness, emission=None):
    value = {"name": name, "pbrMetallicRoughness": {
        "baseColorFactor": [*color, 1], "metallicFactor": metal, "roughnessFactor": roughness}}
    if emission is not None:
        value["emissiveFactor"] = emission
    return value


MATERIALS = [
    material("Graphite folded steel frame", (.047, .061, .067), .65, .39),
    material("Deep petrol enamel", (.034, .12, .145), .32, .38),
    material("Petrol enamel drawer fronts", (.051, .163, .178), .30, .35),
    material("Black nitrile", (.014, .018, .021), .01, .79),
    material("Brushed aluminium", (.56, .61, .64), .84, .36),
    material("Satin chrome vanadium", (.68, .73, .77), .91, .24),
    material("Safety ochre", (.79, .32, .049), .18, .42),
    material("Ivory enamel markings", (.84, .85, .76), .12, .44),
    material("Oiled beech end and face grain", (1, 1, 1), .0, .46),
    material("Opal task-light diffuser", (.90, .90, .80), .0, .36, [.88, .81, .67]),
    material("Powder-coated backboard", (.12, .155, .159), .41, .54),
    material("Tool roll dark inlay", (.086, .101, .10), .28, .57),
]
FRAME, ENAMEL, DRAWER, RUBBER, ALUMINIUM, CHROME, OCHRE, IVORY, BEECH, OPAL, BOARD, INLAY = range(len(MATERIALS))


def rounded(width, height, radius, x=0, y=0, steps=4):
    hx, hy = width/2, height/2
    r = min(radius, hx * .98, hy * .98)
    points = []
    for cx, cy, start in [(hx-r, hy-r, 0), (-hx+r, hy-r, 90),
                          (-hx+r, -hy+r, 180), (hx-r, -hy+r, 270)]:
        for i in range(steps+1):
            a = math.radians(start + i*90/steps)
            points.append((x+cx+r*math.cos(a), y+cy+r*math.sin(a)))
    return points


def cross2(a, b, c):
    return (b[0]-a[0])*(c[1]-a[1]) - (b[1]-a[1])*(c[0]-a[0])


def triangulate(points):
    """Ear clip a simple CCW polygon, including the recessed open-jaw profiles."""
    remaining = list(range(len(points)))
    triangles = []
    while len(remaining) > 3:
        for i, b in enumerate(remaining):
            a, c = remaining[i-1], remaining[(i+1) % len(remaining)]
            if cross2(points[a], points[b], points[c]) <= 1e-12:
                continue
            if any(min(cross2(points[j], points[k], points[n]) for j, k in
                       [(a,b), (b,c), (c,a)]) >= -1e-12
                   for n in remaining if n not in (a,b,c)):
                continue
            triangles.append((a,b,c))
            remaining.pop(i)
            break
        else:
            raise ValueError("Invalid tool profile: cannot triangulate")
    return triangles + [tuple(remaining)]


class Surface:
    """Batch triangles by material so four drawer stacks need few draw calls."""

    def __init__(self):
        self.positions, self.normals, self.uv, self.indices = [], [], [], []
        self.lookup = {}

    def face(self, *vertices):
        a, b, c = vertices[:3]
        u = [b[i]-a[i] for i in range(3)]
        v = [c[i]-a[i] for i in range(3)]
        nx, ny, nz = u[1]*v[2]-u[2]*v[1], u[2]*v[0]-u[0]*v[2], u[0]*v[1]-u[1]*v[0]
        length = math.sqrt(nx*nx+ny*ny+nz*nz)
        if length < 1e-12:
            raise ValueError("Degenerate face in generated geometry")
        normal = tuple(round(n/length, 7) for n in (nx,ny,nz))
        axis = max(range(3), key=lambda i: abs(normal[i]))
        ids = []
        for position in vertices:
            p = tuple(round(n,7) for n in position)
            # Continuous, metre-scaled wood projection on the top and the narrow edge.
            uv = ((p[2],p[1]) if axis == 0 else (p[0],p[2] if axis == 1 else p[1]))
            uv = (uv[0]*.7, uv[1]*2.4)
            key = (p,normal,uv)
            if key not in self.lookup:
                self.lookup[key] = len(self.positions)
                self.positions.append(p)
                self.normals.append(normal)
                self.uv.append(uv)
            ids.append(self.lookup[key])
        for i in range(1,len(ids)-1):
            self.indices.extend((ids[0],ids[i],ids[i+1]))


def ring_at(points, z):
    return [(x,y,z) for x,y in points]


def rim(surface, a, b):
    for i in range(len(a)):
        j = (i+1) % len(a)
        surface.face(a[i],a[j],b[j],b[i])


def convex_cap(surface, ring, reverse=False):
    if reverse:
        ring = list(reversed(ring))
    center = tuple(sum(p[i] for p in ring)/len(ring) for i in range(3))
    for i in range(len(ring)):
        surface.face(center,ring[i],ring[(i+1)%len(ring)])


def box(surface,x,y,z,w,h,d,r=.008,b=.002):
    """Rounded XY perimeter with chamfered front and back sheet-metal edges."""
    b = min(b,w*.2,h*.2,d*.2)
    outer = rounded(w,h,r,x,y)
    inner = rounded(w-2*b,h-2*b,max(r-b,r*.35),x,y)
    rings = [ring_at(inner,z-d/2),ring_at(outer,z-d/2+b),
             ring_at(outer,z+d/2-b),ring_at(inner,z+d/2)]
    convex_cap(surface,rings[0],True)
    for a,c in zip(rings,rings[1:]):
        rim(surface,a,c)
    convex_cap(surface,rings[-1])


def profile(surface, points, z, depth):
    if sum(a[0]*b[1]-b[0]*a[1] for a,b in zip(points, points[1:]+points[:1])) < 0:
        points = list(reversed(points))
    back, front = ring_at(points,z-depth/2), ring_at(points,z+depth/2)
    rim(surface,back,front)
    for a,b,c in triangulate(points):
        surface.face(front[a],front[b],front[c])
        surface.face(back[c],back[b],back[a])


def eye(surface, x,y,z, radius, aperture, depth, upright=False):
    """Chrome ring with a six-sided socket opening; local viewing axis +Z or +Y."""
    rings = []
    for rad, height, hexagon in [(radius*.91,-depth/2,False),(radius,-depth*.30,False),
                                 (radius,depth*.30,False),(radius*.91,depth/2,False),
                                 (aperture,depth/2,True),(aperture,-depth/2,True)]:
        ring = []
        for i in range(24):
            a = i*math.tau/24
            # Distance to a hexagon side at this angle.
            r = rad/math.cos((a % (math.pi/3))-math.pi/6) if hexagon else rad
            u,v = r*math.cos(a), r*math.sin(a)
            ring.append((x+u,y+height,z-v) if upright else (x+u,y+v,z+height))
        rings.append(ring)
    for a,b in zip(rings,rings[1:]+rings[:1]):
        rim(surface,a,b)


def wrench(s, x, y, scale, tilt):
    # Open jaw with angled tips, tapered forged neck and pierced box end.
    outline = [(-.025,.049),(-.022,.138),(-.032,.376),(-.065,.426),(-.075,.480),
               (-.060,.530),(-.035,.547),(-.033,.494),(-.006,.473),(.029,.484),
               (.041,.541),(.067,.517),(.075,.478),(.063,.431),(.034,.392),
               (.022,.144),(.025,.049)]
    angle = math.radians(tilt)
    def point(u,v):
        return (x+scale*(u*math.cos(angle)-v*math.sin(angle)),
                y+scale*(u*math.sin(angle)+v*math.cos(angle)))
    z = -.142
    profile(s[CHROME],[point(u,v) for u,v in outline],z,.016)
    cx,cy = point(0,.014)
    eye(s[CHROME],cx,cy,z,.052*scale,.026*scale,.018)
    inset = rounded(.018,.18,.006,y=.246)
    profile(s[INLAY],[point(u,v) for u,v in inset],z+.0085,.0015)
    # Short steel hooks appear through the ring bores, without covering the jaws.
    box(s[FRAME],cx,cy+.006,-.18,.018,.021,.108,.006)


def glyphs(surface, text, x,y,z,height):
    patterns = {"B":["11110","10001","10001","11110","10001","10001","11110"],
                "0":["01110","10001","10011","10101","11001","10001","01110"],
                "3":["11110","00001","00001","01110","00001","00001","11110"]}
    cell = height/7
    for letter in text:
        for row, pattern in enumerate(patterns[letter]):
            for col, val in enumerate(pattern):
                if val == "1":
                    a,b = x+col*cell, y+(6-row)*cell
                    surface.face((a,b,z),(a+cell,b,z),(a+cell,b+cell,z),(a,b+cell,z))
        x += 6*cell


def drawers(s, x, width, heights, color):
    bottom = .145
    for i,h in enumerate(heights):
        y = bottom+h/2
        box(s[color],x,y,.240,width-.038,h-.014,.102,.012)
        # Dark recess, brushed continuous lip and contrasting small end cheeks.
        lip_y = bottom+h-.033
        box(s[RUBBER],x,lip_y,.294,width-.085,.044,.015,.007)
        box(s[ALUMINIUM],x,lip_y+.009,.309,width-.13,.017,.043,.004)
        box(s[FRAME],x-width/2+.064,lip_y+.009,.31,.023,.020,.043,.003)
        box(s[FRAME],x+width/2-.064,lip_y+.009,.31,.023,.020,.043,.003)
        # Rectangular stock label in its pocket.
        if h > .14:
            box(s[FRAME],x-width*.29,y-.005,.293,.114,.034,.009,.005)
            box(s[IVORY],x-width*.29,y-.005,.299,.094,.019,.003,.002,.0004)
        bottom += h


def model():
    s = [Surface() for _ in MATERIALS]
    for x in [-1.78,-.55,.55,1.78]:
        for z in [-.218,.175]:
            box(s[RUBBER],x,.025,z,.142,.050,.105,.013)
            box(s[ALUMINIUM],x,.069,z,.066,.048,.06,.009)
    box(s[FRAME],0,.102,-.018,3.83,.079,.54,.015)
    box(s[FRAME],0,.564,-.032,3.89,.88,.565,.024)
    for x,w,rows,color in [(-1.45,.89,[.245,.202,.168,.126,.111],ENAMEL),
                            (-.494,.96,[.293,.239,.165,.155],DRAWER),
                            (.536,1.05,[.272,.218,.183,.179],DRAWER),
                            (1.51,.84,[.247,.207,.158,.124,.116],ENAMEL)]:
        drawers(s,x,w,rows,color)
    for x in [-1.924,-.998,-.005,1.08,1.928]:
        box(s[FRAME],x,.57,.249,.025,.858,.078,.005)
    box(s[RUBBER],0,1.018,-.001,3.94,.041,.65,.013)
    box(s[BEECH],0,1.071,.005,3.96,.091,.66,.022,.006)
    # Wall standards, shadow recesses, horizontally returned slats and end caps.
    for x in [-1.86,-.68,.68,1.86]:
        box(s[FRAME],x,1.775,-.284,.088,1.55,.10,.009)
    box(s[FRAME],0,1.829,-.285,3.78,1.36,.068,.025)
    for i in range(12):
        y = 1.207+i*.106
        box(s[BOARD],0,y,-.235,3.73,.091,.045,.006)
        box(s[FRAME],0,y+.035,-.209,3.705,.011,.014,.002,.001)
    for x in [-1.895,1.895]:
        box(s[ALUMINIUM],x,1.817,-.224,.060,1.378,.083,.012)
    # The six spanners form an ascending-size rack. Orange retaining clips repeat
    # the cabinet lip accents, making the tools readable against the slatboard.
    for i in range(6):
        x = -.57 + i*.335
        scale = .91+i*.082
        wrench(s,x,1.546,scale,-7+i*.7)
        box(s[OCHRE],x+.017,1.701,-.124,.060,.018,.025,.004)
        box(s[IVORY],x,1.417,-.202,.085,.018,.004,.003,.0006)
    # A raised enamel workcell plate. All letter shapes are project-authored.
    box(s[FRAME],-1.318,1.937,-.191,.82,.467,.060,.027)
    box(s[ENAMEL],-1.318,1.937,-.154,.769,.419,.020,.018)
    box(s[OCHRE],-1.644,1.937,-.141,.022,.313,.012,.003)
    glyphs(s[IVORY],"B03",-1.592,1.828,-.142,.19)
    for x in [-1.658,-.978]:
        for y in [1.77,2.10]:
            eye(s[ALUMINIUM],x,y,-.140,.011,.003,.006)
    # Split under-canopy luminaires: metal frame extends around opal diffusers.
    box(s[FRAME],0,2.497,-.178,3.88,.126,.294,.020,.004)
    for x in [-.96,.96]:
        box(s[ALUMINIUM],x,2.442,-.051,1.789,.060,.111,.012)
        box(s[OPAL],x,2.438,-.013,1.714,.037,.050,.009)
    # Bench-top socket rail and recessed tray with a ribbed rubber base.
    box(s[FRAME],.94,1.133,-.062,.908,.029,.145,.016)
    for i in range(8):
        h = .052+i*.006
        eye(s[CHROME],.587+i*.099,1.147+h/2,-.056,.025+i*.0024,.011+i*.00145,h,True)
    box(s[RUBBER],-1.243,1.129,-.005,.615,.023,.356,.012)
    for dx in [-.293,.293]:
        box(s[FRAME],-1.243+dx,1.149,-.005,.027,.041,.35,.007)
    for dz in [-.162,.162]:
        box(s[FRAME],-1.243,1.149,-.005+dz,.566,.041,.024,.006)
    for i in range(13):
        box(s[INLAY],-1.493+i*.041,1.144,-.005,.008,.008,.268,.003,.001)
    return s


def beech_texture():
    # Bands run along the laminated strips. Interrupted pores and curved growth
    # rings break up the broad top face without painting lighting into albedo.
    width, height = 512, 192
    pixels = bytearray()
    for y in range(height):
        pixels.append(0)  # PNG filter type 0
        strip, local_y = divmod(y,24)
        for x in range(width):
            a = math.tau*x/width
            bend = 1.9*math.sin(a+strip*.83) + 1.1*math.sin(a*2-strip*.37)
            rings = (.5+.5*math.sin((local_y+bend)*1.67 + .6*math.sin(a*3)))**7
            pores = max(0, math.sin(14*a+local_y*1.9)*math.sin(19*a-local_y))**5
            value = 7*math.sin(strip*2.06) - 11*rings - 8*pores - (9 if local_y==0 else 0)
            pixels.extend(round(c+k*value) for c,k in [(172,1),(125,.84),(78,.60)])
    def chunk(kind,data):
        return struct.pack(">I",len(data))+kind+data+struct.pack(">I",zlib.crc32(kind+data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR",struct.pack(">IIBBBBB",width,height,8,2,0,0,0)) +
            chunk(b"IDAT",zlib.compress(bytes(pixels),9)) + chunk(b"IEND",b""))


def make_gltf():
    surfaces = model()
    materials = [dict(v, pbrMetallicRoughness=dict(v["pbrMetallicRoughness"])) for v in MATERIALS]
    materials[BEECH]["pbrMetallicRoughness"]["baseColorTexture"] = {"index":0}
    primitives = []
    gltf = {"asset":{"version":"2.0","generator":"RenderVerseX B03 service bay bench v1","copyright":ATTRIBUTION},
            "scene":0,"scenes":[{"name":"Service Bay B03","nodes":[0]}],
            "nodes":[{"name":"B03 technician workstation","mesh":0}],
            "meshes":[{"name":"B03 cabinet, tool wall and task lights","primitives":primitives}],
            "materials":materials,"bufferViews":[],"accessors":[],
            "samplers":[{"magFilter":9729,"minFilter":9987,"wrapS":10497,"wrapT":10497}],
            "textures":[{"name":"Laminated beech","source":0,"sampler":0}]}
    binary = bytearray()
    def view(data,target=None):
        binary.extend(b"\0"*((-len(binary))%4))
        item = {"buffer":0,"byteOffset":len(binary),"byteLength":len(data)}
        if target:
            item["target"] = target
        binary.extend(data)
        gltf["bufferViews"].append(item)
        return len(gltf["bufferViews"])-1
    def array(rows, kind, component, bounds=False):
        index = component == 5125
        packer = struct.Struct("<I" if index else "<"+"f"*len(rows[0]))
        data = b"".join(packer.pack(i) for i in rows) if index else b"".join(packer.pack(*v) for v in rows)
        item = {"bufferView":view(data,34963 if index else 34962),"componentType":component,
                "count":len(rows),"type":kind}
        if bounds:
            # glTF min/max describe the float32 payload, including its rounding.
            values = list(packer.iter_unpack(data))
            item["min"] = [min(a) for a in zip(*values)]
            item["max"] = [max(a) for a in zip(*values)]
        gltf["accessors"].append(item)
        return len(gltf["accessors"])-1
    for i, surface in enumerate(surfaces):
        if not surface.indices:
            raise ValueError("Unused material: "+materials[i]["name"])
        primitives.append({"mode":4,"material":i,"indices":array(surface.indices,"SCALAR",5125),
                           "attributes":{"POSITION":array(surface.positions,"VEC3",5126,True),
                                         "NORMAL":array(surface.normals,"VEC3",5126),
                                         "TEXCOORD_0":array(surface.uv,"VEC2",5126)}})
    gltf["images"] = [{"name":"Oiled beech laminate","bufferView":view(beech_texture()),"mimeType":"image/png"}]
    gltf["buffers"] = [{"uri":"scene.bin","byteLength":len(binary)}]
    return gltf,bytes(binary)


def write_json(path, value):
    path.write_bytes((json.dumps(value,indent=2,allow_nan=False)+"\n").encode("utf-8"))


def generate(output):
    if output.exists() and (not output.is_dir() or any(output.iterdir())):
        raise ValueError("Output must be absent or an empty directory: "+str(output))
    gltf, binary = make_gltf()
    output.mkdir(parents=True,exist_ok=True)
    write_json(output/"scene.gltf",gltf)
    (output/"scene.bin").write_bytes(binary)
    (output/"LICENSE.txt").write_bytes(LICENSE.encode("utf-8"))
    records = sorted_records([{"path":name,"purpose":purpose,"byteCount":(output/name).stat().st_size,
                               "sha256":sha256(output/name)}
                              for name,purpose in [("scene.gltf","runtime-root"),("scene.bin","runtime-dependency"),
                                                   ("LICENSE.txt","license")]])
    asset = {"id":"service-bay-bench-source","kind":"model","path":"scene.gltf","usagePolicy":"optional-nightly",
             "qualificationEligible":False,"redistributable":True,
             "license":{"spdxId":"CC0-1.0","file":"LICENSE.txt","coverage":"complete-declared-package"},
             "source":{"name":"B03 technician workstation","uri":"urn:rvx:service-bay-bench:v1",
                       "author":AUTHOR,"version":"1"},
             "attribution":ATTRIBUTION,"modificationNotice":"Original geometry, embedded wood grain and B03 lettering generated by Scripts/Assets/generate_service_bay_bench.py.",
             "files":records,"assetContentId":asset_content_id(records),"contentIdentity":dependency_identity(records)}
    write_json(output/"catalog.json",{"schemaId":"RVX.SampleAssetCatalog","schemaVersion":4,"assets":[asset]})
    print(f"B03 bench: {output}; source closure SHA256 {asset['contentIdentity']['digest']}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=Path,required=True)
    try:
        generate(parser.parse_args().output)
    except (ValueError,OSError) as error:
        parser.exit(1,str(error)+"\n")
