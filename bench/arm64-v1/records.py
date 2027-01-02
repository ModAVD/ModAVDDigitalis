"""Offline evidence archive. Deduplicate only byte-identical, already-compressed captures."""

import hashlib
import os
import re
import tempfile
import zipfile
from datetime import datetime
from pathlib import Path

from cpu.workloads import require

VIEWS = (
    "issue.md",
    "comment.md",
    "report.html",
    "summary.json",
    "summary.csv",
    "workloads.csv",
    "accuracy.csv",
    "coremark.csv",
    "coremark.txt",
    "instructions.csv",
    "fpsr.csv",
    "changes.csv",
)
RAW_NAME = re.compile(
    r"raw/(?:plan\.json|hardware\.json|0[123]-(?:google|candidate|upstream|pinned|v\d+\.\d+\.\d+)"
    r"\.(?:cpu\.json|acc\.(?:json|suite\.bin\.xz|fma\.bin\.xz)))"
)
NOTE = """Digitalis ARM64 CPU v1

先解压并打开 report.html 浏览，或将 summary.json 导入另一份离线报告。
要复核原始记录，在同版测试脚本目录运行以下命令。

python -B bench.py verify "<原始 ZIP 路径>" --out "<新结果目录>"

raw.sha256 为每次独立采集保存文件名和 SHA-256。
raw/ 中的 JSON 按冷启动分别保存。相同的 XZ 文件只在 captures/ 下保存一份，
以 SHA-256 命名。verify 会还原所有捕获，核对原始摘要并重新生成报告。
报告不含模拟器磁盘和日志。归档内的程序输出只作数据读取，无需执行。
"""


def index_digest(hashes):
    return hashlib.sha256(hashes.encode("utf-8")).hexdigest()


def filename(data):
    date = datetime.fromisoformat(data["env"]["date"]).strftime("%Y%m%d-%H%M%S")
    token = index_digest(data["raw_hashes"]) if "raw_hashes" in data else data["record_id"]
    require(re.fullmatch("[0-9a-f]{64}", token), "Invalid raw record ID")
    return f"Digitalis-v1-{date}-{token[:8]}.zip"


def entries(text):
    seen = set()
    for line in text.splitlines():
        digest, sep, name = line.partition("  ")
        require(
            sep
            and re.fullmatch("[0-9a-f]{64}", digest)
            and RAW_NAME.fullmatch(name)
            and name not in seen
            and len(name) < 120,
            "Invalid raw index",
        )
        seen.add(name)
        yield name, digest, "captures/" + digest + ".xz" if name.endswith(".xz") else name
    require("raw/plan.json" in seen, "Empty archive")


def pack(folder, data):
    name = filename(data)
    index = data["raw_hashes"]
    stamp = datetime.fromisoformat(data["env"]["date"]).timetuple()[:6]
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        path = Path(tmp) / name
        with zipfile.ZipFile(path, "x") as z:

            def add(key, buf):
                info = zipfile.ZipInfo(key, stamp)
                info.external_attr = 0o100644 << 16
                method = zipfile.ZIP_STORED if key.endswith(".xz") else zipfile.ZIP_DEFLATED
                z.writestr(info, buf, compress_type=method, compresslevel=6)

            add("README.txt", NOTE.encode("utf-8"))
            add("raw.sha256", index.encode("utf-8"))
            for file in VIEWS:
                add(file, (folder / file).read_bytes())
            written = set()
            for file, digest, stored in entries(index):
                if stored in written:
                    continue
                buf = (folder / file).read_bytes()
                require(hashlib.sha256(buf).hexdigest() == digest, "Raw data changed during export")
                add(stored, buf)
                written.add(stored)
        with zipfile.ZipFile(path) as z:
            require(z.testzip() is None, "Exported ZIP did not pass its CRC check")
        os.replace(path, folder / name)
    return folder / name


def restore(archive, destination):
    """Recreate only the raw records inside a new folder. Never import generated HTML or scripts."""
    require(not destination.exists(), "Choose a new output directory")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp, zipfile.ZipFile(archive) as z:
        dest = Path(tmp) / "restored"
        (dest / "raw").mkdir(parents=True)
        files = z.infolist()
        require(len(files) == len(set(z.namelist())) and len(files) < 5000, "Invalid ZIP member list")
        require(z.getinfo("raw.sha256").file_size < 1024 * 1024, "Raw index too large")
        index = z.read("raw.sha256").decode("utf-8")
        remaining = 2 * 1024**3
        for file, digest, stored in entries(index):
            size = z.getinfo(stored).file_size
            remaining -= size
            require(size < 24 * 1024**2 and remaining >= 0, "Record too large")
            buf = z.read(stored)
            require(hashlib.sha256(buf).hexdigest() == digest, "ZIP member differs from its raw index")
            with (dest / file).open("xb") as f:
                f.write(buf)
        (dest / "raw.sha256").write_bytes(index.encode("utf-8"))
        require(not destination.exists(), "Output directory was created during restoration")
        dest.rename(destination)
    return destination
