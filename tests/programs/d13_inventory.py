# SPDX-License-Identifier: Apache-2.0
"""A complete three-way partition; excluded coverage never counts as measured."""

from pathlib import Path


def reasons(path):
    out = {}
    for lineno, line in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) != 2 or not all(f.strip() == f and f for f in fields):
            raise ValueError(f"{path.name}:{lineno}: expected a key and a reason")
        key, reason = fields
        if key in out:
            raise ValueError(f"{path.name}:{lineno}: duplicate {key}")
        out[key] = reason
    return out


def partition(inventory, measured, pending, excluded):
    inventory, measured, pending, excluded = map(set, (inventory, measured, pending, excluded))
    errors = []
    overlap = measured & pending | measured & excluded | pending & excluded
    if overlap:
        errors.append(f"Overlapping program coverage buckets: {sorted(overlap)}")
    counted = measured | pending | excluded
    if counted != inventory:
        errors.append(f"Unaccounted {sorted(inventory - counted)}; unknown {sorted(counted - inventory)}")
    return errors


def reconciled(excluded_path, forms_path, inventory, measured, pending):
    excluded = reasons(excluded_path)
    forms = reasons(forms_path)
    errors = partition(inventory, measured, pending, excluded)
    expected_forms = {x for x in pending if x.endswith("/other-forms-and-errors")}
    if set(forms) != expected_forms:
        errors.append(f"Generic pending scope differs: missing {sorted(expected_forms - forms.keys())}, "
                      f"stale {sorted(forms.keys() - expected_forms)}")
    # Prove the production partition rejects a genuine overlap and an omission.
    if excluded:
        key = next(iter(excluded))
        if not partition(inventory, measured, pending | {key}, excluded):
            errors.append("Unrejected excluded/pending overlap")
        if not partition(inventory, measured, pending, set(excluded) - {key}):
            errors.append("Unrejected removal of excluded key")
    return excluded, errors
