#!/usr/bin/env python3
"""Decodes RDP combiner words (G_SETCOMBINE) and blender settings (other mode L) to formulas.
Usage: decode_rdp.py comb <w0> <w1> | blend <othermodeL>"""
import sys

RGB_A = ["COMBINED", "TEXEL0", "TEXEL1", "PRIM", "SHADE", "ENV", "1", "NOISE"] + ["0"] * 8
RGB_B = ["COMBINED", "TEXEL0", "TEXEL1", "PRIM", "SHADE", "ENV", "KEY_CENTER", "K4"] + ["0"] * 8
RGB_C = ["COMBINED", "TEXEL0", "TEXEL1", "PRIM", "SHADE", "ENV", "KEY_SCALE", "COMBINED_A", "TEXEL0_A",
         "TEXEL1_A", "PRIM_A", "SHADE_A", "ENV_A", "LOD_FRAC", "PRIM_LOD_FRAC", "K5"] + ["0"] * 16
RGB_D = ["COMBINED", "TEXEL0", "TEXEL1", "PRIM", "SHADE", "ENV", "1", "0"]
A_ABD = ["COMBINED", "TEXEL0", "TEXEL1", "PRIM", "SHADE", "ENV", "1", "0"]
A_C = ["LOD_FRAC", "TEXEL0", "TEXEL1", "PRIM", "SHADE", "ENV", "PRIM_LOD_FRAC", "0"]


def comb(w0, w1):
    c = [
        ("RGB1", RGB_A[(w0 >> 20) & 15], RGB_B[(w1 >> 28) & 15], RGB_C[(w0 >> 15) & 31], RGB_D[(w1 >> 15) & 7]),
        ("A1", A_ABD[(w0 >> 12) & 7], A_ABD[(w1 >> 12) & 7], A_C[(w0 >> 9) & 7], A_ABD[(w1 >> 9) & 7]),
        ("RGB2", RGB_A[(w0 >> 5) & 15], RGB_B[(w1 >> 24) & 15], RGB_C[w0 & 31], RGB_D[(w1 >> 6) & 7]),
        ("A2", A_ABD[(w1 >> 21) & 7], A_ABD[(w1 >> 3) & 7], A_C[(w1 >> 18) & 7], A_ABD[w1 & 7]),
    ]
    for name, a, b, cc, d in c:
        print(f"  {name}: ({a} - {b}) * {cc} + {d}")


def blend(l):
    P = ["IN", "MEM", "BLEND", "FOG"]
    A = ["A_IN", "A_FOG", "A_SHADE", "0"]
    B = ["1-A", "A_MEM", "1", "0"]
    c1 = (P[(l >> 30) & 3], A[(l >> 26) & 3], P[(l >> 22) & 3], B[(l >> 18) & 3])
    c2 = (P[(l >> 28) & 3], A[(l >> 24) & 3], P[(l >> 20) & 3], B[(l >> 16) & 3])
    flags = []
    for bit, name in ((0x8, "AA_EN"), (0x10, "Z_CMP"), (0x20, "Z_UPD"), (0x40, "IM_RD"), (0x80, "CLR_ON_CVG"),
                      (0x1000, "CVG_X_ALPHA"), (0x2000, "ALPHA_CVG_SEL"), (0x4000, "FORCE_BL")):
        if l & bit:
            flags.append(name)
    zmode = ["OPA", "INTER", "XLU", "DEC"][(l >> 10) & 3]
    print(f"  cycle1 blend: {c1[0]}*{c1[1]} + {c1[2]}*{c1[3]}")
    print(f"  cycle2 blend: {c2[0]}*{c2[1]} + {c2[2]}*{c2[3]}")
    print(f"  flags {' '.join(flags)} zmode {zmode} alphacompare {l & 3}")


if sys.argv[1] == "comb":
    comb(int(sys.argv[2], 16), int(sys.argv[3], 16))
else:
    blend(int(sys.argv[2], 16))
