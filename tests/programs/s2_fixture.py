# SPDX-License-Identifier: Apache-2.0
"""Host side of the s2- cases: their files and what the host itself knows."""
import os
import struct

PAGE_CASES = ("s2-self-maps-flags",)


def prepare(work, group, oracle, probe, stat_oracle):
    """Called for the normal run and for the native run with a wrong input."""
    if group in PAGE_CASES:
        (work / "host-pagesize").write_bytes(struct.pack("<Q", os.sysconf("SC_PAGESIZE")))
    if group == "s2-main-exits-last-thread":
        # The optimizer thread of two-gear mode goes away after a second without
        # work. If it were there, it would be the last thread instead, depending
        # on how fast the machine is.
        oracle["s2-env"] = {"BERBERIS_OPTIMIZER_THREAD": "0"}
    if group == "s2-self-exe-stat":
        oracle["stat"]["probe"] = stat_oracle(probe)
