"""Public release selection and checked extraction into an empty working directory."""

import hashlib
import json
import re
import shutil
import subprocess
import tarfile
import urllib.request
import zipfile
from pathlib import Path, PurePosixPath

from cpu.workloads import require
from limits import PIN_MANIFEST

LOCK = json.loads(Path(__file__).with_name("versions.json").read_bytes())
REPO = "ModAVD/ModAVDDigitalis"
UPSTREAM = "DigitalisX64/digitalis_prebuilts"
TAG = re.compile(r"v[0-9]+\.[0-9]+\.[0-9]+")
SHA = re.compile("[a-f0-9]{64}")
LIB = "system/lib64/libberberis_arm64.so"
RUNNER = "system/bin/berberis_program_runner_binfmt_misc_arm64"
PIN = "293807044be2ea9d714d6dd3a14dde50cddaf584"
MAX_BYTES = 192 * 1024 * 1024


def sha(path):
    with Path(path).open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def read_url(url):
    request = urllib.request.Request(url, headers={"User-Agent": "ModAVDDigitalis-bench/1"})
    with urllib.request.urlopen(request, timeout=60) as f:
        result = f.read(MAX_BYTES + 1)
        require(len(result) <= MAX_BYTES, "Download too large")
        return result


def stable(lock_only=False):
    if lock_only:
        catalog = {k: dict(v) for k, v in LOCK.items() if TAG.fullmatch(k)}
    else:
        catalog, entries, page = {}, [], 1
        while True:
            endpoint = f"repos/{REPO}/releases?per_page=100&page={page}"
            try:
                raw = read_url("https://api.github.com/" + endpoint)
            except OSError:
                if not shutil.which("gh"):
                    raise
                raw = subprocess.check_output(["gh", "api", endpoint], timeout=90)
            batch = json.loads(raw)
            require(isinstance(batch, list), "Expected a GitHub release list")
            entries.extend(batch)
            if len(batch) < 100:
                break
            page += 1
        for r in entries:
            tag = r["tag_name"]
            if r["draft"] or r["prerelease"] or not TAG.fullmatch(tag):
                continue
            name = "modavd-digitalis-" + tag[1:] + ".zip"
            asset = next((x for x in r["assets"] if x["name"] == name), None)
            require(asset is not None, f"{tag} does not have the expected release ZIP")
            h = (asset.get("digest") or "").removeprefix("sha256:")
            require(SHA.fullmatch(h), f"{tag} is missing an asset digest")
            require(
                tag not in LOCK or LOCK[tag]["sha256"] == h, f"{tag} no longer matches versions.json"
            )
            catalog[tag] = dict(
                tag=tag, archive=name, sha256=h, manifest=LOCK.get(tag, {}).get("manifest")
            )
    return dict(sorted(catalog.items(), key=lambda kv: tuple(map(int, kv[0][1:].split(".")))))


def select(catalog, versions=None, all_versions=False, with_upstream=False, candidate=False):
    tags = list(catalog)
    if versions:
        tags = [v if v.startswith("v") else "v" + v for v in versions]
        require(len(tags) == len(set(tags)), "A version was selected twice")
        require(set(tags) <= catalog.keys(), "Unknown release, check the version or remove --locked")
    elif not all_versions:
        tags = tags[-1:] if candidate else tags[-2:]
    require(tags, "No stable releases available")
    sel = {"upstream": dict(LOCK["upstream"])} if with_upstream else {}
    sel.update({k: dict(catalog[k]) for k in tags})
    return sel


def download(item, dest, offline=False):
    repo = UPSTREAM if item["tag"].startswith("android17-") else REPO
    tag, name = item["tag"], item["archive"]
    dest.mkdir(parents=True, exist_ok=True)
    out = dest / name
    if not out.exists():
        require(not offline, f"Missing cached file: {name}")
        url = f"https://github.com/{repo}/releases/download/{tag}/{name}"
        try:
            data = read_url(url)
        except OSError:
            if not shutil.which("gh"):
                raise
            data = subprocess.check_output(
                ["gh", "release", "download", tag, "-R", repo, "-p", name, "-O", "-"], timeout=180
            )
        require(hashlib.sha256(data).hexdigest() == item["sha256"], f"Bad download: {tag}")
        with out.open("xb") as f:
            f.write(data)
    require(sha(out) == item["sha256"], f"Archive hash mismatch: {name}")
    return out


