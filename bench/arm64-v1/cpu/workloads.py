"""Fixed Android CPU workloads and checks. Run only through bench.py on a test AVD."""

import hashlib
import json
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORK = {
    "game": ["physics", "skin", "cull"],
    "bench": ["intloop", "fp32", "fma"],
    "pixel": ["hdr", "alpha", "rgb565"],
    "mix": ["deflate", "inflate", "fnmatch", "varint", "bfs"],
    "split": ["reverse", "find", "sort", "transition", "state"],
}
LABELS = dict(
    zip(
        [x for a in WORK.values() for x in a],
        [
            "弹跳碰撞",
            "双骨骼蒙皮",
            "视锥剔除",
            "整数循环",
            "FP32 光照",
            "FMA 光照",
            "HDR 像素转换",
            "Alpha 遮罩",
            "RGB565 展开",
            "zlib 压缩",
            "zlib 解压",
            "文件名匹配",
            "变长整数解码",
            "网格寻路",
            "链表反转",
            "链表查找",
            "链表归并排序",
            "状态转移",
            "状态机校验",
        ],
        strict=True,
    )
)
EXPECTED = json.loads((HERE / "data/checks.json").read_bytes())
DIGESTS = {
    name: digest
    for digest, name in (s.split() for s in (HERE / "data/binaries.sha256").read_text().splitlines())
}
PAIRS, TRIALS, WARMUP = 4, 10, 2
ABI = {"arm": "aarch64", "native": "x86_64"}
LOOPS = {"arm": 400000, "native": 640000}
CPU_MASK = "4"
CRC = {"seedcrc": "0xe9f5", "crclist": "0xe714", "crcmatrix": "0x1fd7", "crcstate": "0x8e3a"}
VALIDATION_CRC = {"seedcrc": "0x18f2", "crclist": "0xe3c1", "crcmatrix": "0x0747", "crcstate": "0x8d84"}
# Generated separately from the original C sources with cpu/check-coremark.sh.
FINAL = {
    400000: "0x65c5",
    640000: "0x4983",
    800000: "0x5275",
    1280000: "0x65c5",
    1600000: "0xbd59",
    2560000: "0x5275",
}
VALIDATION_FINAL = {
    400000: "0x8091",
    640000: "0x17ca",
    800000: "0x4239",
    1280000: "0x3942",
    1600000: "0xf5b4",
    2560000: "0x70a1",
}


def require(ok, why):
    if not ok:
        raise ValueError(why)


def local_check():
    for key in [*WORK, "coremark"]:
        for abi, machine in [("aarch64", 183), ("x86_64", 62)]:
            name = f"{key}-{abi}"
            data = (HERE / "bin" / name).read_bytes()
            require(
                data[:6] == b"\x7fELF\x02\x01" and int.from_bytes(data[18:20], "little") == machine,
                f"Unexpected ELF for {name}",
            )
            require(hashlib.sha256(data).hexdigest() == DIGESTS[name], f"Unexpected binary {name}")


def parse_rows(raw, group, mode):
    lines = raw.strip().splitlines()
    backend = None
    if group == "pixel" and lines:
        backend = lines.pop(0)
        require(
            backend in (["backend neon"] if mode == "arm" else ["backend avx2", "backend baseline"]),
            f"Unexpected pixel implementation: {backend}",
        )
    n = len(WORK[group])
    require(len(lines) == TRIALS, f"Expected {TRIALS} trials for {group}, got {len(lines)}")
    rows = []
    for i, line in enumerate(lines):
        require(
            re.fullmatch(rf"trial {i}( [0-9]+){{{2 * n}}}", line), f"Invalid {group} trial: {line[:100]}"
        )
        rows.append(list(map(int, line.split()[2:])))
    return rows, backend


def validate_rows(entries, has_fma):
    """Check all native and ARM outputs including warmups. Preserve mismatches as evidence."""
    expected_keys = {(g, m, i) for g in WORK for m in ABI for i in range(PAIRS)}
    seen = set()
    failed = []
    for e in entries:
        g, mode, i = key = e["test"], e["mode"], e["process"]
        require(key in expected_keys and key not in seen, f"Unexpected or duplicate process {key}")
        seen.add(key)
        n = len(WORK[g])
        rows = e["rows"]
        require(len(rows) == TRIALS, f"Incomplete process {key}")
        for t, row in enumerate(rows):
            require(len(row) == 2 * n and all(type(x) is int for x in row), f"Bad raw row in {key}")
            for j, name in enumerate(WORK[g]):
                ns, check = row[j], row[n + j]
                if name == "fma" and mode == "native" and not has_fma:
                    require((ns, check) == (0, 0), "Unexpected native FMA result")
                    continue
                require(ns > 0 and 0 <= check < 2**32, f"Invalid time or checksum {key}")
                ref = EXPECTED[g][t][j]
                if check != ref:
                    failed.append(
                        dict(mode=mode, process=i, test=name, trial=t, expected=ref, actual=check)
                    )
    require(seen == expected_keys, "Missing paired measurements")
    return failed


