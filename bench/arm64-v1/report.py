"""Verify runs, compute fixed metrics and generate reviewable local artefacts."""

import csv
import json
import re
from datetime import datetime
from pathlib import Path
from statistics import geometric_mean as geomean
from statistics import median

import packages
import records
import runner
from accuracy import check, details
from cpu import workloads as w
from cpu.workloads import require
from limits import CONFIG, KNOWN_GOOGLE, KNOWN_RUNNERS, PIN_MANIFEST

TESTS = list(w.LABELS)
N = len(TESTS) * w.PAIRS * w.TRIALS * runner.NBOOT


def read(path):
    return json.loads(Path(path).read_bytes())


def gm(xs):
    values = list(xs)
    return values[0] if len(set(values)) == 1 else geomean(values)


def speed(reference, current):
    """Percentage speed for the same work, using elapsed time as inverse throughput."""
    require(reference.keys() == current.keys(), "Workload mismatch")
    return {name: 100.0 * (reference[name] / current[name]) for name in reference}


def valid_version(v):
    return v in {"google", "pinned", "upstream", "candidate"} or packages.TAG.fullmatch(v)


def verify_capture(raw, key, leg, component, used_boots, crcs):
    label = f"{leg + 1:02d}-{key}"
    cpu = read(raw / (label + ".cpu.json"))
    meta = cpu["meta"]
    acc = check.verify(raw / (label + ".acc.json"))
    require(
        cpu["version"] == key and cpu["leg"] == leg and cpu["profile"] == runner.PROFILE,
        "Run ID mismatch",
    )
    require(packages.SHA.fullmatch(meta["boot"]) and meta["boot"] not in used_boots, "Duplicate boot")
    used_boots.add(meta["boot"])
    for k in ["bridge", "bridge_sha256", "fingerprint", "flags", "ro_flags"]:
        require(acc[k] == meta[k], f"{label} CPU and accuracy disagree on {k}")
    require(acc["qemu"] == check.PINS["version"], "Unexpected QEMU reference")
    require(
        all(packages.SHA.fullmatch(meta[k]) for k in ("bridge_sha256", "runner")),
        f"{label} invalid runtime library hash",
    )
    require(
        all(meta["config"].get(k) == v for k, v in CONFIG.items())
        and meta["online"] == "0-3"
        and meta["size"].splitlines()[-1].endswith("1280x720")
        and meta["density"].splitlines()[-1].endswith(" 240"),
        "Guest layout changed",
    )
    require(
        acc["suite"]["exit_code"] == 0 and acc["fma"]["exit_code"] in (0, 1), "Incorrect program status"
    )
    if key == "google":
        require(
            meta["bridge"] == "libndk_translation.so"
            and meta["bridge_sha256"] == KNOWN_GOOGLE.get(meta["build"], meta["bridge_sha256"])
            and meta["runner"] == KNOWN_RUNNERS.get(meta["build"], meta["runner"]),
            "Missing stock bridge",
        )
    else:
        require(
            meta["bridge"] == "libberberis_arm64.so"
            and meta["bridge_sha256"] == component["bridge"]
            and meta["runner"] == component["runner"],
            f"{label} wrong bridge or runner",
        )
    has_fma = "fma" in meta["features"]
    failed = w.validate_rows(cpu["results"], has_fma)
    expected_order = [
        (pair, group, mode)
        for pair in range(w.PAIRS)
        for group in w.WORK
        for mode in (("native", "arm") if ((pair in (0, 3)) != (leg % 2 == 1)) else ("arm", "native"))
    ]
    require(
        [(e["process"], e["test"], e["mode"]) for e in cpu["results"]] == expected_order,
        "Unexpected sample order",
    )
    require(failed == cpu["failures"], f"{label} workload checks were changed")
    expected = [("arm", False)]
    if key == "google":
        expected.append(("native", False))
    if leg == 2:
        expected += [(m, True) for m, _ in expected]
    require(
        [(c["mode"], c["validation"]) for c in cpu["coremark"]] == expected,
        "Missing or unexpected CoreMark runs",
    )
    for core in cpu["coremark"]:
        mode, validation, loops = core["mode"], core["validation"], core["loops"]
        require(
            loops in [w.LOOPS[mode] * k for k in (1, 2, 4)]
            and w.parse_core(core["raw"], mode, loops, validation) == core,
            "Incorrect CoreMark record",
        )
        key_crc = (validation, loops)
        require(
            crcs.setdefault(key_crc, core["crc"]) == core["crc"], "CoreMark CRC mismatch across runs"
        )
    for e in cpu["results"]:
        if e["test"] == "pixel":
            choices = ["backend neon"] if e["mode"] == "arm" else ["backend avx2", "backend baseline"]
            require(e["backend"] in choices, "Incorrect pixel backend")
    return cpu, acc


def summarize_times(cpus, mode):
    """Median within each process, then over all processes across the three cold boots."""
    per_boot, all_processes = [], {t: [] for t in TESTS}
    for cpu in cpus:
        current = {t: [] for t in TESTS}
        for e in cpu["results"]:
            if e["mode"] != mode:
                continue
            for j, t in enumerate(w.WORK[e["test"]]):
                rows = e["rows"][w.WARMUP :]
                ns = median(row[j] for row in rows)
                if not ns:
                    require(mode == "native" and t == "fma", "Unexpected missing time")
                    continue
                current[t].append(ns)
                all_processes[t].append(ns)
        require(
            all(
                len(vals) == w.PAIRS or (t == "fma" and mode == "native" and not vals)
                for t, vals in current.items()
            ),
            "Missing processes",
        )
        per_boot.append({k: median(v) for k, v in current.items() if v})
    aggregate = {k: median(v) for k, v in all_processes.items() if v}
    cores = [
        c["ips"] for cpu in cpus for c in cpu["coremark"] if c["mode"] == mode and not c["validation"]
    ]
    return dict(ns=aggregate, boots=per_boot, core_runs=cores, core=median(cores) if cores else None)


