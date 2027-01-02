"""Generate the original Northline roadside service station in metres.

The station architecture, markings, materials and signs are authored here.
"""
from __future__ import annotations

import argparse
import math
import random
import struct
import zlib
from collections import defaultdict
from pathlib import Path

from generate_external_asset_catalog_v4 import asset_content_id, dependency_identity, sha256, sorted_records
from generate_service_bay_bench import Surface, box as bevel_box, material, write_json


AUTHOR = "RenderVerseX contributors"
NAME = "Bluehour roadside station"
ATTRIBUTION = "Original procedural roadside station by RenderVerseX contributors (CC0-1.0)."
LICENSE = (
    f"{NAME}\n{ATTRIBUTION}\n"
    "The generated architecture, surface patterns, road markings and signage are original.\n"
    "To the extent possible under law, the authors waive copyright and related rights\n"
    "in these generated assets under CC0 1.0 Universal.\n"
    "https://creativecommons.org/publicdomain/zero/1.0/\n"
)
# Physical widths and floor heights are shared with the sample's route.
FRONT_DOOR = (5.30, 6.70)
SIDE_DOOR = (-0.68, 0.72)
MATERIALS = {
    "asphalt": material("Asphalt / exposed aggregate", (.79, .81, .83), 0, .92),
    "damp": material("Asphalt / wet apron", (.62, .65, .68), 0, .56),
    "water": material("Shallow still puddle", (.038, .049, .057), 0, .08),
    "slab": material("Brushed concrete and kerbs", (.19, .22, .22), 0, .88),
    "floor": material("Warm grey sealed concrete", (.137, .141, .135), 0, .79),
    "plaster": material("Warm mineral wall", (.72, .73, .71), 0, .91),
    "plinth": material("Sealed low wall", (.09, .134, .139), .02, .63),
    "bay_panels": material("Warm ivory enamel workshop panels", (.58, .55, .46), 0, .74),
    "bay_dado": material("Petrol-blue workshop cladding", (.036, .110, .122), .09, .62),
    "bay_seams": material("Dark concrete deck joints", (.054, .064, .065), 0, .86),
    "bay_coating": material("Satin inspection deck", (.17, .188, .192), .04, .54),
    "bay_key_panel": material("Warm opal inspection diffuser", (.83, .73, .59), 0, .43, [.58, .46, .32]),
    "bay_rim_panel": material("Cool opal inspection diffuser", (.61, .72, .81), 0, .43, [.35, .47, .58]),
    "teal": material("Petrol blue baked enamel", (.034, .118, .137), .31, .34),
    "steel": material("Galvanized standing seam", (.32, .36, .37), .67, .49),
    "black": material("Graphite window and roof trim", (.024, .033, .037), .44, .47),
    "bolts": material("Brushed aluminum fasteners", (.44, .49, .50), .79, .31),
    "ivory": material("Ivory wayfinding enamel", (.66, .63, .49), 0, .73),
    "ochre": material("Warm traffic markings", (.79, .35, .077), 0, .66),
    "opal": material("Warm opal fascia and practical lights", (.86, .77, .55), 0, .33, [.63, .50, .34]),
    "red": material("Insulated power handle", (.49, .045, .023), 0, .47),
    "glass": material("Clear laminated reception glass", (.50, .66, .70), 0, .26),
    "grass": material("Rain-dark grass on road embankments", (.046, .067, .042), 0, .96),
    "earth": material("Basalt and wet soil", (.047, .051, .040), 0, .94),
    "gravel": material("Gravel shoulder", (.076, .086, .078), 0, .91),
}
MATERIALS["glass"]["pbrMetallicRoughness"]["baseColorFactor"][3] = .16
MATERIALS["glass"].update(alphaMode="BLEND", doubleSided=True)