def parse_core(raw, mode, loops, validation=False):
    def field(pattern):
        m = re.search(pattern, raw, re.M)
        require(m is not None, f"Invalid CoreMark result: {raw[:160]}")
        return m.group(1)

    elapsed = float(field(r"^Total time \(secs\)\s*:\s*([.0-9]+)"))
    ticks = int(field(r"^Total ticks\s*:\s*([0-9]+)"))
    size = int(field(r"^CoreMark Size\s*:\s*([0-9]+)"))
    flags = field(r"^Compiler flags\s*:\s*([^\n]+)")
    require(
        loops in {LOOPS[mode] * k for k in (1, 2, 4)}
        and size == 666
        and flags.startswith("--target=" + ABI[mode] + "-linux-android37 ")
        and "-O3" in flags.split(),
        "Unexpected CoreMark configuration",
    )
    ips = float(field(r"^Iterations/Sec\s*:\s*([.0-9]+)"))
    count = int(field(r"^Iterations\s*:\s*([0-9]+)"))
    require(
        count == loops and elapsed == ticks / 1000 and ips > 0 and abs(loops / ips - elapsed) < 0.0001,
        "CoreMark time mismatch",
    )
    run_type = "validation" if validation else "performance"
    expected = VALIDATION_CRC if validation else CRC
    require("2K " + run_type + " run parameters" in raw, "Unexpected CoreMark seed")
    values = re.findall(r"(seedcrc|crc\w+)\s*:\s*(0x[a-f0-9]+)", raw)
    checks = dict(values)
    require(
        len(values) == len(checks) == 5 and all(checks.get(k) == v for k, v in expected.items()),
        f"CoreMark component checks failed: {checks}",
    )
    require(
        checks.get("crcfinal") == (VALIDATION_FINAL if validation else FINAL)[loops],
        "CoreMark final checksum differs",
    )
    if elapsed < 10:
        require("at least 10 secs" in raw, "Short CoreMark run without timing warning")
        return None
    require("Correct operation validated" in raw and "ERROR!" not in raw, "CoreMark did not validate")
    return dict(
        mode=mode, loops=loops, seconds=elapsed, ips=ips, crc=checks, raw=raw, validation=validation
    )


def measure(adb, native_core, has_fma, leg):
    local_check()

    def shell(*args):
        return adb("shell", *args)

    tmp = shell("mktemp", "-d", "/data/local/tmp/digicpu.XXXXXX")
    require(re.fullmatch(r"/data/local/tmp/digicpu\.[a-zA-Z0-9]{6}", tmp), "Bad guest directory")
    names = list(DIGESTS)
    timings, cores = [], []
    try:
        adb("push", *[str(HERE / "bin" / name) for name in names], tmp + "/")
        output = shell("cd " + tmp + " && chmod 700 * && sha256sum *")
        require(
            {k: h for h, k in (line.split() for line in output.splitlines())} == DIGESTS,
            "Guest executable hashes differ",
        )
        for pair in range(PAIRS):
            order = ["native", "arm"] if pair in (0, 3) else ["arm", "native"]
            if leg % 2:
                order.reverse()
            for group in WORK:
                for mode in order:
                    rows, backend = parse_rows(
                        shell(f"cd {tmp} && taskset {CPU_MASK} ./{group}-{ABI[mode]}"), group, mode
                    )
                    timings.append(dict(test=group, mode=mode, process=pair, rows=rows, backend=backend))
        failed = validate_rows(timings, has_fma)
        modes = ["arm", "native"] if native_core else ["arm"]
        todo = [(mode, False) for mode in modes]
        if leg == 2:
            todo += [(mode, True) for mode in modes]
        for mode, validation in todo:
            seed = "0x3415" if validation else "0"
            loops = LOOPS[mode]
            for _ in range(3):
                raw = shell(
                    f"cd {tmp} && taskset {CPU_MASK} ./coremark-{ABI[mode]} {seed} {seed} 0x66 {loops} 7 1 2000"
                )
                core = parse_core(raw, mode, loops, validation)
                if core is not None:
                    break
                loops *= 2
            require(core is not None, "No valid CoreMark measurement over 10 seconds")
            cores.append(core)
        return dict(results=timings, coremark=cores, failures=failed)
    finally:
        shell("rm", "-f", *[tmp + "/" + n for n in names])
        shell("rmdir", tmp)
