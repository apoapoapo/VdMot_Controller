#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Drawing of the XH connector board (top and bottom view) with the dimensions
the enclosure is built from. Uses the parameters of xh_box.py.

Usage:  pip install matplotlib ; python3 board_drawing.py   (writes images/board.png)
"""

import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.patches import Circle, FancyBboxPatch, Rectangle  # noqa: E402

import xh_box as b  # noqa: E402

GRID_X0 = b.conn_x(0) - b.FIRST_CONN_COL * b.PITCH  # x of hole column A
PIN_ROWS = [b.CONN_ROW - 1, b.CONN_ROW, b.CONN_ROW + 1]  # rows 02..04
# Optional 1-Wire pull-up (only for direct use on an ESP): (column, row) of both
# leads, 0-based, as read from photos of the prototype.
RESISTOR = ((b.FIRST_CONN_COL + 20, PIN_ROWS[2]), (b.FIRST_CONN_COL + 22, PIN_ROWS[0]))

BOARD_C = "#2e7d4f"
PAD_C = "#c9c9c9"
CONN_C = "#f2efe6"
WIRE_C = "#b5651d"


def hole(col, row):
    return GRID_X0 + col * b.PITCH, b.ROW0_Y + row * b.PITCH


def draw_board(ax, title, mirror=False):
    ax.add_patch(Rectangle((0, 0), b.BOARD_L, b.BOARD_W, fc=BOARD_C, ec="black", lw=1.2))
    for c in range(b.N_COLS):
        for r in range(b.N_ROWS):
            x, y = hole(c, r)
            ax.add_patch(Circle((x, y), 0.85, fc=PAD_C, ec="none"))
            ax.add_patch(Circle((x, y), 0.45, fc="white", ec="none"))
    # oval pads at the pad end (x = 0)
    for r in range(1, 5):
        _, y = hole(0, r)
        ax.add_patch(FancyBboxPatch((0.6, y - 0.7), 2.4, 1.4, boxstyle="round,pad=0,rounding_size=0.7", fc=PAD_C, ec="none"))
    ax.set_title(title, fontsize=11, loc="left")
    ax.set_xlim(-6, b.BOARD_L + 6)
    ax.set_ylim(-9, b.BOARD_W + 4)
    ax.set_aspect("equal")
    ax.axis("off")
    if mirror:
        ax.invert_yaxis()


def dim(ax, x0, x1, y, text, offset=1.2):
    ax.annotate("", xy=(x0, y), xytext=(x1, y), arrowprops=dict(arrowstyle="<->", lw=0.8))
    ax.text((x0 + x1) / 2, y - offset, text, ha="center", va="top", fontsize=8)


def main():
    fig, (top, bot) = plt.subplots(2, 1, figsize=(11, 7.5))

    # --- top view: connectors and resistor -----------------------------------
    draw_board(top, "Top view (component side); x = 0 at the pad end, y = 0 at hole row 01")
    yc = b.conn_y()
    for i, col in enumerate(b.CONN_COLS):
        xc = b.conn_x(col)
        top.add_patch(Rectangle((xc - b.CONN_X / 2, yc - b.CONN_Y / 2), b.CONN_X, b.CONN_Y, fc=CONN_C, ec="black", lw=0.8))
        for r in PIN_ROWS:
            _, y = hole(b.FIRST_CONN_COL + col, r)
            top.add_patch(Rectangle((xc - 0.3, y - 0.3), 0.6, 0.6, fc="#888888", ec="none"))
        top.text(xc, b.BOARD_W + 0.6, str(i + 1), ha="center", va="bottom", fontsize=9, weight="bold")
    (c0, r0), (c1, r1) = RESISTOR
    (x0, y0), (x1, y1) = hole(c0, r0), hole(c1, r1)
    top.plot([x0, x1], [y0, y1], color="#3b6fd1", lw=3, solid_capstyle="round")
    top.text((x0 + x1) / 2, -0.8, "R: optional pull-up", fontsize=7, ha="center", va="top")
    for r, name in zip((0, 5), ("01", "06")):
        top.text(-1.2, hole(0, r)[1], name, ha="right", va="center", fontsize=7)
    dim(top, 0, b.BOARD_L, -6.5, f"{b.BOARD_L} mm", offset=0.6)
    first_edge = b.conn_x(b.CONN_COLS[0]) - b.CONN_X / 2
    last_edge = b.conn_x(b.CONN_COLS[-1]) + b.CONN_X / 2
    dim(top, 0, first_edge, -2.2, f"{first_edge:.1f}", offset=0.5)
    dim(top, last_edge, b.BOARD_L, -2.2, f"{b.BOARD_L - last_edge:.1f}", offset=0.5)
    top.annotate("", xy=(b.BOARD_L + 2.5, 0), xytext=(b.BOARD_L + 2.5, b.BOARD_W), arrowprops=dict(arrowstyle="<->", lw=0.8))
    top.text(b.BOARD_L + 3.2, b.BOARD_W / 2, f"{b.BOARD_W} mm", rotation=90, va="center", fontsize=8)

    # --- bottom view: rails ---------------------------------------------------
    draw_board(bot, "Bottom view (seen through from the top): three rails connect all connectors in parallel")
    cols = [b.FIRST_CONN_COL + c for c in b.CONN_COLS]
    for r in PIN_ROWS:
        xs = [hole(c, r)[0] for c in cols]
        y = hole(0, r)[1]
        bot.plot([xs[0], xs[-1]], [y, y], color=WIRE_C, lw=2)
        for x in xs:
            bot.add_patch(Circle((x, y), 0.8, fc="#d0d0d0", ec="black", lw=0.5))
    for c, r in RESISTOR:
        bot.add_patch(Circle(hole(c, r), 0.8, fc="#d0d0d0", ec="black", lw=0.5))

    fig.tight_layout()
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "images", "board.png")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    fig.savefig(out, dpi=150)
    print(f"written {out}")


if __name__ == "__main__":
    main()
