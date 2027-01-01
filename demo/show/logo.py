"""Orthographic ANSI port of the Luthr mark's slice solve in logos/solve.js."""
from collections import namedtuple
import json
import math
from pathlib import Path
import re
import xml.etree.ElementTree as ET

ASSETS = Path(__file__).resolve().parents[2] / "logos"
AXES = {"R": (1, 0, 0), "L": (-1, 0, 0), "U": (0, 1, 0),
        "D": (0, -1, 0), "F": (0, 0, 1), "B": (0, 0, -1)}
DEPTH = (0.6846, 0.2500, 0.6846)
Tile = namedtuple("Tile", "center across down x y ink")
Step = namedtuple("Step", "axis angle fixed moving duration")


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def rotate(axis, angle):
    i = next(i for i, n in enumerate(axis) if n)
    j, k = (i + 1) % 3, (i + 2) % 3
    c, s = math.cos(angle), axis[i] * math.sin(angle)

    def apply(point):
        result = list(point)
        result[j] = c * point[j] - s * point[k]
        result[k] = s * point[j] + c * point[k]
        return tuple(result)

    return apply


def identity(point):
    return point


def project(point):
    x, y, z = point
    return (100 + 0.088 * 0.7071 * (x - z),
            51 + 0.088 * (0.1768 * (x + z) - 0.9682 * y),
            dot(point, DEPTH))


def contours(data):
    """The logo uses absolute line and quadratic path commands."""
    tokens = iter(re.findall(r"[A-Z]|-?\d+(?:\.\d+)?", data))
    shapes, point, previous = [], (0, 0), None

    def pair():
        return float(next(tokens)), float(next(tokens))

    for command in tokens:
        if command == "M":
            point = pair()
            shapes.append([point])
        elif command in ("H", "V", "L"):
            point = ((float(next(tokens)), point[1]) if command == "H" else
                     (point[0], float(next(tokens))) if command == "V" else pair())
            shapes[-1].append(point)
        elif command in ("Q", "T"):
            control = pair() if command == "Q" else tuple(
                2 * a - b for a, b in zip(point, previous))
            end = pair()
            for step in range(1, 9):
                t = step / 8
                shapes[-1].append(tuple((1-t)**2*a + 2*t*(1-t)*b + t*t*c
                                        for a, b, c in zip(point, control, end)))
            point, previous = end, control
        elif command != "Z":
            raise ValueError(f"unrecognized logo path command {command}")
    return shapes


def bitmap(shapes):
    size = 120
    mask = bytearray(size * size)
    for row in range(size):
        y = 5 * row + 2.5
        crossings = []
        for shape in shapes:
            for (a, b), (c, d) in zip(shape, shape[1:] + shape[:1]):
                if (b > y) != (d > y):
                    crossings.append(a + (y-b) * (c-a) / (d-b))
        crossings.sort()
        for start, end in zip(crossings[::2], crossings[1::2]):
            low, high = math.ceil((start-2.5)/5), math.ceil((end-2.5)/5)
            if high > low:
                mask[row*size+low:row*size+high] = b"\1" * (high-low)
    return mask


def ink_shapes():
    root = ET.parse(ASSETS / "luthr-logo.svg").getroot()
    glyphs = [bitmap(contours(path.attrib["d"])) for path in root.iter()
              if path.tag.endswith("}path") and "transform" in path.attrib]
    if len(glyphs) != 2:
        raise ValueError("the Luthr mark must have two lettering paths")
    return glyphs


def remap(tile, transform):
    return tile._replace(center=transform(tile.center), across=transform(tile.across),
                         down=transform(tile.down))


def sequence():
    glyphs = ink_shapes()
    tiles = []
    for face, across, ink in (("F", AXES["R"], glyphs[0]), ("R", AXES["B"], glyphs[1])):
        for u in (-1, 0, 1):
            for v in (-1, 0, 1):
                center = tuple(300*n + 200*u*a + 200*v*d
                               for n, a, d in zip(AXES[face], across, AXES["U"]))
                tiles.append(Tile(center, across, AXES["D"], -300-200*u, -300+200*v, ink))

    solve = (ASSETS / "solve.js").read_text()
    moves = json.loads(re.search(r"const moves = (\[[^\n]+?\]);", solve)[1])
    steps = []
    for index, move in enumerate(moves):
        axis = AXES[move[0]]
        angle = math.pi / 2 if move.endswith("'") else -math.pi / 2
        fixed, moving = [], []
        backwards = rotate(axis, -angle)
        for tile in tiles:
            if dot(tile.center, axis) > 100:
                moving.append(remap(tile, backwards))
            else:
                fixed.append(tile)
        steps.append(Step(axis, angle, fixed, moving, 0.44 if index == 0 else 0.22))
        tiles = fixed + moving
    return steps[::-1]