def reduce_rows(groups, components):
    summary = {k: {m: summarize_times([f[0] for f in v], m) for m in w.ABI} for k, v in groups.items()}
    reference = summary["google"]["arm"]
    base_native = summary["google"]["native"]
    rows = []
    for key in [*groups, "native"]:
        native = key == "native"
        mode = "native" if native else "arm"
        group = "google" if native else key
        cur = summary[group][mode]
        paired = summary[group]["native"]
        entries = groups[group]
        meta = entries[0][0]["meta"]
        failed = [f for cpu, acc in entries for f in cpu["failures"] if f["mode"] == mode]
        require(
            not any(f["mode"] == "native" for cpu, acc in entries for f in cpu["failures"]),
            f"{group}: native checks failed, cannot score this host",
        )
        ref = {k: reference["ns"][k] for k in cur["ns"]}
        pct = speed(ref, cur["ns"])
        paired_pct = speed(paired["ns"], {k: cur["ns"][k] for k in paired["ns"]})
        boot_pct = [
            gm(speed({k: a[k] for k in b}, b).values())
            for a, b in zip(reference["boots"], cur["boots"], strict=True)
        ]
        accs = [a for _, a in entries]
        stable = all(all(a[t]["sha256"] == accs[0][t]["sha256"] for t in ("suite", "fma")) for a in accs)
        ok = not failed
        nproc = len(entries) * w.PAIRS
        rows.append(
            dict(
                id=key,
                name="x86_64 原生" if native else components[key]["name"],
                speed=gm(pct.values()) if ok else None,
                eff=gm(paired_pct.values()) if ok else None,
                count=len(pct),
                eff_count=len(paired_pct),
                pct=pct if ok else {},
                checks=None if native else nproc * w.TRIALS * len(TESTS) - len(failed),
                checks_total=None if native else nproc * w.TRIALS * len(TESTS),
                failures=failed,
                ns=cur["ns"],
                paired_ns=paired["ns"],
                per_boot=cur["boots"],
                runs=boot_pct if ok else [],
                native_speed=None if native else gm(speed(base_native["ns"], paired["ns"]).values()),
                core=cur["core"],
                core_runs=cur["core_runs"],
                core_pct=100 * cur["core"] / reference["core"],
                bridge=None if native else meta["bridge_sha256"],
                runner=None if native else meta["runner"],
                manifest=None if native else components[key].get("manifest"),
                reproducible=None if native else stable,
                suite=None if native else accs[0]["suite"],
                fma=None if native else accs[0]["fma"],
                accuracies=[]
                if native
                else [{name: a[name] for name in ("suite", "fma")} for a in accs],
            )
        )
    require(rows[0]["speed"] == 100, "Invalid Google reference")
    return rows


def raw_hashes(out):
    raw = out / "raw"
    require(raw.is_dir() and not raw.is_symlink(), "Results must include a raw directory")
    files = sorted(f for f in raw.iterdir() if not f.name.startswith("."))
    require(
        all(
            not f.is_symlink() and f.is_file() and re.fullmatch(r"[A-Za-z0-9.-]+", f.name) for f in files
        ),
        "Unexpected raw entry",
    )
    hashes = "".join(f"{packages.sha(f)}  raw/{f.name}\n" for f in files)
    dest = out / "raw.sha256"
    if dest.exists():
        require(
            dest.read_text(encoding="utf-8") == hashes, "Raw records differ from their original hashes"
        )
    return hashes


def make(out):
    from bench import inputs

    hashes = raw_hashes(out)
    raw = out / "raw"
    plan = read(raw / "plan.json")
    spec, digest = inputs()
    require(plan["spec"] == spec and plan["protocol"] == digest, "Profile or executable mismatch")
    components = plan["components"]
    require(
        all(valid_version(k) for k in components)
        and any(packages.TAG.fullmatch(k) or k == "candidate" for k in components),
        "Invalid component names",
    )
    require(plan["order"] == runner.plan(components.keys()), "Invalid schedule")
    names = {
        f"{i:02d}-{k}.{ext}"
        for i in range(1, runner.NBOOT + 1)
        for k in components
        for ext in ("cpu.json", "acc.json", "acc.suite.bin.xz", "acc.fma.bin.xz")
    }
    names.add("plan.json")
    env = dict(plan["env"])
    if (raw / "hardware.json").is_file():
        names.add("hardware.json")
        extra = read(raw / "hardware.json")
        require(
            set(extra) == {"l3_mib", "next_build", "hypervisor", "gpu"}, "Unexpected hardware fields"
        )
        env.update(extra)
    require(
        {p.name for p in raw.iterdir() if not p.name.startswith(".")} == names,
        "Missing or unexpected raw captures",
    )
    for key, item in components.items():
        if key in packages.LOCK:
            for field in ("manifest", "sha256", "tag"):
                require(item[field] == packages.LOCK[key][field], f"{key} has an unexpected {field}")
        if key == "pinned":
            require(item["commit"] == packages.PIN and item["manifest"] == PIN_MANIFEST, "Incorrect pin")
        if key != "google":
            require(
                all(packages.SHA.fullmatch(item[k]) for k in ("manifest", "sha256", "bridge", "runner")),
                "Invalid digest",
            )
    builds = {k: [] for k in components}
    seen, crcs, boots, common = set(), {}, [], {}
    prev_end = None
    for leg, order in enumerate(plan["order"]):
        for key in order:
            cpu, acc = verify_capture(raw, key, leg, components[key], seen, crcs)
            start, end = (datetime.fromisoformat(cpu[k]) for k in ("start", "end"))
            require(
                start < end and (prev_end is None or start >= prev_end),
                "Out-of-order or overlapping measurements",
            )
            prev_end = end
            m = cpu["meta"]
            for field in (
                "features",
                "build",
                "fingerprint",
                "size",
                "density",
                "kernel",
                "flags",
                "ro_flags",
                "online",
                "config",
            ):
                require(
                    common.setdefault(field, m[field]) == m[field], f"Guest {field} differs between runs"
                )
            for e in cpu["results"]:
                if e["test"] == "pixel" and e["mode"] == "native":
                    require(
                        common.setdefault("pixel", e["backend"]) == e["backend"],
                        "Native pixel backend changed",
                    )
            if builds[key]:
                for field in ("bridge_sha256", "runner"):
                    require(builds[key][0][0]["meta"][field] == m[field], f"{key} changed between boots")
            builds[key].append((cpu, acc))
            boots.append(
                dict(
                    leg=leg + 1,
                    component=key,
                    start=cpu["start"],
                    end=cpu["end"],
                    boot=m["boot"],
                    samples=cpu["coremark"],
                    checks=len(cpu["failures"]),
                )
            )
    data = dict(
        profile=runner.PROFILE,
        protocol=digest,
        env=env,
        guest=common,
        raw_hashes=hashes,
        components=components,
        order=plan["order"],
        tests=w.LABELS,
        boots=boots,
        rows=reduce_rows(builds, components),
    )
    data["instructions"], data["fpsr"], data["changes"] = details.analyze(
        raw, data["rows"], *compare_pair(data)
    )
    return data


def ratio(n, total):
    return 100.0 * n / total


def core_spread(row):
    return ratio(max(row["core_runs"]) - min(row["core_runs"]), row["core"])


def pct(x, digits=2):
    return f"{x:.{digits}f}%" if x is not None else "—"