class Part:
    def __init__(self):
        self.surfaces = defaultdict(Surface)

    def face(self, finish, *vertices):
        self.surfaces[finish].face(*vertices)

    def box(self, finish, x, y, z, width, height, depth):
        x0, x1 = x-width/2, x+width/2
        y0, y1 = y-height/2, y+height/2
        z0, z1 = z-depth/2, z+depth/2
        a, b, c, d = (x0,y0,z0), (x1,y0,z0), (x1,y1,z0), (x0,y1,z0)
        e, f, g, h = (x0,y0,z1), (x1,y0,z1), (x1,y1,z1), (x0,y1,z1)
        for vertices in [(d,c,b,a),(e,f,g,h),(a,b,f,e),(h,g,c,d),(b,c,g,f),(a,e,h,d)]:
            self.face(finish, *vertices)

    def bevel(self, finish, x, y, z, width, height, depth, radius=.02):
        bevel_box(self.surfaces[finish], x, y, z, width, height, depth, radius, radius*.2)

    def ground(self, finish, x0, x1, z0, z1, y=0):
        self.face(finish, (x0,y,z1), (x1,y,z1), (x1,y,z0), (x0,y,z0))

    def cylinder(self, finish, x, z, bottom, top, radius, steps=16):
        def ring(y):
            return [(x+radius*math.cos(a*math.tau/steps),y,z+radius*math.sin(a*math.tau/steps))
                    for a in range(steps)]
        lower, upper = ring(bottom), ring(top)
        for i in range(steps):
            j = (i+1) % steps
            self.face(finish, lower[i], upper[i], upper[j], lower[j])
            self.face(finish, (x,top,z), upper[j], upper[i])
            self.face(finish, (x,bottom,z), lower[i], lower[j])


# Square-jointed channel lettering formed from the same square modules as the glazing.
GLYPHS = {
    "N": ("10001","11001","11001","10101","10011","10011","10001"),
    "O": ("01110","10001","10001","10001","10001","10001","01110"),
    "R": ("11110","10001","10001","11110","10100","10010","10001"),
    "T": ("11111","00100","00100","00100","00100","00100","00100"),
    "H": ("10001","10001","10001","11111","10001","10001","10001"),
    "L": ("10000","10000","10000","10000","10000","10000","11111"),
    "I": ("111","010","010","010","010","010","111"),
    "E": ("11111","10000","10000","11110","10000","10000","11111"),
    "F": ("11111","10000","10000","11110","10000","10000","10000"),
    "S": ("01111","10000","10000","01110","00001","00001","11110"),
    "V": ("10001","10001","10001","10001","01010","01010","00100"),
    "C": ("01111","10000","10000","10000","10000","10000","01111"),
    "B": ("11110","10001","10001","11110","10001","10001","11110"),
    "A": ("01110","10001","10001","11111","10001","10001","10001"),
    "Y": ("10001","10001","01010","00100","00100","00100","00100"),
    "0": ("01110","10001","10011","10101","11001","10001","01110"),
    "3": ("11110","00001","00001","01110","00001","00001","11110"),
    "P": ("11110","10001","10001","11110","10000","10000","10000"),
    "W": ("10001","10001","10001","10101","10101","10101","01010"),
    " ": ("000",)*7,
}


def sign(part, text, finish, x, y, z, cell):
    columns = sum(len(GLYPHS[letter][0])+1 for letter in text)-1
    cursor = x-columns*cell/2
    for letter in text:
        glyph = GLYPHS[letter]
        for row, pixels in enumerate(glyph):
            for column, pixel in enumerate(pixels):
                if pixel == "1":
                    left, lower = cursor+column*cell, y+(6-row)*cell
                    part.face(finish, (left,lower,z), (left+cell,lower,z),
                              (left+cell,lower+cell,z), (left,lower+cell,z))
        cursor += (len(glyph[0])+1)*cell


def puddle(part, x, z, width, depth, turns):
    # A single polygon fans outward from the center. The damp halo is a
    # separate surface with the same center but a deliberately uneven rim.
    for finish, scale, y in [("damp", 1.30, .003), ("water", 1.0, .005)]:
        ring = []
        for n in range(36):
            angle = n*math.tau/36
            radius = 1+.11*math.sin(angle*3+turns)+.072*math.cos(angle*7-turns)
            ring.append((x+width*scale*radius*math.cos(angle)/2,
                         y, z+depth*scale*radius*math.sin(angle)/2))
        for i, point in enumerate(ring):
            part.face(finish, (x,y,z), ring[(i+1) % len(ring)], point)