def contents(path):
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            for member in z.infolist():
                if not member.is_dir():
                    yield member.filename, member.file_size, lambda entry=member: z.read(entry)
    elif tarfile.is_tarfile(path):
        with tarfile.open(path) as z:
            for member in z:
                if member.isdir():
                    continue
                require(member.isfile(), "Only regular files are permitted in a bundle")
                yield (
                    member.name.removeprefix("digitalis-prebuilts/"),
                    member.size,
                    lambda entry=member: z.extractfile(entry).read(),
                )
    else:
        raise ValueError("Supply a component ZIP or an upstream .tar.gz")


def unpack(path, dest, expected=None):
    dest.mkdir(parents=True, exist_ok=False)
    count = 0
    for name, size, read in contents(path):
        parts = PurePosixPath(name).parts
        require(
            0 < len(parts) <= 10
            and "/".join(parts) == name
            and all(re.fullmatch(r"[a-zA-Z0-9_+.@-]+", x) and x not in (".", "..") for x in parts),
            f"Invalid component entry: {name}",
        )
        require(parts[0] == "system" or len(parts) == 1, "Expected system/ in component root")
        count += size
        require(count <= MAX_BYTES, "Component too large")
        target = dest / name
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as f:
            f.write(read())
    return inspect(dest, expected)


def inspect(dest, expected=None):
    sums = dest / "SHA256SUMS"
    digest = sha(sums)
    if expected:
        require(digest == expected, "Component manifest changed")
    files = {}
    for line in sums.read_text(encoding="utf-8").splitlines():
        h, name = line.split()
        require(
            name.startswith("system/") and name not in files and SHA.fullmatch(h),
            "Invalid component manifest",
        )
        files[name] = h
    actual = {f.relative_to(dest).as_posix() for f in (dest / "system").rglob("*") if f.is_file()}
    require(actual == set(files) and {LIB, RUNNER} <= actual, "Missing/extra files in system/")
    for name, h in files.items():
        require(sha(dest / name) == h, f"Component file differs: {name}")
    props = {}
    if (dest / "MANIFEST.txt").exists():
        for line in (dest / "MANIFEST.txt").read_text(encoding="utf-8").splitlines():
            k, sep, val = line.partition(":")
            if sep:
                props[k] = val.strip()
    commit = ""
    if (dest / "SOURCES.json").exists():
        source = json.loads((dest / "SOURCES.json").read_bytes())
        commit = source["projects"]["frameworks/libs/binary_translation"]["commit"]
        require(re.fullmatch("[0-9a-f]{40}", commit), "Unexpected source digest")
    version = props.get("modavd-version", "")
    require(not version or TAG.fullmatch("v" + version), "Bad component version")
    return dict(
        manifest=digest,
        bridge=files[LIB],
        runner=files[RUNNER],
        files=len(files),
        commit=commit,
        version=version,
    )


def prepare(out, selection, cache, offline=False, pinned=None, candidate=None):
    meta = {"google": {"name": "Google 官转", "tag": "google"}}
    planned = {**selection}
    if pinned:
        planned = (
            {"upstream": planned.pop("upstream"), "pinned": {}, **planned}
            if "upstream" in planned
            else {"pinned": {}, **planned}
        )
    if candidate:
        planned["candidate"] = {}
    for key, item in planned.items():
        if key in {"candidate", "pinned"}:
            archive = Path(candidate if key == "candidate" else pinned)
            item = {"tag": key, "sha256": sha(archive)}
        else:
            archive = download(item, cache, offline)
        info = unpack(archive, out / key, item.get("manifest"))
        if key == "pinned":
            require(
                info["commit"] == PIN and not info["version"] and info["manifest"] == PIN_MANIFEST,
                "Expected the unpatched upstream pin and exact system files. For another build use --new.",
            )
        if TAG.fullmatch(key) and info["version"]:
            require("v" + info["version"] == key, f"ZIP version differs from tag {key}")
        name = {
            "upstream": "上游发布 " + info["commit"][:8],
            "pinned": "上游同源 " + info["commit"][:8],
            "candidate": "候选包 " + info["manifest"][:8],
        }.get(key, key)
        meta[key] = dict(item, **info, name=name)
    if "pinned" in meta and not all(
        v.get("commit") == PIN for k, v in meta.items() if k not in ("google", "upstream", "pinned")
    ):
        meta["pinned"]["name"] = "上游固定 " + PIN[:8]
    return meta
