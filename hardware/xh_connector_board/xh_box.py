#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Small 3D-printable box for a 20 x 80 mm perfboard with vertical 3-pin
connectors (JST XH style, 2.5/2.54 mm pitch, plugged in from the top).

Coordinates (board frame):
  x = 0..BOARD_L along the long edge, x = 0 is the end with the oval pads
  y = 0..BOARD_W, y = 0 is the edge next to hole row "01"
  z = 0 is the top of the board, the board occupies z = -BOARD_T..0

Parts:
  base          tray, board rests on a ledge, magnet pockets + screw holes in the end blocks,
                one per board thickness (BOARD_THICKNESSES)
  base_tabs     same with screw tabs at both ends (wall mounting)
  lid_slot      lid with one long opening over all connectors (fits any layout)
  lid_cutouts   lid with openings only over the connectors, one per connector layout
                (see LAYOUTS)

Screws: 2x M3 x 8 from below into M3 heat-set inserts in the lid (12 mm is too long).

Usage:  pip install cadquery ; python3 xh_box.py [--out DIR]   (default: models/)
"""

import argparse
import os

import cadquery as cq

# --- board -----------------------------------------------------------------
BOARD_L = 80.15
BOARD_W = 20.15
BOARD_T = 1.5  # set by set_board_t()
BOARD_THICKNESSES = [1.5, 1.8]  # a base is generated for each
PITCH = 2.54
N_COLS = 28  # hole columns A..Z, A, B
N_ROWS = 6  # hole rows 01..06
ROW0_Y = (BOARD_W - (N_ROWS - 1) * PITCH) / 2  # y of hole row 01

# --- connectors ------------------------------------------------------------
# Connector layouts:
#   first_edge  measured distance from the pad end to the housing of the first connector
#   cols        hole columns of the connectors, relative to the first connector
#   first_col   hole column of the first connector (0 = column A), only for the drawing
LAYOUTS = {
    # 8 connectors in a row, one separate connector at the other end
    "8_1": dict(first_edge=4.6, cols=[0, 3, 6, 9, 12, 15, 18, 21, 26], first_col=1),
    # first prototype: 7 connectors in a row, one separate connector
    "7_1": dict(first_edge=9.5, cols=[0, 3, 6, 9, 12, 15, 18, 24], first_col=3),
}
DEFAULT_LAYOUT = "8_1"
FIRST_CONN_EDGE = CONN_COLS = FIRST_CONN_COL = None  # set by set_layout()
CONN_ROW = 2  # row index of the middle pin (0 = row 01): pins in rows 02..04
CONN_X = 6.0  # housing size across the pin row
CONN_Y = 10.0  # housing size along the pin row (3 pins)
CONN_H = 7.0  # housing height above the board
OPEN_CLR = 0.5  # clearance around a housing in the lid
OPEN_Y_EXTRA = 0.0  # extra length along y (tolerance for the row position; 0 verified by printing)
MERGE_GAP = 2.5  # openings closer than this are merged (no thin ribs)

# --- enclosure -------------------------------------------------------------
CLR = 0.3  # board to wall
WALL = 2.0
FLOOR = 1.6
UNDER = 4.0  # free space below the board (solder joints)
LEDGE = 1.5  # ledge width under the board edges
PRESS = 1.0  # lid rim overlap on the board edges (clamps the board)
ROOF = 1.6
END = 9.0  # solid end blocks (screw + magnets)
CORNER_R = 2.0

SCREW_D = 3.5  # M3 clearance
HEAD_D = 6.2
HEAD_H_1_5 = 2.6  # counterbore depth for a 1.5 mm board; deeper for thicker boards,
HEAD_H = HEAD_H_1_5  # so the same M3 x 8 screw reaches equally far into the lid
INSERT_D = 4.3  # M3 heat-set insert in the lid
INSERT_DEPTH = 5.8
INSERT_CHAMFER = 0.5

MAGNET_D = 6.0
MAGNET_H = 3.0
MAGNET_CLR = 0.3
MAGNET_DY = 7.5  # two magnets per end at y = center +- MAGNET_DY

TAB_LEN = 10.0
TAB_W = 16.0
TAB_T = 3.0
TAB_SLOT_D = 4.5
TAB_SLOT_L = 3.0

# --- derived ---------------------------------------------------------------
X0, X1 = -CLR - END, BOARD_L + CLR + END
Y0, Y1 = -CLR - WALL, BOARD_W + CLR + WALL
YC = BOARD_W / 2
Z_BOT = FLOOR_TOP = None  # set by set_board_t()


def set_board_t(t):
    """Board thickness: only the base changes (the lid sits on the board top at z = 0)."""
    global BOARD_T, Z_BOT, FLOOR_TOP, HEAD_H
    BOARD_T = t
    FLOOR_TOP = -BOARD_T - UNDER
    Z_BOT = FLOOR_TOP - FLOOR
    HEAD_H = HEAD_H_1_5 + (t - 1.5)


set_board_t(BOARD_THICKNESSES[0])
ROOF_TOP = CONN_H  # housings end flush with the roof
ROOF_BOT = ROOF_TOP - ROOF
SCREWS = [((X0 + -CLR) / 2, YC), ((BOARD_L + CLR + X1) / 2, YC)]


def box(x0, x1, y0, y1, z0, z1):
    return cq.Workplane("XY").box(x1 - x0, y1 - y0, z1 - z0, centered=False).translate((x0, y0, z0))


def cyl(x, y, z0, z1, d):
    return cq.Workplane("XY").workplane(offset=z0).center(x, y).circle(d / 2).extrude(z1 - z0)


def outer(z0, z1):
    return box(X0, X1, Y0, Y1, z0, z1).edges("|Z").fillet(CORNER_R)


def set_layout(name):
    global FIRST_CONN_EDGE, CONN_COLS, FIRST_CONN_COL
    lay = LAYOUTS[name]
    FIRST_CONN_EDGE, CONN_COLS, FIRST_CONN_COL = lay["first_edge"], lay["cols"], lay["first_col"]


set_layout(DEFAULT_LAYOUT)


def conn_x(col):
    return FIRST_CONN_EDGE + CONN_X / 2 + col * PITCH


def conn_y():
    return ROW0_Y + CONN_ROW * PITCH


def openings(merge=True):
    """List of (x0, x1) openings in the roof."""
    spans = sorted((conn_x(c) - CONN_X / 2 - OPEN_CLR, conn_x(c) + CONN_X / 2 + OPEN_CLR) for c in CONN_COLS)
    if not merge:
        return spans
    out = [list(spans[0])]
    for a, b in spans[1:]:
        if a - out[-1][1] < MERGE_GAP:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return out


def make_base():
    body = outer(Z_BOT, 0)
    body = body.cut(box(-CLR, BOARD_L + CLR, -CLR, BOARD_W + CLR, FLOOR_TOP, 1))
    # ledge along all four board edges
    for ledge in (
        box(-CLR, LEDGE, -CLR, BOARD_W + CLR, FLOOR_TOP - 0.1, -BOARD_T),
        box(BOARD_L - LEDGE, BOARD_L + CLR, -CLR, BOARD_W + CLR, FLOOR_TOP - 0.1, -BOARD_T),
        box(-CLR, BOARD_L + CLR, -CLR, LEDGE, FLOOR_TOP - 0.1, -BOARD_T),
        box(-CLR, BOARD_L + CLR, BOARD_W - LEDGE, BOARD_W + CLR, FLOOR_TOP - 0.1, -BOARD_T),
    ):
        body = body.union(ledge)
    for x, y in SCREWS:
        body = body.cut(cyl(x, y, Z_BOT - 1, 1, SCREW_D))
        body = body.cut(cyl(x, y, Z_BOT - 1, Z_BOT + HEAD_H, HEAD_D))
        for dy in (-MAGNET_DY, MAGNET_DY):
            body = body.cut(cyl(x, y + dy, Z_BOT - 1, Z_BOT + MAGNET_H + 0.2, MAGNET_D + MAGNET_CLR))
    return body.faces("<Z").edges("not %CIRCLE").chamfer(0.4)


def add_tabs(base):
    for side in (-1, 1):
        xw = X0 if side < 0 else X1
        tab = (
            cq.Workplane("XY")
            .workplane(offset=Z_BOT)
            .center(xw + side * (TAB_LEN - 1) / 2, YC)
            .rect(TAB_LEN + 1, TAB_W)
            .extrude(TAB_T)
            .edges("|Z")
            .fillet(3.0)
        )
        slot = (
            cq.Workplane("XY")
            .workplane(offset=Z_BOT - 1)
            .center(xw + side * TAB_LEN / 2, YC)
            .slot2D(TAB_SLOT_L + TAB_SLOT_D, TAB_SLOT_D, angle=0)
            .extrude(TAB_T + 2)
        )
        base = base.union(tab).cut(slot)
    return base


def make_lid(merge=True, single_slot=False):
    body = outer(0, ROOF_TOP)
    # cavity: board outline minus the pressing rim
    body = body.cut(box(PRESS, BOARD_L - PRESS, PRESS, BOARD_W - PRESS, -1, ROOF_BOT))
    for x, y in SCREWS:
        body = body.cut(cyl(x, y, -1, INSERT_DEPTH, INSERT_D))
        r = INSERT_D / 2
        body = body.cut(cq.Workplane("XY").add(cq.Solid.makeCone(r + INSERT_CHAMFER + 1, r, INSERT_CHAMFER + 1, cq.Vector(x, y, -1))))
    yc = conn_y()
    hy = CONN_Y / 2 + OPEN_CLR + OPEN_Y_EXTRA
    if single_slot:
        spans = [(PRESS + 2.0, BOARD_L - PRESS - 2.0)]
    else:
        spans = openings(merge)
    for a, b in spans:
        body = body.cut(box(a, b, max(yc - hy, PRESS), min(yc + hy, BOARD_W - PRESS), ROOF_BOT - 1, ROOF_TOP + 1))
    return body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "models"))
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    parts = {}  # name -> (part, z shift for the print orientation of a base)
    for t in BOARD_THICKNESSES:
        set_board_t(t)
        base = make_base()
        parts[f"base_{t}mm"] = (base, -Z_BOT)
        parts[f"base_tabs_{t}mm"] = (add_tabs(base), -Z_BOT)
        print(f"board {t} mm: base height {-Z_BOT:.1f} mm")
    set_board_t(BOARD_THICKNESSES[0])
    parts["lid_slot"] = (make_lid(single_slot=True), None)
    for name in LAYOUTS:
        set_layout(name)
        parts[f"lid_cutouts_{name}"] = (make_lid(), None)
        print(f"{name}: openings (x from pad end):", [(round(a, 1), round(b, 1)) for a, b in openings()])
        print(f"{name}: connector centers x:", [round(conn_x(c), 2) for c in CONN_COLS])
    set_layout(DEFAULT_LAYOUT)
    for name, (part, dz) in parts.items():
        cq.exporters.export(part, os.path.join(args.out, f"xh_box_{name}.step"))
        p = part.translate((0, 0, dz)) if dz is not None else part.rotate((0, 0, 0), (1, 0, 0), 180).translate((0, 0, ROOF_TOP))
        cq.exporters.export(p, os.path.join(args.out, f"xh_box_{name}.stl"), tolerance=0.02, angularTolerance=0.1)
    base = parts[f"base_{BOARD_THICKNESSES[0]}mm"][0]
    bb = base.union(parts["lid_slot"][0]).val().BoundingBox()
    print(f"outer size: {bb.xlen:.1f} x {bb.ylen:.1f} x {bb.zlen:.1f} mm")


if __name__ == "__main__":
    main()