def landscape():
    part = Part()

    def ramp(value):
        t = max(0, min(value, 1))
        return t*t*(3-2*t)

    def height(x, z):
        rear = ramp((-z-12)/125)
        flank = ramp((abs(x)-19)/95) * ramp((6-z)/38)
        # Broad terraces and smaller rolling banks sit outside the flattened
        # building pad. The road remains level along the full frontage.
        ridges = 10 + 4*math.sin(x*.028 + z*.027) + 2*math.cos(x*.047 - z*.031)
        return -.09 + rear*rear*ridges + flank*flank*(4+2*math.cos(x*.035+z*.061))

    # More samples around the forecourt keep low shoulders aligned with the
    # flat paving. The larger far patches continue to the skyline.
    xs = [-240,-204,-176,-150,-126,-104,-85,-68,-53,-40,-30,-22,-16,-10,
          -4,4,10,16,22,30,40,53,68,85,104,126,150,176,204,240]
    zs = [-240,-208,-180,-155,-133,-113,-96,-80,-66,-53,-42,-33,-24,-17,
          -12,-6,1,8,15,20,26,34,46,62,85,128]
    for z0,z1 in zip(zs,zs[1:]):
        for x0,x1 in zip(xs,xs[1:]):
            swamp = math.sin((x0+x1)*.078 + (z0+z1)*.046)
            finish = "earth" if swamp < -.73 else "grass"
            a,b,c,d = [(x,height(x,z),z) for x,z in [(x0,z1),(x1,z1),(x1,z0),(x0,z0)]]
            part.face(finish,a,b,c)
            part.face(finish,a,c,d)
    # Road cuts across the view without the scene platform ending on either
    # side of the station. The wider gravel edges align with the drain apron.
    part.ground("asphalt",-220,220,14,24,-.014)
    part.ground("gravel",-220,220,13.05,14,-.025)
    part.ground("gravel",-220,220,24,25.45,-.025)
    for x in range(-208,215,4):
        if -16 <= x < 20:
            continue
        part.ground("ochre",x,x+2.35,17.02,17.11,-.009)
    for x0,x1,z0,z1 in [(-11,-5, -5,3),(8,12, -4,4),(-7,10, -8,-5)]:
        part.ground("gravel",x0,x1,z0,z1,-.016)
    # Low rails at the verge terminate before the forecourt. Breaks preserve
    # sightlines from the right and leave access to all marked routes.
    for x0,x1 in [(-43,-10.7),(13.5,48.1)]:
        span = x1-x0
        for y in (.63,.72):
            part.box("steel",(x0+x1)/2,y,13.39,span,.080,.116)
        for i in range(math.ceil(span/2.3)+1):
            x = min(x0+i*2.3,x1)
            part.box("black",x,.29,13.44,.09,.80,.09)
            part.box("ivory",x,.706,13.321,.039,.029,.009)
    return part