def matches(row, what="suite", kind="exact", count=False):
    if row[what] is None:
        return "—"
    stats = [a[what] for a in row["accuracies"]]
    lo, hi = min(d[kind] for d in stats), max(d[kind] for d in stats)
    total = stats[0]["total"]
    if hi == lo:
        rate = pct(ratio(lo, total))
        return f"{lo:,}（{rate}）" if count else rate
    return f"{pct(ratio(lo, total))}–{pct(ratio(hi, total))}"


def clean(value):
    """Plain-text values for Markdown with no embedded links, mentions or HTML."""
    return re.sub(r"[<>|\[\]@\r\n`]", " ", str(value)).strip()


def version_link(row, components):
    key = row["id"]
    name = clean(row["name"])
    if packages.TAG.fullmatch(key):
        return f"[{name}](https://github.com/{packages.REPO}/releases/tag/{key})"
    if key == "upstream":
        tag = components[key]["tag"]
        return f"[{name}](https://github.com/{packages.UPSTREAM}/releases/tag/{tag})"
    if key == "pinned":
        return f"[{name}](https://github.com/DigitalisX64/platform_frameworks_libs_binary_translation/tree/{packages.PIN})"
    return name


def compare_pair(data):
    variants = [r for r in data["rows"] if packages.TAG.fullmatch(r["id"]) or r["id"] == "candidate"]
    return variants[-2:] if len(variants) > 1 else [data["rows"][0], variants[-1]]


def brief(data):
    ref, new = compare_pair(data)
    if new["speed"] is None or ref["speed"] is None:
        return "存在负载输出校验差异，相应版本不参与综合速度比较。"
    load_change = (new["speed"] / ref["speed"] - 1) * 100
    core_change = (new["core"] / ref["core"] - 1) * 100
    name = clean(new["name"])
    s = [
        f"{name} 的 19 项综合速度为 Google 官转的 **{pct(new['speed'])}**，转译效率 **{pct(new['eff'])}**，CoreMark 为官转的 **{pct(new['core_pct'])}**。"
    ]
    if ref["id"] != "google":
        s.append(
            f"与 {clean(ref['name'])} 相比，综合速度变化 {load_change:+.2f}%，CoreMark 变化 {core_change:+.2f}%。"
        )
    if new["reproducible"] and ref["reproducible"]:
        change = (new["suite"]["exact"] - ref["suite"]["exact"]) / 7680
        if abs(change) >= 0.005:
            s.append(f"主套件严格一致率变化 {change:+.2f} 个百分点。")
        elif new["suite"]["sha256"] == ref["suite"]["sha256"]:
            s.append("这两版的主套件输出逐字节相同。")
    return "".join(s)


def overview(data, full):
    lines = [
        "| 转译器 | 19 项综合 | 相对官转 | 转译效率 | CoreMark 次/秒 | CoreMark 相对官转 | 结果位 | 结果位 + FPSR | FMA 严格 |",
        "|:--|:--|--:|--:|--:|--:|--:|--:|--:|",
    ]
    rows = data["rows"]
    # Each block is 10 percentage points. Exact values are printed separately.
    for r in rows:
        v = r["speed"]
        bar = "—"
        if v is not None and r["id"] != "native":
            n = min(50, round(v / 10))
            bar = "`" + "█" * min(n, 10) + "░" * max(0, 10 - n) + "▏" + "█" * max(0, n - 10) + "`"
        if r["id"] == "native":
            bar = "原生参考"
        name = version_link(r, data["components"]) if full else clean(r["name"])
        lines.append(
            f"| {name} | {bar} | **{pct(v)}** | {pct(r['eff'])} | {r['core']:,.0f} | {pct(r['core_pct'])} | "
            f"{matches(r, 'suite', 'value')} | {matches(r)} | {matches(r, 'fma')} |"
        )
    return "\n".join(lines)


def detail_table(data):
    rows = data["rows"]
    parts = ["<details><summary>19 项相对速度与绝对耗时（毫秒）</summary>\n"]
    for mode in ("pct", "ns"):
        parts += [
            "**"
            + (
                "相对本机 Google 官转，越大越快"
                if mode == "pct"
                else "每项耗时中位数，单位 ms，越小越快"
            )
            + "**\n",
            "| 负载 | " + " | ".join(clean(r["name"]) for r in rows) + " |",
            "|:--|" + "--:|" * len(rows),
        ]
        for t, title in data["tests"].items():
            cells = []
            for r in rows:
                x = r[mode].get(t)
                cells.append("—" if x is None else pct(x, 1) if mode == "pct" else f"{x / 1e6:.4f}")
            parts.append("| " + title + " | " + " | ".join(cells) + " |")
        parts.append("")
    parts += ["</details>"]
    return "\n".join(parts)


def compact_affinity(e):
    mask = clean(e["affinity"])
    if not re.fullmatch(r"\d+(,\d+)*", mask):
        return mask
    groups = []
    for i in sorted({int(k) for k in mask.split(",")}):
        if groups and groups[-1][1] + 1 == i:
            groups[-1][1] = i
        else:
            groups.append([i, i])
    return ",".join(str(i) if i == j else f"{i}-{j}" for i, j in groups)


def cache_text(e):
    values = e.get("l3_mib", [])
    return " + ".join(f"{v:g} MiB" for v in values)


def env_lines(data):
    e, g = data["env"], data["guest"]
    features = "、".join(k.upper() for k in ["avx2", "fma", "bmi1", "bmi2"] if k in g["features"])
    where = compact_affinity(e)
    cache = f"，对应三级缓存 {cache_text(e)}" if e.get("l3_mib") else ""
    host = [clean(e.get("hypervisor", "")), *map(clean, e.get("gpu", []))]
    hardware = " · ".join(s for s in host if s)
    device = [f"- {hardware}。"] if hardware else []
    rev = clean(e["emulator"]) + (f"-{clean(e['next_build'])}" if e.get("next_build") else "")
    return [
        f"- {clean(e['date'][:10])} · {clean(e['cpu'])} · {e['logical_cpu']} 逻辑核 · {e['ram']} GiB · {clean(e['os'])}。",
        f"- 宿主 CPU 亲和性 `{where}`{cache}，电源策略 `{clean(e['power'])}`。客体特性含 {features or '见原始记录'}，计时进程固定在 vCPU 2。",
        *device,
        f"- ModAVD {clean(e['manager'])} · Next Emulator {rev} · SDK Emulator {clean(e['sdk'])} · platform-tools {clean(e['tools'])} · Python {clean(e['python'])}。",
        f"- Android 17 Google Play x86_64 · API 37 rev.{clean(e['image'])} · build {clean(g['build'])} · 内核 `{clean(g['kernel'])}`。",
        f'- 新建空白实例，4 vCPU、4 GiB、16 GiB 数据盘、1280 × 720、240 dpi、60 Hz、GPU {clean(g["config"]["hw.gpu.mode"])}。无头冷启动，不加载快照和执行桥。各组统一设置 `next_kernelsu = "on"`。',
        f"- `ro.berberis.flags={clean(g['ro_flags'])}`，`berberis.flags` 为 {clean(g['flags']) or '空'}。计时程序使用 Android Clang 22.0.1 r584948b、`-O3`，原生像素路径为 {clean(g['pixel'].removeprefix('backend ').upper())}。",
        f"- 固定测试配置 {data['profile']}，校验摘要 `{data['protocol']}`。每次冷启动都核对实际转译库和 ARM64 运行器。",
    ]


