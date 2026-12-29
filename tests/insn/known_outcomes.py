# SPDX-License-Identifier: Apache-2.0
"""Exact known errors: undeclared extensions that the translator runs instead of raising SIGILL.

The rows are in memory-known-outcomes.tsv. A row is an exact observation, never a pass or a waiver:
the listed references, the listed outcome and all three modes must be there again in every run.
"""
import hashlib
from pathlib import Path
import re

RUN="52261336787"
DUAL="native+qemu-undefined"
SINGLE=("qemu","qemu-mops-native-feature-unavailable")
# Pending words that only lack a measurement of the current translator. check.py runs them and records
# what happened, without judging it.
REMEASURE="remeasure-guest-after-CLREX-correction-references-both-SIGILL"
SHA="[0-9a-f]{64}"
OUTCOME={"returned":re.compile(f"returned {SHA}"),"values":re.compile(f"values {SHA} {SHA}"),
         "signal":re.compile(r"signal 11 pc[+-]\d+ address (?:pc[+-]\d+|0x[0-9a-f]+)")}


def read(path=None):
    rows={}
    path=path or Path(__file__).with_name("memory-known-outcomes.tsv")
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"): continue
        cols=line.split("\t")
        if len(cols)!=5: raise ValueError(f"malformed known outcome: {line}")
        word,name,extension,reference,outcome=cols
        kind=outcome.split()[0]
        # A value needs a reference with a value to differ from; a lone return needs both SIGILLs.
        if (word in rows or not re.fullmatch("[0-9a-f]{8}",word) or not name or not extension.startswith("FEAT_") or
                kind not in OUTCOME or not OUTCOME[kind].fullmatch(outcome) or
                reference not in (DUAL,*SINGLE) or (kind=="returned" and reference!=DUAL) or
                (kind=="values" and (reference==DUAL or len(set(outcome.split()))!=3))):
            raise ValueError(f"malformed or duplicate known outcome: {line}")
        rows[word]={"name":name,"extension":extension,"reference":reference,"outcome":outcome}
    return rows


ROWS=read()


def returned(record):
    return "returned "+hashlib.sha256(record).hexdigest()


def values(reference,actual):
    return f"values {hashlib.sha256(reference).hexdigest()} {hashlib.sha256(actual).hexdigest()}"


def signal(fault,pc,outcome=""):
    """Relative to the encoding, except for an address the listed row gives as such."""
    address=(f"{fault['address']:#x}" if re.search(r"address 0x",outcome) else f"pc{fault['address']-pc:+d}")
    return f"signal {fault['number']} pc{fault['pc']-pc:+d} address {address}"


def of_row(row,entry,listed=None):
    """The outcome that a receipt documents, recomputed from what the guest did."""
    listed=ROWS.get(entry["key"],{}) if listed is None else listed
    if fault:=row.get("terminal_fault"): return signal(fault,entry["pc"],listed.get("outcome",""))
    if row.get("reference_value_sha256") and row.get("actual_value_sha256"):
        return f"values {row['reference_value_sha256']} {row['actual_value_sha256']}"
    if row.get("signal") is None and row.get("actual_result"): return returned(bytes.fromhex(row["actual_result"]))
    return None


def accepts(row,entry,source,kind,listed=None):
    """kind: check.memory_reference_kind of the two independent receipts of this very encoding."""
    known=ROWS.get(entry["key"]) if listed is None else listed
    return bool(known and entry["key"]==entry["word"] and source==known["reference"] and
                kind==("dual-sigill" if source==DUAL else "value") and not row.get("tier_evidence_errors") and
                of_row(row,entry,known)==known["outcome"])