def forecourt():
    part = Part()
    part.ground("asphalt", -16, 20, 3.0, 24)
    # The finishing strip across the apron joins the service floor smoothly.
    part.ground("damp", -5.03, 8.00, 3.02, 7.0, .002)
    for x, z, w, d, t in [(1.4,8.4,5.7,1.75,.5),(-4.0,10.4,3.1,.97,1.2),
                          (8.6,8.75,2.1,.9,2),(-1.8,15,3.2,1.3,3)]:
        puddle(part,x,z,w,d,t)
    # Two faded apron lines, checkered pedestrian crossing and highway dashes.
    part.ground("ivory", -5.7, -5.63, 8.0, 13.2, .010)
    part.ground("ivory", 3.9, 3.97, 8.0, 12.9, .010)
    for i in range(6):
        x = 4.58+i*.54
        part.ground("ivory", x, x+.29, 7.77, 9.34, .011)
    for x in range(-14, 14, 4):
        part.ground("ochre", x, x+2.35, 17.02, 17.11, .009)
    # Raised side pavement keeps the walking route at x≈6 clear and level.
    for x0,x1 in [(-15,-7.25),(9.05,14)]:
        part.box("slab", (x0+x1)/2,.042,10.56,x1-x0,.084,6.85)
        for i in range(7):
            z = 7.18+i*.98
            edge = x1 if x0<0 else x0
            part.box("slab", edge,.067,z,.18,.134,.974)
        for i in range(1,6):
            z=7.13+i*1.14
            part.ground("plinth",x0+.1,x1-.1,z,z+.009,.086)
    # Grated linear drain crosses the garage side, away from the pedestrian route.
    part.box("black", -.58,.006,7.08,6.66,.022,.33)
    for i in range(40):
        part.box("steel", -3.79+i*.165,.023,7.08,.056,.016,.31)
    for z in (6.914,7.247):
        part.box("steel", -.58,.018,z,6.66,.027,.023)
    # Small maintenance bollards, spill bucket plinth and verge on the outer edges.
    for x,z in [(-6.02,6.84),(8.12,6.88),(8.12,3.18)]:
        part.cylinder("plinth",x,z,0,.13,.22)
        part.cylinder("ochre",x,z,.13,1.02,.088)
        for y in (.39,.77):
            part.cylinder("black",x,z,y,y+.115,.092)
        part.cylinder("bolts",x,z,1.02,1.045,.082)
    return part



def workshop():
    part = Part()
    part.box("plaster", -.5,2,-5,9,4,.18)
    part.box("plaster", -5,2,-1, .18,4,8)
    part.box("plaster", 4,2,-4,.18,4,2)
    # Keep the partition and switch area clear. The painted dado and upper
    # panels wrap the two solid walls behind the car.
    part.box("bay_dado", -.48,.59,-4.892,8.81,1.16,.048)
    part.box("bay_dado", -4.891,.59,-.95,.050,1.16,7.82)
    for x in (-4.10,-2.65,-1.20,.25,1.70,3.15):
        part.box("bay_panels", x,2.07,-4.895,1.416,1.77,.041)
    for z in (-4.02,-2.40,-.78,.84):
        part.box("bay_panels", -4.895,2.07,z,.041,1.77,1.585)
    part.box("bay_panels", -4.895,2.07,2.46,.041,1.77,.907)
    part.box("steel", -.49,1.177,-4.863,8.78,.026,.027)
    part.box("steel", -4.862,1.177,-.95,.030,.026,7.77)

    # A satin coating defines the stand without raising the floor. Short,
    # inset marks keep bright lines away from the bodywork and eye level.
    part.ground("floor", -5, -2.16, -5, 3)
    part.ground("floor", 2.16, 4, -5, 3)
    part.ground("floor", -2.16, 2.16, -5, -2.94)
    part.ground("floor", -2.16, 2.16, 2.65, 3)
    part.ground("bay_coating", -2.16, 2.16, -2.94, 2.65)
    for x0, x1, mark0, mark1 in [
        (-2.16,-2.11,-2.16,-1.78),
        (2.11,2.16,1.78,2.16),
    ]:
        part.ground("bay_seams", x0, x1, -2.94, 2.65, .003)
        for z0, z1 in [(-2.90,-2.83),(2.53,2.60)]:
            part.ground("ochre", mark0, mark1, z0, z1, .006)
    for z in (-3.25,2.79):
        part.ground("bay_seams", -4.85, 3.80, z, z+.018, .002)

    # Suspended housings leave the light origins below the diffuser, aligned
    # with the warm key and cool rim fixtures set by the sample.
    for x, z, diffuser in [(-1.90,1.70,"bay_key_panel"),(1.85,-1.62,"bay_rim_panel")]:
        for dz in (-.77,.77):
            part.box("steel", x,3.815,z+dz,.06,.178,.075)
        part.box("black", x,3.703,z,.85,.105,2.12)
        for dx in (-.186,.186):
            part.box(diffuser, x+dx,3.643,z,.325,.024,1.96)
    # A short, high cable tray gives the side wall a readable silhouette.
    part.box("black", -4.755,3.20,-1.25,.19,.080,6.97)
    part.box("steel", -4.649,3.211,-1.25,.042,.073,6.922)
    for z in (-3.40,-1.25,.90):
        part.box("steel", -4.785,3.154,z,.22,.045,.102)
    # Tall clearance over the open north garage door. Parked roll-up slats and
    # guide rails provide the silhouette without blocking the route.
    for x in (-4.86,3.74):
        part.box("black",x,1.87,2.97,.155,3.74,.26)
        part.box("steel",x,1.86,3.12,.043,3.68,.042)
    part.box("black",-.56,3.79,2.99,8.73,.36,.31)
    for i in range(4):
        part.box("steel",-.56,3.626+i*.088,3.154,8.57,.071,.026)
    # Low glazed cabinet against the left wall and mounted vent grilles.
    part.box("black",-4.52,.49,-2.76,.79,.98,2.05)
    part.box("teal",-4.09,.55,-2.76,.08,.82,1.96)
    part.box("steel",-4.48,1.014,-2.76,.91,.068,2.12)
    for z in (-3.41,-2.76,-2.11):
        part.box("bolts",-4.03,.755,z,.046,.037,.32)
    part.bevel("black",-3.54,2.78,-4.88,1.22,.46,.07)
    for i in range(6):
        part.box("steel",-3.54,2.60+i*.063,-4.837,1.10,.025,.029)
    return part


