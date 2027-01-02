"""Release main by itself once the merge queue is empty and the checks of main have passed.

auto_release.py OWNER/REPO [--dry-run] [--output GITHUB_OUTPUT] [--summary FILE]
Needs gh, GH_TOKEN and a full clone with main checked out. Creates the next vX.Y.Z tag and writes tag=vX.Y.Z to the
output, or writes nothing when there is nothing to release yet. Fails only when somebody has to look at it.
"""
import argparse
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parent.parent


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


release = load(ROOT / "scripts/release.py")
tags = load(ROOT / "scripts/tag_release.py")
INPUTS = load(ROOT / "bench/gate/baseline.py").INPUTS


class Wait(Exception):
    """Nothing to release now. A later run looks again."""


def git(*args):
    return subprocess.check_output(["git", *args], encoding="utf-8").strip()


class GitHub:
    def __init__(self, repo):
        self.repo = repo

    def api(self, path, *args):
        return subprocess.run(["gh", "api", f"repos/{self.repo}/{path}", *args], check=True, stdout=subprocess.PIPE).stdout

    def queued(self):
        owner, name = self.repo.split("/")
        query = "query($o:String!,$n:String!){repository(owner:$o,name:$n){mergeQueue(branch:\"main\"){entries{totalCount}}}}"
        out = subprocess.check_output(["gh", "api", "graphql", "-f", f"query={query}", "-f", f"o={owner}", "-f", f"n={name}"])
        return json.loads(out)["data"]["repository"]["mergeQueue"]["entries"]["totalCount"]

    def main_head(self):
        return json.loads(self.api("git/ref/heads/main"))["object"]["sha"]

    def runs(self):
        """Newest first. Runs of pull requests are left out: a fork can call its branch main too."""
        runs = json.loads(self.api("actions/workflows/ci.yml/runs?branch=main&per_page=100"))["workflow_runs"]
        return [r for r in runs if r["event"] in ("push", "workflow_dispatch", "schedule")]

    def artifacts(self, run):
        found = json.loads(self.api(f"actions/runs/{run}/artifacts?per_page=100"))["artifacts"]
        return {a["name"]: a["id"] for a in found if not a["expired"]}

    def artifact(self, number):
        return zipfile.ZipFile(io.BytesIO(self.api(f"actions/artifacts/{number}/zip")))

    def released_sums(self, tag):
        """The hash list inside the published component, or None when that release is not finished."""
        releases = json.loads(self.api("releases?per_page=100"))
        for asset in (a for r in releases if r["tag_name"] == tag and not r["draft"] for a in r["assets"]):
            if asset["name"] == f"modavd-digitalis-{tag[1:]}.zip":
                raw = self.api(f"releases/assets/{asset['id']}", "-H", "Accept: application/octet-stream")
                return zipfile.ZipFile(io.BytesIO(raw)).read("SHA256SUMS")
        return None

    def create_tag(self, tag, commit):
        self.api("git/refs", "-f", f"ref=refs/tags/{tag}", "-f", f"sha={commit}")


def last_tag():
    return max((t for t in git("tag", "--list", "--merged", "HEAD").splitlines() if tags.TAG.fullmatch(t)), key=tags.version_key)


def next_tag(previous):
    """Something added or removed raises the second number, anything else the third."""
    major, minor, patch = tags.version_key(previous)
    new = release.fragments("HEAD") - release.fragments(previous)
    if any(release.NAME.fullmatch(n)[1] in ("feat", "remove") for n in new):
        return f"v{major}.{minor + 1}.0"
    return f"v{major}.{minor}.{patch + 1}"