def draw_quad(pixels, depths, points, color, tile=None, seams=()):
    x, y, z = points[0]
    ux, uy, uz = (b-a for a, b in zip(points[0], points[1]))
    vx, vy, vz = (b-a for a, b in zip(points[0], points[3]))
    det = ux*vy - uy*vx
    if abs(det) < 0.01 or (tile and det < 0):
        return
    xlo = max(0, math.floor(min(p[0] for p in points)))
    xhi = min(200, math.ceil(max(p[0] for p in points)))
    ylo = max(0, math.floor(min(p[1] for p in points)))
    yhi = min(100, math.ceil(max(p[1] for p in points)))
    rim_u = 1.05 * math.hypot(vx, vy) / abs(det)
    rim_v = 1.05 * math.hypot(ux, uy) / abs(det)
    for row in range(ylo, yhi):
        dy = row + 0.5 - y
        dx = xlo + 0.5 - x
        u, v = (dx*vy - dy*vx)/det, (dy*ux - dx*uy)/det
        for col in range(xlo, xhi):
            if 0 <= u < 1 and 0 <= v < 1:
                position = row*200+col
                depth = z + u*uz + v*vz
                if depth >= depths[position] - 0.0001:
                    if tile:
                        a = int((200*u - 100 - tile.x) / 5)
                        b = int((200*v - 100 - tile.y) / 5)
                        if 0 <= a < 120 and 0 <= b < 120 and tile.ink[b*120+a]:
                            pixels[position] = color
                    else:
                        edge = ((u < rim_u and not seams[3]) or
                                (1-u < rim_u and not seams[1]) or
                                (v < rim_v and not seams[0]) or
                                (1-v < rim_v and not seams[2]))
                        pixels[position] = (146, 242, 255) if edge else color
                        depths[position] = depth
            u += vy/det
            v -= uy/det


def block(pixels, depths, axis, low, high, transform):
    dim = next(i for i, n in enumerate(axis) if n)
    lo, hi = [-300]*3, [300]*3
    lo[dim], hi[dim] = (low, high) if axis[dim] > 0 else (-high, -low)
    shades = ((13, 75, 120), (24, 95, 119), (14, 53, 105))
    for direction in range(3):
        others = [i for i in range(3) if i != direction]
        for side in (-1, 1):
            normal = tuple(side if i == direction else 0 for i in range(3))
            normal = transform(normal)
            if dot(normal, DEPTH) < 0:
                continue
            weight = tuple(abs(n) for n in normal)
            total = sum(weight)
            color = tuple(round(dot(weight, channels)/total) for channels in zip(*shades))
            corners = []
            for u, v in ((0, 0), (1, 0), (1, 1), (0, 1)):
                point = list(lo)
                point[direction] = hi[direction] if side > 0 else lo[direction]
                point[others[0]] = hi[others[0]] if u else lo[others[0]]
                point[others[1]] = hi[others[1]] if v else lo[others[1]]
                corners.append(point)
            seams = tuple(abs(a[dim]) == 100 and abs(b[dim]) == 100
                          for a, b in zip(corners, corners[1:] + corners[:1]))
            draw_quad(pixels, depths, [project(transform(p)) for p in corners],
                      color, seams=seams)


def lettering(pixels, depths, pieces, transform):
    for tile in pieces:
        points = [project(transform(tuple(c+u*a+v*b for c, a, b in
                                          zip(tile.center, tile.across, tile.down))))
                  for u, v in ((-100, -100), (100, -100), (100, 100), (-100, 100))]
        draw_quad(pixels, depths, points, (233, 252, 255), tile=tile)


def render(steps, elapsed):
    elapsed -= 0.36
    for step in steps:
        if elapsed <= step.duration:
            break
        elapsed -= step.duration
    t = min(1, max(0, elapsed / step.duration))
    turn = rotate(step.axis, step.angle * t*t*(3-2*t))
    pixels, depths = [None] * 20000, [-math.inf] * 20000
    block(pixels, depths, step.axis, -300, 100, identity)
    block(pixels, depths, step.axis, 100, 300, turn)
    lettering(pixels, depths, step.fixed, identity)
    lettering(pixels, depths, step.moving, turn)
    return pixels