def canopy():
    part = Part()
    # Two connected roof volumes leave room for the service area above the
    # display windows while both doorways keep the same clear floor plane.
    part.box("black",-0.50,4.04,-.95,9.18,.28,8.17)
    part.box("teal",1.6,4.10,5.03,13.90,.41,4.39)
    part.box("black",1.6,3.887,5.06,13.99,.061,4.4)
    part.box("steel",1.6,4.327,5.03,13.97,.071,4.47)
    part.box("ivory",1.6,4.247,7.244,13.95,.028,.019)
    part.box("opal",1.6,3.975,7.246,13.66,.038,.020)
    for x in (-4.7,-3.05,-1.4,.25,1.9,3.55,5.2,6.85,8.3):
        part.box("black",x,3.844,5.02,.099,.060,4.22)
    for x in (-4.9,3.64,8.32):
        part.box("slab",x,.143,6.83,.56,.286,.52)
        part.box("steel",x,1.979,6.83,.174,3.52,.174)
        part.box("black",x,.318,6.83,.256,.087,.246)
        part.box("black",x,3.74,6.83,.46,.23,.31)
        for dx in (-.094,.094):
            for dz in (-.096,.096):
                part.cylinder("bolts",x+dx,6.83+dz,.365,.402,.022,6)
        # Vertical gathers and pipe straps at the canopy legs.
        part.cylinder("black",x+.104,6.61,.32,4.01,.043,12)
        for y in (.6,1.63,2.64,3.54):
            part.cylinder("bolts",x+.104,6.61,y,y+.027,.048,12)
    for x in (-2.75,.31,6.07):
        part.bevel("black",x,3.849,5.14,1.96,.100,.19)
        part.box("opal",x,3.784,5.14,1.85,.031,.104)
    # Architectural identity split across the fascia and a smaller bay marker.
    part.bevel("black",-1.02,4.68,7.184,6.37,.88,.18,.083)
    part.bevel("teal",-1.02,4.68,7.277,6.16,.735,.032,.056)
    sign(part,"NORTHLINE","opal",-1.04,4.42,7.295,.074)
    part.box("ochre",-4.03,4.68,7.30,.051,.49,.012)
    part.bevel("black",5.96,4.57,7.29,3.31,.54,.14,.043)
    sign(part,"SERVICE","ivory",5.96,4.42,7.366,.044)
    part.bevel("teal",-3.41,2.88,-4.864,1.15,.42,.09,.039)
    sign(part,"B03","ivory",-3.41,2.762,-4.813,.037)
    return part


