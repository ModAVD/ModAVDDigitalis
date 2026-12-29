# SPDX-License-Identifier: Apache-2.0
"""Host side of the s2- cases: their files and what the host itself knows."""
import os
import struct

PAGE_CASES = ("s2-self-maps-flags",)


def prepare(work, group, oracle, probe, stat_oracle):
    """Called for the normal run and for the native run with a wrong input."""
    if group in PAGE_CASES:
        (work / "host-pagesize").write_bytes(struct.pack("<Q", os.sysconf("SC_PAGESIZE")))
    if group == "s2-self-exe-stat":
        oracle["stat"]["probe"] = stat_oracle(probe)