def markdown(data, full=True):
    e = data["env"]
    rows = data["rows"]
    names = {r["id"]: r for r in rows}
    trial_count = rows[0]["checks_total"]
    out = [f"## {clean(e['cpu'])} · {clean(e['date'][:10])}\n", brief(data), ""]
    if full and ("pinned" in names or "upstream" in names):
        controls = ["基准为 Android 系统自带的 `libndk_translation.so`。"]
        if "upstream" in names:
            controls.append("上游发布是 Digitalis 的原始预编译版。")
        if "pinned" in names:
            same = all(
                v.get("commit") == packages.PIN
                for k, v in data["components"].items()
                if k not in ("google", "upstream", "pinned")
            )
            base = "与本批正式版相同的转译器源码" if same else "固定的 29380704 转译器源码"
            controls.append(f"上游 29380704 使用{base}重新构建，未应用 ModAVD 补丁。")
        out += ["".join(controls), ""]
    out += [
        overview(data, full),
        "",
        "综合条每格约 10%，分隔线为官转 100%。转译效率是同轮 ARM64 吞吐占原生 x86_64 的百分比。原生行取官转组的 x86_64 对照。",
        "",
    ]
    if rows[-1]["count"] < 19:
        out.append(
            "客体没有原生 FMA，原生行和转译效率只比较其余 18 项。各转译器的相对官转速度仍按全部 19 项计算。"
        )
    failed = [r for r in rows[:-1] if r["failures"]]
    if failed:
        out.append(
            "出现输出差异的版本不计入 19 项综合速度。"
            + "，".join(f"{clean(r['name'])} 通过 {r['checks']}/{trial_count}" for r in failed)
            + "。"
        )
    else:
        out.append(f"每种转译器的负载校验均通过 {trial_count:,}/{trial_count:,}，包含预热轮。")
    out.append(
        "指令一致率以 QEMU AArch64 11.1.4 为软件参考。主套件 768,000 组，另测 65,536 组 FMA。严格一致要求结果位和浮点状态寄存器 FPSR 全部相同。"
    )
    out += ["", "本次测量是热循环 CPU 吞吐，不能据此推算游戏帧率、启动速度或应用出错率。"]
    out += ["", "### 版本差异与波动", ""]
    prev, new = compare_pair(data)
    if new["speed"] is not None:
        v = list(new["pct"].items())
        wins = sum(val > 100 for t, val in v)
        hi, lo = max(v, key=lambda x: x[1]), min(v, key=lambda x: x[1])
        out.append(
            f"- {clean(new['name'])} 有 {wins}/19 项高于官转。相对速度最高的是{w.LABELS[hi[0]]}（{pct(hi[1])}），最低的是{w.LABELS[lo[0]]}（{pct(lo[1])}）。"
        )
        slower = sorted(((t, x) for t, x in v if x < 100), key=lambda p: p[1])
        if slower:
            label = "低于官转的项目有" if len(slower) <= 5 else "相对官转最慢的五项为"
            out.append(
                "- "
                + label
                + "、".join(f"{w.LABELS[t]}（{pct(x, 3 if x > 99.99 else 2)}）" for t, x in slower[:5])
                + "。"
            )
        if prev["id"] != "google" and prev["speed"] and len(new["runs"]) == runner.NBOOT:
            deltas = [(v / u - 1) * 100 for u, v in zip(prev["runs"], new["runs"], strict=True)]
            series = "、".join(f"{x:+.2f}%" for x in deltas)
            out.append(
                f"- {clean(new['name'])} 对 {clean(prev['name'])} 的三轮综合速度分别变化 {series}。"
            )
        for k in ["upstream", "pinned"]:
            if k in names and names[k]["speed"] is not None:
                r = names[k]
                out.append(
                    f"- 对比{clean(r['name'])}，{clean(new['name'])} 的综合速度变化 {(new['speed'] / r['speed'] - 1) * 100:+.2f}%，CoreMark 变化 {(new['core'] / r['core'] - 1) * 100:+.2f}%。"
                )
    if {"v1.2.0", "v1.2.2"} <= names.keys():
        old, other = names["v1.2.0"], names["v1.2.2"]
        if old["manifest"] == other["manifest"] and old["speed"] and other["speed"]:
            out.append(
                f"- v1.2.0 与 v1.2.2 的 74 个文件完全相同，两次独立测试综合速度相差 {abs(other['speed'] / old['speed'] - 1) * 100:.2f}%。这是本机波动的一个参照。"
            )
    ctrl = [r["native_speed"] for r in rows[:-1]]
    out.append(
        f"- 各组原生 x86_64 速度为官转组原生的 {pct(min(ctrl))}–{pct(max(ctrl))}。小幅差距请结合各轮波动判断。"
    )
    if not all(r["reproducible"] for r in rows[:-1]):
        out.append("- 部分版本指令输出未能逐字节复现，表中列出各轮范围，原始记录按轮保留。")
    change = data.get("changes")
    if new.get("missing_qc"):
        g = new["suite"]["groups"]["int"]
        out.append(
            f"- {clean(new['name'])} 的整数样本中，{g['value']:,}/{g['total']:,} 组结果位相同。其中 {new['missing_qc']:,} 组仅缺少 FPSR.QC 饱和标志。详见 `fpsr.csv`。"
        )
    if change:
        c = change["totals"]
        if c["changed"]:
            out += [
                f"- 从 {clean(prev['name'])} 到 {clean(new['name'])}，主套件新增严格匹配 {c['strict_gained']:,} 组，原来匹配而本次不匹配的有 {c['strict_lost']:,} 组。新增严格匹配中，{c['flags_only_gained']:,} 组只修正了 FPSR。"
            ]
            out += [
                f"- 单看结果位，新增匹配 {c['bits_gained']:,} 组，减少 {c['bits_lost']:,} 组。{clean(new['name'])} 仍有 {c['remaining_bits_diff']:,} 组结果位不同，另有 {c['remaining_only_fpsr_diff']:,} 组只差 FPSR。"
            ]
        if full and c["changed"]:
            out += [
                "",
                "<details><summary>新旧版本的主套件逐指令差异</summary>",
                "",
                "| 指令 | 样本总数 | 输出变化 | 新增结果位匹配 | 失去结果位匹配 | 新增严格匹配 | 失去严格匹配 | 其中只修正 FPSR 的新增匹配 |",
                "|:--|--:|--:|--:|--:|--:|--:|--:|",
            ]
            keys = [
                "total",
                "changed",
                "bits_gained",
                "bits_lost",
                "strict_gained",
                "strict_lost",
                "flags_only_gained",
            ]
            for item in [r for r in change["opcodes"] if r["changed"]][:20]:
                out.append(f"| `{item['opcode']}` | " + " | ".join(f"{item[k]:,}" for k in keys) + " |")
            out += [
                "",
                "按严格匹配净变化的绝对值排序，最多显示 20 项。输出变化包含改动前后都未完全匹配的记录。完整明细在 `changes.csv`。",
                "",
                "</details>",
            ]
    if full:
        out += [
            "",
            "<details><summary>每轮速度、CoreMark 和原生对照</summary>",
            "",
            "| 方案 | 第 1 轮 | 第 2 轮 | 第 3 轮 | CoreMark 三轮（次/秒） | 跑分极差 / 中位数 | x86_64 对照 |",
            "|:--|--:|--:|--:|--:|--:|--:|",
        ]
        for r in rows:
            series = " / ".join(f"{v:,.0f}" for v in r["core_runs"])
            out.append(
                "| "
                + clean(r["name"])
                + " | "
                + " | ".join(pct(v) for v in (r["runs"] or [None] * 3))
                + f" | {series} | {pct(core_spread(r))} | {pct(r['native_speed'])} |"
            )
        out += [
            "",
            "每轮分母是该轮官转。总表先汇总全部进程耗时再计算，未平均三轮百分比。跑分波动用三次 CoreMark 的最大值与最小值之差除以中位数。",
            "",
            "</details>",
            "",
            detail_table(data),
            "",
            "<details><summary>逐位校验通过数和转译库校验值</summary>",
            "",
            "| 转译器 | 主套件结果位 | 主套件严格 | FMA 结果位 | FMA 严格 | 三轮逐字节一致 |",
            "|:--|--:|--:|--:|--:|--:|",
        ]
        for r in rows[:-1]:
            out.append(
                "| "
                + clean(r["name"])
                + " | "
                + " | ".join(
                    matches(r, s, k, True) for s in ["suite", "fma"] for k in ["value", "exact"]
                )
                + " | "
                + ("是" if r["reproducible"] else "否")
                + " |"
            )
        out += [
            "",
            "主套件含 194,560 组整数、114,688 组常规浮点和 458,752 组浮点边界或随机位输入。每组比对 16 字节结果与 4 字节 FPSR，保留 NaN 位型和正负零。每轮重复相同输入，分母不乘三。",
            "",
            "| 转译器 | 转译库 SHA-256 |",
            "|:--|:--|",
        ]
        out += [f"| {clean(r['name'])} | `{r['bridge']}` |" for r in rows[:-1]]
        out += [
            "",
            f"系统镜像 SHA-256 为 `{clean(e['image_sha256'])}`，Next 模拟器为 `{clean(e['engine_sha256'])}`，ModAVD CLI 为 `{clean(e['cli_sha256'])}`。",
        ]
        if "pinned" in names:
            out += [
                "",
                f"未打补丁的上游源码提交为 `{packages.PIN}`，组件文件清单 SHA-256 为 `{PIN_MANIFEST}`。",
            ]
        out += ["", "</details>"]
    out += [
        "",
        "### 测试环境与方法",
        "",
        *env_lines(data),
        "",
        "1. 共三轮冷启动。第一轮新旧版本交错，第二轮反向，第三轮从中间开始。每次就绪后等待 10 秒。五个程序各启动 4 对 ARM64 与 x86_64 进程，交错执行。",
        "2. 每个进程跑 10 次。前两次预热，后八次取中位数，再取 12 个进程的中位数。每项相对速度为官转耗时除以被测耗时，19 项等权几何平均，官转为 100%。",
        "3. CoreMark 1.0 单线程 2K 工作集（2,000 字节），取三次性能种子的每秒迭代数中位数。另跑验证种子。每次至少 10 秒且 CRC 通过，独立于 19 项计分。",
    ]
    if full:
        out += [
            "",
            "### 如何追加另一台机器的记录",
            "",
            "在已装 ModAVD 和 Android 17 Google Play x86_64 镜像的机器上解压测试包，进入脚本目录。以下命令自动测本机官转和最近两个正式版。需 Python 3.11 或更新版本。",
            "",
            "```sh",
            'python bench.py run --root "<ModAVD 根目录>"',
            "```",
            "",
            '复测指定版本时追加 `--versions v1.2.4 v1.2.5`。测试未发布的组件时追加 `--new "<候选组件.zip>"`，默认与最近正式版对照。审查后可把 `comment.md` 作为本 Issue 的新评论，附上生成的记录包，保留 `summary.json` 供跨机比较。',
            "",
            '不同 CPU 各用本机官转作 100%。如果手上有前一次的 `summary.json`，在上述命令后追加 `--reference "<历史批次的 summary.json>"`，就能同时生成跨机图表和含历史对照的 `comparison/update.md`。跨机器比较同一版本时，请同时看绝对耗时、CoreMark 和测试环境。脚本只生成本地文件。',
        ]
    if "raw_hashes" in data or data.get("record_id"):
        token = records.index_digest(data["raw_hashes"]) if "raw_hashes" in data else data["record_id"]
        out += ["", f"本次记录包 `{records.filename(data)}`。原始文件清单 SHA-256 为 `{token}`。"]
        if full:
            out += [
                "",
                "下载记录包后，可用同版脚本在新目录离线复核。",
                "",
                "```sh",
                f'python -B bench.py verify "{records.filename(data)}" --out rechecked',
                "```",
            ]
    return "\n".join(out) + "\n"