def reception():
    part = Part()
    part.ground("slab", 4,8,-3,3)
    part.box("plaster",6,1.65,-3,4,3.3,.15)
    part.box("teal",6,3.375,0,4.23,.28,6.23)
    part.box("black",6,3.535,0,4.35,.068,6.34)
    part.box("black",6,2.8,3,4.12,.15,.19)
    part.box("teal",6,3.116,3,4.13,.48,.16)
    part.box("plinth",8,.25,0,.15,.50,6)
    part.box("black",8,2.77,0,.18,.13,6)
    for z in (-2.95,-1.47,0,1.47,2.95):
        part.box("black",8,1.621,z,.18,2.32,.083)
    for z in (-2.21,-.73,.73,2.21):
        part.face("glass",(8,.506,z-.695),(8,2.702,z-.695),
                  (8,2.702,z+.695),(8,.506,z+.695))
    # Glass flanks an open front passage. Mullions sit outside the opening.
    xmin,xmax=FRONT_DOOR
    for x in (4.045,xmin-.04,xmax+.04,7.95):
        part.box("black",x,1.382,3,.081,2.76,.18)
    for x0,x1 in [(4.09,xmin-.082),(xmax+.082,7.90)]:
        part.box("plinth",(x0+x1)/2,.235,3,x1-x0,.47,.14)
        part.face("glass",(x0,.47,3),(x1,.47,3),(x1,2.723,3),(x0,2.723,3))
        part.box("steel",(x0+x1)/2,1.145,3,x1-x0,.040,.045)
    part.ground("steel",xmin,xmax,2.89,3.10,.004)
    # The lobby-to-bay partition starts on either side of the second opening.
    zmin,zmax=SIDE_DOOR
    for z0,z1 in [(-3,zmin),(zmax,3)]:
        part.box("plinth",4,.265,(z0+z1)/2,.155,.53,z1-z0)
        part.box("black",4,2.721,(z0+z1)/2,.155,.09,z1-z0)
        for z in (z0+.047,(z0+z1)/2,z1-.047):
            part.box("black",4,1.372,z,.137,2.75,.09)
        for j in range(2):
            a=z0+(z1-z0)*j/2+.05
            b=z0+(z1-z0)*(j+1)/2-.05
            part.face("glass",(4,.536,a),(4,2.671,a),(4,2.671,b),(4,.536,b))
    part.box("plaster",4,3.379,0,.17,1.22,6)
    part.box("black",4,2.773,(zmin+zmax)/2,.19,.104,zmax-zmin)
    part.ground("steel",3.89,4.19,zmin,zmax,.004)
    # A working counter, mesh modesty panels and drawers against the east glazing.
    part.bevel("black",7.54,.431,-.96,.73,.862,1.98)
    part.bevel("teal",7.176,.418,-.96,.035,.71,1.91)
    part.bevel("slab",7.52,.912,-.96,.86,.103,2.13)
    for z in (-1.58,-.94,-.30):
        part.box("bolts",7.143,.672,z,.040,.025,.32)
    for i in range(6):
        part.box("steel",7.42,.985,-1.51+i*.143,.205,.027,.045)
    part.bevel("black",7.56,1.157,-.74,.07,.32,.43)
    part.box("teal",7.517,1.161,-.74,.019,.243,.334)
    part.box("black",6.32,3.19,1.47,2.03,.078,.106)
    part.box("opal",6.32,3.142,1.47,1.93,.036,.069)
    part.bevel("black",5.98,3.108,3.09,1.70,.339,.083,.037)
    sign(part,"OFFICE","ivory",5.98,2.986,3.134,.034)
    return part


def controls():
    part = Part()
    # Handle and conduit sit on the service-side surface of the partition. The
    # orange backplate makes the switch legible from the doorway.
    part.box("ochre",3.898,1.356,-1.08,.053,.642,.56)
    part.box("steel",3.819,1.364,-1.08,.145,.507,.421)
    part.box("black",3.738,1.311,-1.08,.039,.209,.175)
    part.box("red",3.687,1.33,-1.08,.099,.063,.164)
    part.box("ivory",3.723,1.495,-1.08,.012,.058,.187)
    part.cylinder("steel",3.847,-1.084,1.609,2.716,.019,10)
    for y in (1.78,2.20,2.53):
        part.cylinder("bolts",3.846,-1.084,y,y+.021,.028,10)
    for y in (1.075,1.636):
        part.box("bolts",3.865,y,-1.316,.019,.027,.027)
        part.box("bolts",3.865,y,-.846,.019,.027,.027)
    return part