def find_build(hub, head, previous):
    """The run on main that built what head contains, with its artifacts."""
    runs = {}
    for run in hub.runs():
        runs.setdefault(run["head_sha"], []).append(run)
    passed = [r for r in runs.get(head, []) if r["conclusion"] == "success"]
    if not passed:
        if any(r["status"] != "completed" for r in runs.get(head, [])) or head not in runs:
            raise Wait("the checks of main are still running")
        raise ValueError("the checks of main did not pass")
    for sha in git("rev-list", "--first-parent", f"{previous}..{head}").splitlines():
        for run in runs.get(sha, []):
            artifacts = hub.artifacts(run["id"]) if run["conclusion"] == "success" else {}
            if "built-SHA256SUMS" in artifacts:
                # Commits after it may only touch what does not go into the component.
                if git("diff", "--name-only", sha, head, "--", *INPUTS):
                    raise ValueError(f"main changed the component after {sha[:8]}, its last build. Run Checks on main")
                return artifacts
    if git("diff", "--name-only", previous, head, "--", *INPUTS):
        raise ValueError("no build of main is kept. Run Checks on main")
    raise Wait(f"nothing in the component changed since {previous}")


def check_speed(hub, artifacts):
    """Apply the 5 % limit to what the perf job of that run measured against the last release."""
    if "perf-builds" not in artifacts:
        raise ValueError("the speed results of that build are not kept any more. Run Checks on main")
    results = [name for name in artifacts if name.startswith("perf-result-")]
    if not results:
        return "the translator is the same as in the last release"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        with tarfile.open(fileobj=io.BytesIO(hub.artifact(artifacts["perf-builds"]).read("perf.tar.gz"))) as tar:
            (tmp / "waivers").write_bytes(tar.extractfile("perf/waivers").read())
        files = []
        for name in results:
            archive = hub.artifact(artifacts[name])
            for member in archive.namelist():
                if member.endswith(".jsonl"):
                    files.append(tmp / f"{name}.jsonl")
                    files[-1].write_bytes(archive.read(member))
        judge = [sys.executable, "-I", "-B", "-X", "utf8", str(ROOT / "bench/gate/judge.py"), *map(str, files)]
        done = subprocess.run([*judge, "--waivers", str(tmp / "waivers")], capture_output=True, encoding="utf-8")
    print(done.stdout)
    if done.returncode:
        raise ValueError(f"slower than the last release. {done.stderr.strip().removeprefix('::error::')}")
    return "not more than 5 % slower than the last release"


def decide(hub):
    """Return the tag to create and its commit, or raise."""
    head, previous = git("rev-parse", "HEAD"), last_tag()
    if hub.main_head() != head:
        raise Wait("main has moved on")
    if count := hub.queued():
        raise Wait(f"{count} pull requests are in the merge queue")
    if git("rev-parse", f"{previous}^{{commit}}") == head:
        raise Wait(f"{previous} is main")
    artifacts = find_build(hub, head, previous)
    released = hub.released_sums(previous)
    if released is None:
        raise Wait(f"the release of {previous} is not finished")
    if hub.artifact(artifacts["built-SHA256SUMS"]).read("SHA256SUMS") == released:
        raise Wait(f"the component is the same as {previous}")
    print(check_speed(hub, artifacts))
    release.notes(previous)  # a malformed line has to stop the release before its tag exists
    # A pull request may have been queued or merged while the files were being read.
    if hub.main_head() != head or hub.queued():
        raise Wait("another pull request came in")
    return next_tag(previous), head


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("repo")
    p.add_argument("--dry-run", action="store_true", help="only say what would happen")
    p.add_argument("--output", type=Path)
    p.add_argument("--summary", type=Path)
    a = p.parse_args()
    hub, tag, error = GitHub(a.repo), None, None
    try:
        tag, head = decide(hub)
        text = f"Release {tag} from {head[:8]}"
        if not a.dry_run:
            hub.create_tag(tag, head)
    except Wait as reason:
        text = f"No release now: {reason}"
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError, zipfile.BadZipFile) as problem:
        text = error = f"No release: {problem}"
    print(text)
    if a.summary:
        with a.summary.open("a", encoding="utf-8") as out:
            out.write(text + "\n")
    if error:
        sys.exit(f"::error::{error}")
    if tag and a.output and not a.dry_run:
        with a.output.open("a", encoding="utf-8") as out:
            out.write(f"tag={tag}\n")


if __name__ == "__main__":
    main()