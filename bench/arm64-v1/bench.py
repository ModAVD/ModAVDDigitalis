#!/usr/bin/env python3
"""Run a fixed ARM64 comparison on a new, isolated ModAVD instance, or verify a previous run."""

import argparse
import hashlib
import json
import lzma
import os
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
from datetime import datetime
from pathlib import Path

if __name__ == "__main__" and sys.flags.isolated:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

import packages
import records
import runner
from accuracy import check
from cpu import workloads
from cpu.workloads import require
from limits import PROTOCOL
from runner import log

HERE = Path(__file__).resolve().parent


def inputs():
    if (
        not (check.DATA / "suite-qemu.bin.xz").exists()
        or not (workloads.HERE / "bin/bench-aarch64").exists()
    ):
        raise ValueError(
            "Missing v1 inputs. Run prepare.py with the benchmark ZIP or rebuild as described in README.md."
        )
    workloads.local_check()
    for name in check.COUNTS:
        check.reference(name)
        require(
            packages.sha(check.ROOT / "bin" / name) == check.PINS["reference"][name]["android"],
            "Accuracy executable changed",
        )
    spec = dict(
        profile=runner.PROFILE,
        tests=workloads.WORK,
        boots=runner.NBOOT,
        pairs=workloads.PAIRS,
        trials=workloads.TRIALS,
        warmup=workloads.WARMUP,
        loops=workloads.LOOPS,
        validate_seed="0x3415",
        mask=workloads.CPU_MASK,
        settle=runner.SETTLE,
        binaries=workloads.DIGESTS,
        expected=workloads.EXPECTED,
        reference=check.PINS,
    )
    digest = hashlib.sha256(json.dumps(spec, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    require(digest == PROTOCOL, "Benchmark inputs changed. Restore the v1 files before measuring.")
    return spec, digest


def clean_private(folder):
    # On Windows a just-stopped process can briefly keep its executable locked.
    require(
        folder.name.startswith(".private-") and not folder.is_symlink(), "Invalid temporary directory"
    )
    for attempt in range(4):
        try:
            shutil.rmtree(folder)
            return
        except FileNotFoundError:
            if not folder.exists():
                return
        except OSError:
            pass
        if attempt < 3:
            time.sleep(attempt + 1)
    log("临时副本仍被占用，已保留 " + str(folder) + "。不要上传此目录。继续生成本地报告。")


def run(args):
    spec, protocol = inputs()
    reference = None
    if args.reference:
        import report

        reference = report.load_summary(args.reference)
        require(reference.get("record_id"), "A reference needs the original record ID")
    source = args.root.resolve(strict=True)
    sdk = args.sdk or source / "sdk"
    if not args.sdk and not sdk.exists() and (source / "mas-avd.json").is_file():
        ref = json.loads((source / "mas-avd.json").read_bytes()).get("sdkRoot")
        if ref:
            sdk = source / ref
    sdk = sdk.resolve(strict=True)
    if args.cpus:
        require(sys.platform.startswith("linux"), "--cpus is a Linux option")
        mask = set()
        for item in args.cpus.split(","):
            r = list(map(int, item.split("-")))
            require(len(r) <= 2 and 0 <= r[0] <= r[-1] < 65536, "Invalid CPU list")
            mask.update(range(r[0], r[-1] + 1))
        require(
            len(mask) >= 4 and mask <= os.sched_getaffinity(0),
            "Use at least four available logical CPUs",
        )
        os.sched_setaffinity(0, mask)
    catalog = packages.stable(args.locked or args.offline)
    selected = packages.select(catalog, args.versions, args.all, args.upstream, args.new is not None)
    out = (args.out or Path("digitalis-" + datetime.now().strftime("%Y%m%d-%H%M%S"))).resolve()
    require(not out.is_relative_to(sdk), "Choose an output folder outside the SDK")
    out.mkdir(mode=0o700, parents=True, exist_ok=False)
    raw = out / "raw"
    raw.mkdir()
    cache = (args.cache or (Path.home() / ".cache" / "modavd-bench" / "releases")).resolve()
    private = Path(tempfile.mkdtemp(prefix=".private-", dir=out))
    components = private / "components"
    log("准备并校验组件，结果写到 " + str(out))
    meta = packages.prepare(components, selected, cache, args.offline, args.pinned, args.new)
    order = runner.plan(meta.keys())
    lab = runner.Lab(private / "lab", private / "logs", runner.select_base())
    success = False
    try:
        log("复制测试 SDK，创建独立空白实例")
        env = lab.stage(source, sdk)
        runner.write(
            raw / "plan.json", dict(spec=spec, protocol=protocol, env=env, components=meta, order=order)
        )
        lab.create()
        runner.write(raw / "hardware.json", runner.hardware(lab.directory))
        seen = set()
        for leg, batch in enumerate(order):
            for key in batch:
                state = lab.collect(key, leg, components, meta[key], raw)
                require(state["boot"] not in seen, "Expected a distinct cold boot")
                seen.add(state["boot"])
        success = True
    finally:
        stopped = all(runner.port_free(lab.base + i) for i in (0, 1, 2))
        if lab.created and stopped:
            lab.shutdown_servers()
        if success and stopped and not args.keep_lab:
            clean_private(private)
        else:
            log("本地排障目录保留在 " + str(private) + "，请勿上传此目录")
    summarize(out)
    if reference is not None:
        report.compare_data([reference, report.load_summary(out)], out / "comparison")
        log("带跨机对照的评论草稿已保存到 " + str(out / "comparison" / "update.md"))


def summarize(out):
    import report

    data = report.make(out)
    report.export(data, out)
    log("已复核原始输出并生成报告，未执行任何发布操作。" + str(out / "issue.md"))


def main():
    if sys.version_info < (3, 11):
        raise SystemExit("Please use Python 3.11 or newer")
    parser = argparse.ArgumentParser(description=__doc__)
    cmd = parser.add_subparsers(dest="action", required=True)
    r = cmd.add_parser("run", help="测本机 Google 官转与最近两个正式版")
    inherited = os.environ.get("MODAVD_ROOT") or None
    r.add_argument(
        "--root",
        type=Path,
        default=inherited,
        required=not inherited,
        help="ModAVD 安装根目录，默认取 MODAVD_ROOT，仅读取程序和 SDK",
    )
    r.add_argument("--sdk", type=Path, help="可选的外部 Android SDK 目录")
    r.add_argument("--out", type=Path, help="新的结果目录，默认以本地日期时间命名")
    r.add_argument(
        "--reference", type=Path, help="用另一台机器或上一次运行的 summary.json 同时生成跨机对照"
    )
    choice = r.add_mutually_exclusive_group()
    choice.add_argument("--versions", nargs="+", help="指定正式版，按旧到新列出")
    choice.add_argument("--all", action="store_true", help="所有正式版")
    r.add_argument("--new", type=Path, help="额外测试本地候选组件 ZIP，默认对照最近正式版")
    r.add_argument("--upstream", action="store_true", help="加入固定的上游 Android 17 发布包")
    r.add_argument("--pinned", type=Path, help="额外加入按同源提交构建的未修改上游 tar.gz")
    r.add_argument("--locked", action="store_true", help="使用随脚本固定的版本列表")
    r.add_argument("--offline", action="store_true", help="只读本地压缩包，使用随脚本固定的版本列表")
    r.add_argument("--cache", type=Path, help="指定已下载压缩包目录")
    r.add_argument("--keep-lab", action="store_true", help="成功后保留本轮私有排障目录")
    r.add_argument("--cpus", help="Linux 宿主逻辑 CPU 列表，如 8-15,24-31")
    v = cmd.add_parser("verify", help="离线复核原始数据并重建报告")
    v.add_argument("directory", type=Path, help="结果目录或 Digitalis-v1-*.zip 原始记录包")
    v.add_argument("--out", type=Path, help="复核记录包时使用的新目录")
    c = cmd.add_parser("compare", help="比较多个同标准的本机报告")
    c.add_argument("directories", nargs="+", type=Path)
    c.add_argument("--out", type=Path, required=True)
    a = parser.parse_args()
    if a.action == "run":
        run(a)
    elif a.action == "verify":
        path = a.directory.resolve(strict=True)
        if path.is_file():
            out = (a.out or path.with_suffix("")).resolve()
            path = records.restore(path, out)
        else:
            require(a.out is None, "--out only applies when restoring a ZIP")
        summarize(path)
    else:
        import report

        report.compare(a.directories, a.out)


if __name__ == "__main__":
    try:
        # Let a normal termination request unwind collect() and stop the test AVD.
        signal.signal(signal.SIGTERM, signal.default_int_handler)
        main()
    except KeyboardInterrupt:
        raise SystemExit(130) from None
    except (
        OSError,
        RuntimeError,
        ValueError,
        subprocess.SubprocessError,
        zipfile.BadZipFile,
        tarfile.TarError,
        lzma.LZMAError,
    ) as e:
        raise SystemExit(str(e)) from e
    except (KeyError, TypeError, IndexError, AttributeError, StopIteration) as e:
        raise SystemExit(f"Incomplete or incompatible input ({type(e).__name__} {e})") from e
