# SPDX-License-Identifier: Apache-2.0
"""Candidate gates, separate from the registry until the first real measurement."""
BLUE, RED, YELLOW, GREEN, BLACK = "0000ffff", "ff0000ff", "ffff00ff", "00ff00ff", "000000ff"
PIXELS = [BLUE, RED, YELLOW, BLUE, BLACK, GREEN, BLUE]
VALUES = {"pixels": ",".join(PIXELS), "asset": "digitalis-d12:asset:073",
          "bitmap": "12a43cff,7b39d6ff", "window": "73,41", "shared": "4096:39:ad", "pfd": "pfd:173"}
def matches(case, value):
    return value == VALUES[case]
def verify(rows):
    if set(rows) != set(VALUES) | {"pixels-mutant", "asset-mutant"}:
        return False
    if not all(matches(k, rows[k]) for k in VALUES):
        return False
    # Mutants change real inputs at the producer; unrelated render errors
    # or crashes cannot earn credit as successful negative controls.
    mutant = list(PIXELS)
    mutant[2] = GREEN
    return (rows["pixels-mutant"] == ",".join(mutant)
            and not matches("pixels", rows["pixels-mutant"])
            and rows["asset-mutant"] == "digitalis-d12:asset:019"
            and not matches("asset", rows["asset-mutant"]))