def put(path, text):
    path.write_text(text, encoding="utf-8", newline="\n")


def write_csv(path, fields, rows):
    with path.open("w", newline="", encoding="utf-8-sig") as f:
        writer = csv.writer(f)
        writer.writerow(fields)
        for r in rows:
            writer.writerow(
                [
                    "'" + x if isinstance(x, str) and x.lstrip().startswith(("=", "+", "-", "@")) else x
                    for x in r
                ]
            )


def save_json(path, data):
    put(path, json.dumps(data, ensure_ascii=False, allow_nan=False, indent=2) + "\n")


def summary_only(data):
    # Console logs, boot hashes and user-specific paths are not part of the shareable summary.
    summary = {k: v for k, v in data.items() if k not in ("boots", "instructions", "fpsr", "raw_hashes")}
    if "raw_hashes" in data:
        summary["record_id"] = records.index_digest(data["raw_hashes"])
    return summary


def coremark_text(data):
    lines = [
        "CoreMark 1.0 | 2,000 bytes | one context | 0,0,0x66 | heap",
        "Each result is the median of three validated runs. See coremark.csv for all seeds.",
        "",
    ]
    for row in data["rows"]:
        group, mode = ("google", "native") if row["id"] == "native" else (row["id"], "arm")
        measurement = next(
            c
            for b in data["boots"]
            if b["component"] == group
            for c in b["samples"]
            if c["mode"] == mode and not c["validation"] and c["ips"] == row["core"]
        )
        line = next(s for s in measurement["raw"].splitlines() if s.startswith("CoreMark 1.0"))
        lines += [clean(row["name"]) + " · " + w.ABI[mode], line, ""]
    return "\n".join(lines) + "\n"


