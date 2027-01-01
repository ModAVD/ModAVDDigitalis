#!/usr/bin/env python3
"""Find the Linux runner CI built for a commit, or for its nearest ancestor that has one.

baseline.py OWNER/REPO COMMIT OUT_DIR    (needs GH_TOKEN, gh and a full clone)
Prints the commit the runner belongs to. Only builds of main and of the merge queue count: those of pull requests are
made from code nobody has accepted yet.
"""
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import zipfile

INPUTS = ["src", "upstream.json", "component-files.txt", "scripts/component.py", "scripts/clang_cache.py", ".github/actions/build-component"]


def main(repo, commit, out):
    def api(path):
        return subprocess.run(["gh", "api", f"repos/{repo}/{path}"], check=True, stdout=subprocess.PIPE).stdout
    built = {}
    for page in (1, 2, 3):
        for a in json.loads(api(f"actions/artifacts?name=arm64-host-runner&per_page=100&page={page}"))["artifacts"]:
            run = a["workflow_run"]
            branch = run["head_branch"] or ""
            if a["expired"] or run["head_repository_id"] != run["repository_id"] or not (branch == "main" or branch.startswith("gh-readonly-queue/main/")):
                continue
            built.setdefault(run["head_sha"], a["id"])
    for sha in subprocess.check_output(["git", "rev-list", "--first-parent", "--max-count=60", commit], text=True).split():
        if sha in built:
            break
    else:
        sys.exit(f"::error::no runner is kept for {commit} or its last 60 ancestors")
    changed = subprocess.check_output(["git", "diff", "--name-only", sha, commit, "--", *INPUTS], text=True)
    if changed:
        print(f"::warning::{commit[:8]} has no runner; {sha[:8]} is older and differs in\n{changed}", file=sys.stderr)
    archive = zipfile.ZipFile(io.BytesIO(api(f"actions/artifacts/{built[sha]}/zip")))
    with tarfile.open(fileobj=io.BytesIO(archive.read("arm64-host-runner.tar.gz"))) as tar:
        tar.extractall(out, filter="data")
    print(sha)


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2], Path(sys.argv[3]))
