# SPDX-License-Identifier: Apache-2.0
"""Fast independent sanity check on hosted QEMU, not Digitalis coverage."""
import argparse
import importlib.util
from pathlib import Path
import subprocess

here=Path(__file__).parent
spec=importlib.util.spec_from_file_location("memory_aux",here/"memory-aux.py")
aux=importlib.util.module_from_spec(spec);spec.loader.exec_module(aux)
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("fixture", type=Path)
args = parser.parse_args()
bad=[]
for group,cases in aux.CASES.items():
    for case in cases:
        try:
            run=subprocess.run(["qemu-aarch64","-cpu","max",str(args.fixture),case],
                               capture_output=True,text=True,timeout=90,check=False)
            good=run.returncode==0 and aux.validate(case,run.stdout.strip())
            print(f"{group}/{case}: rc={run.returncode} value={run.stdout.strip()!r}",flush=True)
            if not good: bad.append((case,run.stderr[-1000:]))
        except (OSError,subprocess.TimeoutExpired) as e:
            bad.append((case,str(e)))
if bad: raise SystemExit(f"QEMU fixture did not produce its independent value: {bad}")