def export(data, out):
    import dashboard

    hashes = raw_hashes(out)
    require(data["raw_hashes"] == hashes, "Raw captures changed while verifying")
    dest = out / "raw.sha256"
    if not dest.exists():
        put(dest, hashes)
    summary = summary_only(data)
    save_json(out / "summary.json", summary)
    put(out / "issue.md", markdown(data))
    put(out / "comment.md", markdown(data, False))
    write_csv(
        out / "summary.csv",
        [
            "component",
            "name",
            "google_pct",
            "native_pct",
            "native_control_pct",
            "coremark_ips",
            "coremark_google_pct",
            "workload_pass",
            "workload_total",
            "suite_bits",
            "suite_strict",
            "suite_total",
            "fma_bits",
            "fma_strict",
            "fma_total",
            "repeat_identical",
            "bridge_sha256",
            "system_manifest_sha256",
            "suite_bits_pct",
            "suite_strict_pct",
            "fma_bits_pct",
            "fma_strict_pct",
            "relative_tests",
            "efficiency_tests",
            "coremark_range_over_median_pct",
            "boot1_google_pct",
            "boot2_google_pct",
            "boot3_google_pct",
        ],
        (
            [
                r["id"],
                r["name"],
                r["speed"],
                r["eff"],
                r["native_speed"],
                r["core"],
                r["core_pct"],
                r["checks"],
                r["checks_total"],
                *[
                    (r[k] or {}).get(field) if r["reproducible"] else None
                    for k in ("suite", "fma")
                    for field in ("value", "exact", "total")
                ],
                r["reproducible"],
                r["bridge"],
                r["manifest"],
                *[
                    ratio(r[k][field], r[k]["total"]) if r["reproducible"] else None
                    for k in ("suite", "fma")
                    for field in ("value", "exact")
                ],
                r["count"],
                r["eff_count"],
                core_spread(r),
                *(r["runs"] or [None] * 3),
            ]
            for r in data["rows"]
        ),
    )
    write_csv(
        out / "workloads.csv",
        [
            "component",
            "test",
            "label",
            "median_ms",
            "google_pct",
            "paired_x64_ms",
            "native_pct",
            "boot1_ms",
            "boot2_ms",
            "boot3_ms",
        ],
        (
            [
                r["id"],
                t,
                data["tests"][t],
                ns / 1e6,
                r["pct"].get(t),
                r["paired_ns"][t] / 1e6 if t in r["paired_ns"] else None,
                r["paired_ns"][t] / ns * 100 if t in r["paired_ns"] and r["speed"] is not None else None,
                *[b[t] / 1e6 for b in r["per_boot"]],
            ]
            for r in data["rows"]
            for t, ns in r["ns"].items()
        ),
    )
    write_csv(
        out / "coremark.csv",
        ["leg", "component", "abi", "run", "iterations", "seconds", "ips", "crcfinal", "start"],
        (
            [
                b["leg"],
                b["component"],
                w.ABI[c["mode"]],
                "validation" if c["validation"] else "performance",
                c["loops"],
                c["seconds"],
                c["ips"],
                c["crc"]["crcfinal"],
                b["start"],
            ]
            for b in data["boots"]
            for c in b["samples"]
        ),
    )
    put(out / "coremark.txt", coremark_text(data))
    write_csv(
        out / "accuracy.csv",
        [
            "component",
            "leg",
            "type",
            "n",
            "bits_match",
            "bits_pct",
            "strict_match",
            "strict_pct",
            "output_sha256",
        ],
        (
            [
                r["id"],
                leg,
                name,
                stats["total"],
                stats["value"],
                ratio(stats["value"], stats["total"]),
                stats["exact"],
                ratio(stats["exact"], stats["total"]),
                stats.get("sha256"),
            ]
            for r in data["rows"]
            for leg, a in enumerate(r["accuracies"], 1)
            for name, stats in {**a["suite"]["groups"], "suite": a["suite"], "fma": a["fma"]}.items()
        ),
    )
    write_csv(out / "instructions.csv", details.DETAIL_FIELDS, data["instructions"])
    write_csv(out / "fpsr.csv", details.FLAG_FIELDS, data["fpsr"])
    change = data.get("changes")
    write_csv(
        out / "changes.csv",
        ["before", "after", *details.CHANGE_FIELDS],
        (
            [change["before"], change["after"], *[r[k] for k in details.CHANGE_FIELDS]]
            for r in (change["opcodes"] if change else [])
        ),
    )
    put(out / "report.html", dashboard.render([summary]))
    path = records.pack(out, data)
    runner.log("已生成可离线复核的记录包 " + path.name)


