# SPDX-License-Identifier: Apache-2.0
"""Single source of instruction categories; adding a descriptor needs no CI edit."""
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
MODULES = [integer] + [importlib.import_module(name) for name in ("memory", "fp", "vector", "branch", "system")
                       if (HERE / (name + ".py")).is_file()]
OWNERS = {}
for module in MODULES:
    for cat in module.CATEGORIES:
        if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", cat) or cat in OWNERS:
            raise ValueError(f"duplicate or invalid instruction category {cat!r}")
        OWNERS[cat] = module
CATEGORIES = tuple(OWNERS)


def inventory(rows):
    selected, original = {}, set()
    for module in MODULES:
        items, old = module.inventory(rows)
        if selected.keys() & items.keys():
            raise ValueError(f"duplicate encoding ownership in {module.__name__}")
        if set(old) != rows.keys() & items.keys():
            raise ValueError(f"corpus/synthetic distinction lost in {module.__name__}")
        if any(OWNERS.get(form.category) != module for form in items.values()):
            raise ValueError(f"foreign category in {module.__name__}")
        selected.update(items)
        original.update(old)
    return selected, original


def entries(selected, category):
    module = OWNERS[category]
    subset = {w: f for w, f in selected.items() if f.category == category}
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
    keys = [k for k, _, _ in result]
    if not result or len(keys) != len(set(keys)) or not set(subset) <= set(keys):
        raise ValueError(f"empty, duplicate, or missing primary entry in {category}")
    if any(w not in subset or not re.fullmatch(r"[a-z0-9-]+", k) for k, w, _ in result):
        raise ValueError(f"invalid descriptor entry in {category}")
    return result


if __name__ == "__main__":
    print(json.dumps(CATEGORIES, separators=(",", ":")))