def texture(seed, center, contrast, roughness=None):
    """Bake tileable variation and aggregate grain into an RGB PNG."""
    size = 256
    rng = random.Random(seed)
    grids = []
    for count in (4, 13, 32):
        grids.append([[rng.uniform(-1, 1) for _ in range(count)] for _ in range(count)])

    def noise(grid, u, v):
        count = len(grid)
        x, y = count*u, count*v
        i, j = int(x), int(y)
        a, b = x-i, y-j
        a, b = a*a*(3-2*a), b*b*(3-2*b)
        p = grid[j][i]*(1-a) + grid[j][(i+1)%count]*a
        q = grid[(j+1)%count][i]*(1-a) + grid[(j+1)%count][(i+1)%count]*a
        return p*(1-b)+q*b

    def byte(value):
        return int(min(255, max(0, value)) + .5)

    pixels = bytearray()
    for y in range(size):
        pixels.append(0)
        for x in range(size):
            u, v = x/size, y/size
            coarse, middle, fine = (noise(grid,u,v) for grid in grids)
            value = coarse*.47 + middle*.24 + fine*.14 + rng.uniform(-1, 1)*.15
            if roughness is None:
                pixels.extend(byte(channel+contrast*value) for channel in center)
            else:
                pixels.extend((255, byte(roughness+contrast*value), 255))
    def chunk(kind, data):
        return (struct.pack(">I",len(data)) + kind + data +
                struct.pack(">I",zlib.crc32(kind+data)))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR",struct.pack(">IIBBBBB",size,size,8,2,0,0,0))
            + chunk(b"IDAT",zlib.compress(bytes(pixels),9)) + chunk(b"IEND",b""))