def check_changes(d):
    """Check the transition table against source rows, not just its own subtotals."""
    change = d.get("changes")
    if change is None:
        return
    a, b = compare_pair(d)
    require(
        (change["before"], change["after"]) == (a["id"], b["id"])
        and a["reproducible"]
        and b["reproducible"],
        "Incorrect comparison pair",
    )
    groups = {}
    for _, op, start, end in details.blocks():
        groups[op] = groups.get(op, 0) + end - start
    items, sums = change["opcodes"], change["totals"]
    require(
        len(items) == len(groups) and {row["opcode"]: row["total"] for row in items} == groups,
        "Unexpected instruction groups",
    )
    for row in items:
        require(
            all(
                type(row[k]) is int and (k == "strict_net" or 0 <= row[k] <= row["total"])
                for k in details.CHANGE_FIELDS[1:]
            ),
            "Invalid instruction counts",
        )
        require(
            row["flags_only_gained"] <= row["strict_gained"]
            and row["strict_gained"] - row["strict_lost"] == row["strict_net"]
            and row["bits_gained"] + row["bits_lost"] <= row["changed"]
            and row["strict_gained"] + row["strict_lost"] <= row["changed"]
            and row["remaining_bits_diff"] + row["remaining_only_fpsr_diff"] <= row["total"],
            "Inconsistent instruction differences",
        )
    require(
        sums == {k: sum(x[k] for x in items) for k in details.CHANGE_FIELDS[1:]}
        and sums["strict_net"] == b["suite"]["exact"] - a["suite"]["exact"]
        and sums["bits_gained"] - sums["bits_lost"] == b["suite"]["value"] - a["suite"]["value"]
        and sums["remaining_bits_diff"] == b["suite"]["total"] - b["suite"]["value"]
        and sums["remaining_only_fpsr_diff"] == b["suite"]["value"] - b["suite"]["exact"],
        "Incorrect instruction change totals",
    )


def load_summary(path):
    from bench import inputs

    path = Path(path)
    if path.is_dir():
        path = path / "summary.json"
    require(path.stat().st_size <= 5 * 1024**2, "Expected a summary.json file up to 5 MiB")
    d = read(path)
    require(
        "raw_hashes" not in d and ("record_id" not in d or packages.SHA.fullmatch(d["record_id"])),
        "Invalid original record ID",
    )
    require(
        d["profile"] == runner.PROFILE and d["protocol"] == inputs()[1] and d["tests"] == w.LABELS,
        "Different protocol or binary hashes",
    )
    rows = d["rows"]
    require(
        len(rows) >= 3 and rows[0]["id"] == "google" and rows[-1]["id"] == "native", "Incomplete run"
    )
    require(
        len(rows) == len({r["id"] for r in rows}) and all(valid_version(r["id"]) for r in rows[:-1]),
        "Duplicate or invalid component",
    )
    require(
        d["order"] == runner.plan([r["id"] for r in rows[:-1]])
        and set(d["components"]) == {r["id"] for r in rows[:-1]},
        "Invalid summary components",
    )
    require(rows[0]["speed"] == 100 and rows[-1]["eff"] == 100, "Invalid reference rows")
    if "record_id" in d:
        require(
            all(d["guest"]["config"].get(k) == v for k, v in CONFIG.items())
            and d["guest"]["online"] == "0-3"
            and all(
                packages.SHA.fullmatch(d["env"][k])
                for k in ("image_sha256", "engine_sha256", "cli_sha256")
            ),
            "Unexpected system configuration",
        )
        require(datetime.fromisoformat(d["env"]["date"]).tzinfo, "Missing time zone")
        records.filename(d)
    native_tests = set(TESTS) if "fma" in d["guest"]["features"] else set(TESTS) - {"fma"}

    def valid_time(v):
        return type(v) in (int, float) and 0 < v < 1e12

    for r in rows:
        native = r["id"] == "native"
        expected = native_tests if native else set(TESTS)
        require(
            set(r["ns"]) == expected
            and set(r["paired_ns"]) == native_tests
            and r["count"] == len(expected)
            and r["eff_count"] == len(native_tests),
            "Unexpected test set",
        )
        require(
            all(valid_time(x) for times in (r["ns"], r["paired_ns"]) for x in times.values()),
            "Invalid durations",
        )
        require(
            len(r["per_boot"]) == runner.NBOOT
            and all(set(b) == expected and all(map(valid_time, b.values())) for b in r["per_boot"]),
            "Invalid per-boot timings",
        )
        base = {k: rows[0]["ns"][k] for k in r["ns"]}
        if r["speed"] is not None:
            per_test = speed(base, r["ns"])
            efficiency = gm(speed(r["paired_ns"], {k: r["ns"][k] for k in native_tests}).values())
            require(
                not r["failures"]
                and abs(gm(per_test.values()) - r["speed"]) < 1e-7
                and abs(efficiency - r["eff"]) < 1e-7
                and r["pct"] == per_test,
                "Incorrect summary speed or efficiency",
            )
            require(
                len(r["runs"]) == runner.NBOOT
                and all(
                    abs(gm(speed({k: a[k] for k in b}, b).values()) - value) < 1e-7
                    for a, b, value in zip(rows[0]["per_boot"], r["per_boot"], r["runs"], strict=True)
                ),
                "Invalid boot ratios",
            )
        else:
            require(
                not native and r["failures"] and r["eff"] is None and not r["pct"] and not r["runs"],
                "Missing performance data",
            )
        require(
            len(r["core_runs"]) == runner.NBOOT
            and all(valid_time(x) for x in r["core_runs"])
            and 0 < r["core"] < 1e9
            and r["core"] == median(r["core_runs"])
            and abs(100 * r["core"] / rows[0]["core"] - r["core_pct"]) < 1e-7,
            "Incorrect summary CoreMark",
        )
        if native:
            require(
                r["ns"] == rows[0]["paired_ns"] == r["paired_ns"] and not r["accuracies"],
                "Incorrect native control",
            )
            continue
        require(
            abs(gm(speed(rows[0]["paired_ns"], r["paired_ns"]).values()) - r["native_speed"]) < 1e-7,
            "Incorrect native control ratio",
        )
        require(
            len(r["accuracies"]) == runner.NBOOT
            and r["checks_total"] == N
            and r["checks"] == N - len(r["failures"]),
            "Incorrect workload checks",
        )
        require(all(packages.SHA.fullmatch(r[k]) for k in ("bridge", "runner")), "Invalid bridge hashes")
        item = d["components"][r["id"]]
        if r["id"] == "google":
            build = d["guest"]["build"]
            require(
                r["bridge"] == KNOWN_GOOGLE.get(build, r["bridge"])
                and r["runner"] == KNOWN_RUNNERS.get(build, r["runner"])
                and r["manifest"] is None,
                "Unexpected Google bridge",
            )
        else:
            require(
                all(
                    item[k] == r[k] and packages.SHA.fullmatch(r[k])
                    for k in ("bridge", "runner", "manifest")
                ),
                "Incorrect component identity",
            )
        for a in r["accuracies"]:
            for k, n in check.COUNTS.items():
                stat = a[k]
                pin = check.PINS["reference"][k]
                require(
                    0 <= stat["exact"] <= stat["value"] <= stat["total"] == n
                    and packages.SHA.fullmatch(stat["sha256"])
                    and stat["reference_sha256"] == pin["sha256"]
                    and stat["program_sha256"] == pin["android"],
                    "Incorrect instruction results",
                )
            detail = a["suite"]["groups"]
            require(
                set(detail) == set(check.SLICES)
                and all(
                    detail[k]["total"] == hi - lo
                    and 0 <= detail[k]["exact"] <= detail[k]["value"] <= hi - lo
                    for k, (lo, hi) in check.SLICES.items()
                )
                and all(
                    sum(t[field] for t in detail.values()) == a["suite"][field]
                    for field in ("exact", "value")
                ),
                "Incorrect instruction subtotals",
            )
        require(
            all(r[k] == r["accuracies"][0][k] for k in check.COUNTS)
            and r["reproducible"]
            == all(a[k]["sha256"] == r[k]["sha256"] for a in r["accuracies"] for k in check.COUNTS),
            "Inconsistent instruction summary",
        )
        if "missing_qc" in r:
            group = r["suite"]["groups"]["int"]
            require(
                r["reproducible"]
                and type(r["missing_qc"]) is int
                and 0 <= r["missing_qc"] <= group["value"] - group["exact"],
                "Invalid missing QC count",
            )
        if r["id"] in packages.LOCK:
            require(packages.LOCK[r["id"]]["manifest"] == r["manifest"], "Release manifest mismatch")
        if r["id"] == "pinned":
            require(r["manifest"] == PIN_MANIFEST, "Invalid upstream build")
    check_changes(d)
    return d


