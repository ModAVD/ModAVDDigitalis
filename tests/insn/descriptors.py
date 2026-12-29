# SPDX-License-Identifier: Apache-2.0
"""Single source of instruction categories; adding a descriptor needs no CI edit."""
import argparse
import importlib
import json
from pathlib import Path
import re
import sys
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import integer
import flagchains

# Explicit allowed descriptors: do not import arbitrary files from the tree.
MODULES = [integer] + [importlib.import_module(name) for name in ("memory", "fp", "vector", "branch", "isolated", "system")
                       if (HERE / (name + ".py")).is_file()]
OWNERS = {}
for module in MODULES:
    for cat in module.CATEGORIES:
        if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", cat) or cat in OWNERS:
            raise ValueError(f"duplicate or invalid instruction category {cat!r}")
        OWNERS[cat] = module
CATEGORIES = tuple(OWNERS)
# Exactly one reviewed word has two distinct existing fixtures: the A3
# ordinary register-value IRG and A7's complete MTE signal-frame IRG.
# Retain a single per-word decode/tier inventory and separate result keys.
IRG_WORD = "9ac21020"
IRG_FRAME_KEY = "9ac21020-mte-frame"


class Selection(dict):
    def __init__(self):
        super().__init__()
        self.secondary = {}


def category_form(selected, category, word):
    return getattr(selected, "secondary", {}).get((category, word), selected[word])


def inventory(rows):
    selected, original = Selection(), set()
    for module in MODULES:
        items, old = module.inventory(rows)
        overlaps = selected.keys() & items.keys()
        if overlaps:
            if (overlaps != {IRG_WORD} or selected[IRG_WORD].category != "mem-order" or
                    selected[IRG_WORD].name != "irg" or items[IRG_WORD].category != "sys-traps" or
                    items[IRG_WORD].name != "mte-irg"):
                raise ValueError(f"duplicate encoding ownership in {module.__name__}: {sorted(overlaps)}")
            selected.secondary["sys-traps", IRG_WORD] = items[IRG_WORD]
        if set(old) != rows.keys() & items.keys():
            raise ValueError(f"corpus/synthetic distinction lost in {module.__name__}")
        if any(OWNERS.get(form.category) != module for form in items.values()):
            raise ValueError(f"foreign category in {module.__name__}")
        selected.update({w:f for w,f in items.items() if w not in overlaps})
        original.update(old)
    return selected, original


def entries(selected, category):
    module = OWNERS[category]
    subset = {w: f for w, f in selected.items() if f.category == category}
    subset.update({w:f for (cat,w),f in getattr(selected,"secondary",{}).items() if cat == category})
    if module is integer:
        result = [(w, w, False) for w in sorted(subset)]
        seen_forms = set()
        for w, _, _ in result.copy():
            if subset[w].name not in seen_forms:
                seen_forms.add(subset[w].name)
                result.append((w + "-chain", w, True))
        result.extend(t for t in flagchains.chains() if t[1] in subset)
    else:
        result = list(module.entries(subset, category))
    expected_primary = set(subset)
    if category == "sys-traps" and IRG_WORD in subset:
        result = [(IRG_FRAME_KEY if k == w == IRG_WORD else k,w,c) for k,w,c in result]
        expected_primary.remove(IRG_WORD)
        expected_primary.add(IRG_FRAME_KEY)
    keys = [k for k, _, _ in result]
    if not result or len(keys) != len(set(keys)) or not expected_primary <= set(keys):
        raise ValueError(f"empty, duplicate, or missing primary entry in {category}")
    if any(w not in subset or not re.fullmatch(r"[a-z0-9-]+", k) for k, w, _ in result):
        raise ValueError(f"invalid descriptor entry in {category}")
    return result


if __name__ == "__main__":
    argparse.ArgumentParser(description=__doc__).parse_args()
    print(json.dumps(CATEGORIES, separators=(",", ":")))