def make_gltf():
    parts = {
        "Road shoulders and low escarpments": landscape(),
        "Forecourt and drainage": forecourt(),
        "Workshop shell and fittings": workshop(),
        "Northline canopy and station signage": canopy(),
        "Glazed reception and service doorway": reception(),
        "B03 wall isolator": controls(),
    }
    materials = [dict(value,pbrMetallicRoughness=dict(value["pbrMetallicRoughness"]))
                 for value in MATERIALS.values()]
    material_ids = {key:i for i,key in enumerate(MATERIALS)}
    root_nodes = []
    gltf = {
        "asset": {"version":"2.0","generator":NAME,"copyright":ATTRIBUTION},
        "scene": 0,
        "scenes": [{"name":NAME,"nodes":root_nodes}],
        "nodes": [],
        "meshes": [],
        "materials": materials,
        "bufferViews": [],
        "accessors": [],
        "samplers": [{"magFilter":9729,"minFilter":9987,"wrapS":10497,"wrapT":10497}],
        "images": [],
        "textures": [],
    }
    binary = bytearray()

    def view(data, target=None):
        binary.extend(b"\0"*((-len(binary))%4))
        item = {"buffer":0,"byteOffset":len(binary),"byteLength":len(data)}
        if target is not None:
            item["target"] = target
        binary.extend(data)
        gltf["bufferViews"].append(item)
        return len(gltf["bufferViews"])-1

    def accessor(rows, kind, component, bounds=False):
        index = component == 5125
        packer = struct.Struct("<I" if index else "<"+"f"*len(rows[0]))
        data = b"".join(packer.pack(i) for i in rows) if index else b"".join(packer.pack(*v) for v in rows)
        item = {"bufferView":view(data,34963 if index else 34962),"componentType":component,
                "count":len(rows),"type":kind}
        if bounds:
            xyz = list(zip(*packer.iter_unpack(data)))
            item["min"],item["max"] = [min(axis) for axis in xyz], [max(axis) for axis in xyz]
        gltf["accessors"].append(item)
        return len(gltf["accessors"])-1

    for name, part in parts.items():
        primitives = []
        for key,surface in part.surfaces.items():
            uv = surface.uv
            if key in {"asphalt","damp","plaster","floor","bay_coating"}:
                # Match the material repeat in both axes, independently of the
                # wood-grain projection used by the shared geometry helper.
                uv = [(u*1.17,v*.34) for u,v in uv]
            primitives.append({
                "mode":4,"material":material_ids[key],
                "indices":accessor(surface.indices,"SCALAR",5125),
                "attributes":{
                    "POSITION":accessor(surface.positions,"VEC3",5126,True),
                    "NORMAL":accessor(surface.normals,"VEC3",5126),
                    "TEXCOORD_0":accessor(uv,"VEC2",5126),
                },
            })
        mesh = len(gltf["meshes"])
        gltf["meshes"].append({"name":name,"primitives":primitives})
        root_nodes.append(len(gltf["nodes"]))
        gltf["nodes"].append({"name":name,"mesh":mesh})

    for label, keys, slot, data in [
        ("Asphalt aggregate", ["asphalt","damp"], "baseColorTexture", texture(2611,(77,80,82),16)),
        ("Asphalt roughness", ["asphalt"], "metallicRoughnessTexture", texture(2612,(),12,roughness=236)),
        ("Mineral plaster", ["plaster"], "baseColorTexture", texture(2613,(153,150,139),12)),
        ("Concrete grain", ["floor","bay_coating"], "baseColorTexture", texture(2614,(221,217,208),11)),
        ("Inspection deck roughness", ["bay_coating"], "metallicRoughnessTexture", texture(2615,(),12,roughness=228)),
    ]:
        i = len(gltf["textures"])
        gltf["images"].append({"name":label,"bufferView":view(data),"mimeType":"image/png"})
        gltf["textures"].append({"source":i,"sampler":0})
        for key in keys:
            materials[material_ids[key]]["pbrMetallicRoughness"][slot] = {"index":i}
    gltf["buffers"] = [{"uri":"scene.bin","byteLength":len(binary)}]
    return gltf,bytes(binary)


def generate(output):
    if output.exists() and (not output.is_dir() or any(output.iterdir())):
        raise ValueError(f"Output must be absent or an empty directory: {output}")
    gltf, binary = make_gltf()
    output.mkdir(parents=True,exist_ok=True)
    write_json(output/"scene.gltf",gltf)
    (output/"scene.bin").write_bytes(binary)
    (output/"LICENSE.txt").write_bytes(LICENSE.encode("utf-8"))
    purposes = {"scene.gltf":"runtime-root","scene.bin":"runtime-dependency","LICENSE.txt":"license"}
    files = sorted_records([
        {"path":name,"purpose":purpose,"byteCount":(output/name).stat().st_size,"sha256":sha256(output/name)}
        for name,purpose in purposes.items()
    ])
    entry = {
        "id":"roadside-station-source","kind":"model","path":"scene.gltf",
        "usagePolicy":"optional-nightly","qualificationEligible":False,"redistributable":True,
        "license":{"spdxId":"CC0-1.0","file":"LICENSE.txt","coverage":"complete-declared-package"},
        "source":{"name":NAME,"uri":"urn:rvx:roadside-station:v1","author":AUTHOR,"version":"1"},
        "attribution":ATTRIBUTION,
        "modificationNotice":"Original geometry, embedded textures and signs generated by Scripts/Assets/generate_roadside_station.py.",
        "files":files,"assetContentId":asset_content_id(files),"contentIdentity":dependency_identity(files),
    }
    write_json(output/"catalog.json",{"schemaId":"RVX.SampleAssetCatalog","schemaVersion":4,"assets":[entry]})
    print(f"{NAME}: {output}; source closure SHA256 {entry['contentIdentity']['digest']}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=Path,required=True)
    try:
        generate(parser.parse_args().output)
    except (OSError,ValueError) as error:
        parser.exit(1,f"{error}\n")