def comparable_speed(ref, row):
    """Match component identities before comparing absolute throughput."""
    if (
        not ref
        or not ref["speed"]
        or not row["speed"]
        or ref["ns"].keys() != row["ns"].keys()
        or any(ref[field] != row[field] for field in ("id", "bridge", "runner", "manifest"))
    ):
        return None
    return gm(speed(ref["ns"], row["ns"]).values())


def update_note(first, last):
    """Append only the currently tested components to keep follow-up comments short."""
    e = first["env"]
    text = [
        markdown(last, False).rstrip(),
        "",
        "### 与历史批次的同组件对照",
        "",
        f"历史批次为 {clean(e['cpu'])}，{clean(e['date'][:16].replace('T', ' '))}，CPU `{compact_affinity(e)}`，Android build {clean(first['guest']['build'])}。",
    ]
    if first.get("record_id"):
        text.append(f"历史批次原始清单 SHA-256 为 `{first['record_id']}`。")
    text += [
        "",
        "| 组件 | 历史官转比 | 本次官转比 | 本次吞吐 / 历史吞吐 | 本次 CoreMark / 历史 CoreMark |",
        "|:--|--:|--:|--:|--:|",
    ]
    base = {r["id"]: r for r in first["rows"]}
    for row in last["rows"]:
        ref = base.get(row["id"])
        relative = comparable_speed(ref, row)
        old = pct(ref["speed"]) if relative else "—"
        core = pct(100 * row["core"] / ref["core"]) if relative else "—"
        text.append(f"| {clean(row['name'])} | {old} | {pct(row['speed'])} | {pct(relative)} | {core} |")
    text += [
        "",
        "两批的官转比分别使用本机基准。吞吐比由同一组件的绝对耗时逐项计算，历史批次为 100%。缺测、组件校验值或负载集合不同、负载校验失败的行不计算跨批次比值。",
    ]
    return "\n".join(text) + "\n"


def compare(directories, out):
    compare_data([load_summary(p) for p in directories], out)


def compare_data(data, out):
    import dashboard

    require(len(data) >= 2, "Provide at least two result folders or summary.json files")
    require(
        len({d.get("record_id") or json.dumps(d, sort_keys=True) for d in data}) == len(data),
        "Same report supplied twice",
    )
    out.mkdir(parents=True, exist_ok=False)
    parts = [
        "## ARM64 CPU 跨环境对照",
        "",
        "每份报告以本机 Google 官转为 100%。同组件的吞吐比按绝对耗时逐项重算，首份报告为 100%。环境变化和硬件差异都会影响结果。",
        "",
    ]
    for i, d in enumerate(data, 1):
        e = d["env"]
        cache = f" · L3 {cache_text(e)}" if e.get("l3_mib") else ""
        parts.append(
            f"- M{i} · {clean(e['cpu'])} · CPU `{compact_affinity(e)}`{cache} · {clean(e['os'])} · 模拟器 {clean(e['emulator'])} · build {clean(d['guest']['build'])} · {clean(e['date'][:16].replace('T', ' '))}"
        )
    parts += [
        "",
        "| 报告 | 组件 | 本机官转比 | 转译效率 | 同组件对 M1 | CoreMark 次/秒 | 严格一致率 | FMA 严格 |",
        "|:--|:--|--:|--:|--:|--:|--:|--:|",
    ]
    grid = []
    base = {r["id"]: r for r in data[0]["rows"]}
    for i, d in enumerate(data, 1):
        for r in d["rows"]:
            ref = base.get(r["id"])
            v = comparable_speed(ref, r)
            parts.append(
                f"| M{i} | {clean(r['name'])} | {pct(r['speed'])} | {pct(r['eff'])} | {pct(v)} | {r['core']:,.0f} | {matches(r)} | {matches(r, 'fma')} |"
            )
            grid.append(
                [
                    i,
                    d["env"]["cpu"],
                    d["env"]["date"],
                    r["id"],
                    r["name"],
                    r["speed"],
                    r["eff"],
                    v,
                    r["core"],
                    r["bridge"],
                    compact_affinity(d["env"]),
                    cache_text(d["env"]),
                    d["env"]["os"],
                    d["guest"]["build"],
                    r["manifest"],
                    matches(r, "suite", "value"),
                    matches(r),
                    matches(r, "fma"),
                    r["checks"],
                    r["checks_total"],
                ]
            )
    parts += [
        "",
        "只有同一测试标准、同一组件且通过负载校验的行才显示同组件对照。本机各自的 100% 代表的实际吞吐可能不同。",
        "",
    ]
    put(out / "comment.md", "\n".join(parts))
    if len(data) == 2 and all(d.get("record_id") for d in data):
        put(out / "update.md", update_note(*data))
    put(out / "report.html", dashboard.render(data))
    write_csv(
        out / "comparison.csv",
        [
            "machine",
            "cpu",
            "date",
            "version",
            "label",
            "google_pct",
            "efficiency_pct",
            "same_version_vs_m1_pct",
            "coremark_ips",
            "bridge_sha256",
            "cpu_affinity",
            "l3",
            "os",
            "build",
            "manifest_sha256",
            "suite_bits_pct",
            "suite_strict_pct",
            "fma_strict_pct",
            "checks",
            "checks_total",
        ],
        grid,
    )
    runner.log("跨机对照已输出到 " + str(out))
