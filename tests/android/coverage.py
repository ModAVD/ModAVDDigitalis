#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Derive the denominator from the patched sources used in this build."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from platform_health import health_errors
import derived
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / "tests/programs"))
import argv0_fixture
PROGRAM_KEYS = {f"program:exec-argv0-{case}" for case in argv0_fixture.CASES}
TABLE = "proxy/trampolines_arm64_to_x86_64-inl.h"


def names(lines, source):
    rows = [s for s in lines.splitlines() if s and not s.startswith("#")]
    if len(set(rows)) != len(rows):
        raise ValueError(f"{source}: duplicate item")
    return set(rows)


def not_tested_rows(lines, source):
    """Rules for what is deliberately not measured: exact name or prefix*, number and check value of the names, reason."""
    result = []
    for line in lines.splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if (len(cols) != 4 or not re.fullmatch(r"[^\s*]*[^\s*:]:[^\s*]*\*?", cols[0])
                or not re.fullmatch(r"[1-9][0-9]*", cols[1]) or not cols[3].strip()
                or not (re.fullmatch(r"[0-9a-f]{16}", cols[2]) if cols[0].endswith("*") else cols[1:3] == ["1", "-"])):
            raise ValueError(f"{source}: expected item, count, check value and reason: {line}")
        result.append((cols[0], int(cols[1]), cols[2], cols[3]))
    if len({row[0] for row in result}) != len(result):
        raise ValueError(f"{source}: duplicate rule")
    return tuple(result)


def names_check(keys):
    return hashlib.sha256("\n".join(sorted(keys)).encode()).hexdigest()[:16]


def not_tested_items(rules, universe):
    """The names these rules cover, and every rule that no longer describes the inventory."""
    owner, errors = {}, []
    for rule, count, check, _ in rules:
        found = ({key for key in universe if key.startswith(rule[:-1])} if rule.endswith("*")
                 else {rule} & universe)
        if len(found) != count:
            errors.append(f"Not-tested rule covers {len(found)} items, not {count}: {rule}")
        if rule.endswith("*") and names_check(found) != check:
            errors.append(f"Not-tested rule covers other names than listed: {rule}: now {len(found)} names, {names_check(found)}")
        for key in sorted(found & owner.keys()):
            errors.append(f"Covered by two not-tested rules: {key}: {owner[key]} and {rule}")
        owner.update(dict.fromkeys(found, rule))
    return set(owner), errors


def partition_errors(required, checked, pending, excluded, before_checked):
    """Checked, pending and not tested must be exactly the inventory, each item once."""
    listed = checked | pending | excluded
    return (("Listed in no list", required - listed),
            ("Listed in more than one list", (checked & pending) | (checked & excluded) | (pending & excluded)),
            ("Listed but not in the inventory", listed - required),
            ("Checked before, now excluded from testing", excluded & before_checked))


def cpp_text(path):
    # These are generated scalar rows / registration macro calls, not arbitrary
    # C++ expressions. Ignore commented-out registrations.
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", path.read_text(), flags=re.S)


def array(text, typ, name):
    bodies = re.findall(rf"\b{typ}\s+{name}\s*\[\]\s*=\s*\{{(.*?)^\s*\}};",
                        text, re.M | re.S)
    if len(bodies) != 1:
        raise ValueError(f"Expected one {typ} {name}[]")
    return bodies[0]


def rows(body, source):
    entries = re.findall(r'^\s*\{\s*"([^"]+)"\s*,\s*([^,\n}]+)', body, re.M)
    if len(entries) != len({sym for sym, _ in entries}):
        raise ValueError(f"Duplicate row in {source}")
    return dict((sym, value.strip()) for sym, value in entries)


def stub_registrations(root, lib):
    paths = sorted((root / lib).glob("stubs_arm64.c*"))
    if len(paths) != 1:
        raise ValueError(f"Expected the ARM64 guest stub for {lib}")
    # Only this INIT macro installs a guest interception through the vDSO.
    # An exported symbol or an extra host table alone is not evidence that a
    # guest libc/libm implementation is actually routed to the host.
    return set(re.findall(
        rf'\bINIT_INTERCEPTABLE_STUB_FUNCTION\(\s*"{re.escape(lib)}\.so"\s*,\s*(\w+)\s*\)',
        cpp_text(paths[0])))


def extra_tables(bt):
    extra, overrides = {}, {}
    directory = bt / "android_api/digitalis_extra_proxy"
    for path in sorted(directory.glob("digitalis_extra_*_trampolines.cc")):
        text = cpp_text(path)
        matches = re.findall(
            r'\bREGISTER_DIGITALIS_EXTRA_TRAMPOLINE(S|_OVERRIDES)\(\s*"([^"]+)\.so"\s*,\s*(\w+)\s*\)',
            text)
        if not matches:
            raise ValueError(f"No registration in {path}")
        for kind, lib, name in matches:
            target = extra if kind == "S" else overrides
            entries = rows(array(text, "KnownTrampoline", name), path)
            if not entries or target.setdefault(lib, set()) & entries.keys():
                raise ValueError(f"Empty or duplicate extra registration in {path}: {name}")
            if any(value == "DoBadTrampoline" for value in entries.values()):
                raise ValueError(f"Non-callable value in extra registration: {path} {name}")
            target[lib].update(entries)
    if not extra or not overrides:
        raise ValueError("Missing Digitalis extra proxy registrations")
    return extra, overrides


def inventory(root):
    result = names((HERE / "device-scenarios.txt").read_text(), "device scenarios")
    libs = {line.split("libberberis_proxy_", 1)[1][:-3] for line in
            (REPO / "component-files.txt").read_text().splitlines() if "lib64/libberberis_proxy_" in line}
    if not libs:
        raise ValueError("No proxy libraries in the component")
    bt = root.parent.parent / "binary_translation"
    from upstream.inventory import case_inventory, case_key
    from upstream.check import deferred_cases
    upstream_cases = case_inventory(bt / "tests")
    deferred_cases(upstream_cases)  # all deferred IDs must still exist in the source
    derived.verify_sources(bt)
    result.update(case_key(suite, case) for suite in ("apk", "ndk")
                  for case in upstream_cases[suite])
    extra, overrides = extra_tables(bt)
    if (extra.keys() | overrides.keys()) - libs:
        raise ValueError("Extra registrations for a library outside the component")
    unreachable = []
    for lib in sorted(libs):
        table = cpp_text(root / lib / TABLE)
        entries = rows(array(table, "KnownTrampoline", "kKnownTrampolines"), lib)
        variables = rows(array(table, "KnownVariable", "kKnownVariables"), lib)
        if not entries or entries.keys() & variables.keys():
            raise ValueError(f"Empty trampoline table or function/variable overlap: {lib}")
        forward = {sym for sym, thunk in entries.items() if thunk != "DoBadTrampoline"}
        lib_extra = extra.get(lib, set())
        if lib_extra or lib in overrides:
            registered = stub_registrations(root, lib)
            if not registered:
                raise ValueError(f"No guest interceptions for {lib}")
            for sym in sorted(lib_extra):
                if sym in registered:
                    # ProxyLibraryBuilder selects these for missing or bad primary
                    # rows; a working primary is already covered by its name.
                    forward.add(sym)
                elif lib in {"libc", "libm"}:
                    unreachable.append(f"{lib}:{sym}\tno INIT_INTERCEPTABLE_STUB_FUNCTION in ARM64 guest stub")
                else:
                    raise ValueError(f"Unregistered extra needs review: {lib}:{sym}")
            # Chained overrides are reachable only through a working primary.
            missing = overrides.get(lib, set()) - (forward & registered)
            if missing:
                raise ValueError(f"Overrides not reachable through guest primary: {lib}: {sorted(missing)}")
        if not forward:
            raise ValueError(f"No callable forwarding entries for {lib}")
        symbols = json.loads((root / lib / "proxy/api_arm64.json").read_text())["symbols"]
        if not symbols:
            raise ValueError(f"No ARM64 ABI entries for {lib}")
        result.update(f"resolve:{lib}:{s}" for s in symbols)
        result.update(f"forward:{lib}:{s}" for s in forward)
        result.update(f"var:{lib}:{s}" for s in variables)
    for lib, file in (("libOpenSLES", "sles_trampolines.cc"),
                      ("libOpenMAXAL", "maxal_translation.cc")):
        text = cpp_text(root / lib / "proxy" / file)
        methods = re.findall(r'\bREGISTER_(?:CUSTOM_)?TRAMPOLINE\(\s*((?:SL|XA)\w+)\s*,\s*(\w+)\s*\)', text)
        if not methods or len(set(methods)) != len(methods):
            raise ValueError(f"Missing or duplicate interface registrations: {lib}")
        result.update(f"itf:{lib}:{itf}::{method}" for itf, method in methods)
    maxal = cpp_text(bt / "android_api/libOpenMAXAL/digitalis_maxal_getinterface_override.cc")
    xa_extra = re.findall(r'\bREGISTER_(?:CUSTOM_)?TRAMPOLINE\(\s*(XA\w+)\s*,\s*(\w+)\s*\)', maxal)
    if not xa_extra or len(set(xa_extra)) != len(xa_extra):
        raise ValueError("Missing or duplicate Digitalis MAXAL registrations")
    result.update(f"itf:libOpenMAXAL:{itf}::{method}" for itf, method in xa_extra)
    sles = cpp_text(bt / "android_api/libOpenSLES/digitalis_sles_callback_overrides.cc")
    overrides = rows(array(sles, "NamedTrampolineOverride", "kDigitalisSlesCallbackOverrides"),
                     "SLES callback overrides")
    missing = {f"itf:libOpenSLES:{name}" for name in overrides} - result
    if not overrides or missing:
        raise ValueError(f"SLES callback override without interface registration: {sorted(missing)}")
    jni = json.loads((bt / "jni/api.json").read_text())
    functions = [f["name"] for f in jni["functions"]]
    if jni["interface"] != "JNIEnv" or not functions or len(set(functions)) != len(functions):
        raise ValueError("Invalid JNIEnv API inventory")
    result.update(f"jnienv:{name}" for name in functions)

    vm = cpp_text(bt / "jni/jni_trampolines.cc")
    methods = re.findall(r'"JavaVM::(\w+)"', vm)
    if not methods or len(set(methods)) != len(methods):
        raise ValueError("Missing or duplicate JavaVM registrations")
    result.update(f"javavm:{name}" for name in methods)

    # Function-pointer dispatch (including entries never exported by a DSO).
    egl = (root / "libEGL/proxy/opengl_trampolines-inl.h").read_text()
    egl_rows = {sym for sym, thunk in re.findall(
        r'^\s*\{\s*"([^"]+)"\s*,\s*([^,]+)', egl, re.MULTILINE) if thunk.strip() != "nullptr"}
    if not egl_rows:
        raise ValueError("No callable EGL dynamic entry points")
    angle = cpp_text(bt / "android_api/digitalis_extra_proxy/digitalis_extra_libegl_trampolines.cc")
    angle_names = rows(array(angle, "AngleProc", "kAngleProcs"), "kAngleProcs")
    if not angle_names:
        raise ValueError("No Digitalis ANGLE dynamic entries")
    result.update(f"proc:egl:{s}" for s in egl_rows | angle_names.keys())

    soong = root.parents[3] / "out/soong/.intermediates/frameworks/libs/binary_translation/android_api/libvulkan"
    genrule = soong / "libberberis_android_api_libvulkan_vulkan_xml_headers_arm64_to_x86_64"
    headers = sorted(genrule.rglob("vulkan_xml-inl.h"))
    if not headers:
        raise ValueError(f"No ARM64 Vulkan forwarding header under {genrule}")
    per_header = []
    for header in headers:
        text = header.read_text()
        body = text.split("GetMapForvkGetProcAddr() {", 1)[1].split("static_assert(IsSorted", 1)[0]
        per_header.append(set(re.findall(r'\{\s*"(vk\w+)"\s*,', body)))
    if not per_header[0] or any(s != per_header[0] for s in per_header):
        raise ValueError("Empty or conflicting ARM64 Vulkan procedure maps")
    result.update(f"proc:vulkan:{s}" for s in per_header[0])
    return result, unreachable



def retirement_rows(lines, source):
    """Append-only lifecycle journal. Two legacy columns mean retired."""
    events = []
    active = set()
    for line in lines.splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if len(cols) == 2:
            key, reason = cols
            state = "retired"
        elif len(cols) == 3:
            key, state, reason = cols
        else:
            raise ValueError(f"{source}: invalid retirement event")
        if not key or not reason.strip() or state not in {"retired", "restored"}:
            raise ValueError(f"{source}: invalid retirement event")
        if state == "retired" and key not in active:
            active.add(key)
        elif state == "restored" and key in active:
            active.remove(key)
        else:
            raise ValueError(f"{source}: invalid lifecycle transition for {key}")
        events.append((key, state, reason))
    return tuple(events)


def active_retirements(events):
    active = set()
    for key, state, _ in events:
        if state == "retired":
            active.add(key)
        else:
            active.remove(key)
    return active


def retirement_errors(required, journal, before_required, before_journal):
    # Historical records are immutable. Each new event must correspond to
    # the exact observed denominator transition; restoration is not a waiver.
    active = active_retirements(journal)
    before_active = active_retirements(before_journal)
    history_errors = set()
    if journal[:len(before_journal)] != before_journal:
        history_errors.update(key for key, _, _ in before_journal)
    new = journal[len(before_journal):]
    actual = {(key, state) for key, state, _ in new}
    expected = ({(key, "retired") for key in before_required - required}
                | {(key, "restored") for key in required & before_active})
    missing = expected - actual
    invented = actual - expected
    # Retire+restore cycles cannot be asserted within one unchanged baseline.
    if len(actual) != len(new):
        invented.update(actual)
    return ({key for key, state in missing if state == "retired"},
            {key for key, state in missing if state == "restored"},
            {f"{key} ({state})" for key, state in invented},
            required & active,
            history_errors)

# Returning a still-supported checked key to pending is not retirement.
# Each separate regression needs its own real hosted CI evidence and reason.
CI_RUN = re.compile(r"https://github\.com/[A-Za-z0-9-]+/ModAVDDigitalis/actions/runs/[1-9][0-9]*(?:/job/[1-9][0-9]*)?")


def returned_rows(lines, source):
    events, seen = [], set()
    for line in lines.splitlines():
        if not line or line.startswith("#"):
            continue
        cols = line.split("\t")
        if len(cols) != 3:
            raise ValueError(f"{source}: expected key, reason and GitHub CI run URL")
        key, reason, url = cols
        if not re.fullmatch(r"[^\s]+", key) or not reason.strip() or not CI_RUN.fullmatch(url):
            raise ValueError(f"{source}: invalid return-to-pending event")
        if (key, url) in seen:
            raise ValueError(f"{source}: repeated evidence for {key}")
        seen.add((key, url))
        events.append((key, reason, url))
    return tuple(events)


def verify_deferred_inventory(advertised, selected, path):
    """Partition a live candidate catalog without silently shrinking it.

    A deferred row must repeat an actual return-journal event, including its
    reviewer-visible reason and CI evidence, and remain pending. The journal's
    baseline transition check in main() still governs every new event.
    """
    android = path.parent.parent
    journal = returned_rows((android / "returned.tsv").read_text(), "returned")
    events = returned_rows(path.read_text(), str(path))
    deferred = {key for key, _, _ in events}
    pending = names((android / "not-yet-tested.txt").read_text(), "pending")
    checked = names((android / "checked.txt").read_text(), "checked")
    advertised, selected = set(advertised), set(selected)
    if len(events) != len(deferred) or set(events) - set(journal):
        raise ValueError(f"{path.name}: duplicate deferral or missing exact return-journal evidence")
    if deferred - pending or deferred & checked or deferred & selected:
        raise ValueError(f"{path.name}: deferred keys must be pending only")
    if selected - checked or selected & pending:
        raise ValueError(f"{path.name}: selected keys must be checked only")
    accounted = selected | deferred
    if advertised != accounted:
        raise ValueError(f"{path.name}: source catalog changed; added={sorted(advertised-accounted)} missing={sorted(accounted-advertised)}")
    return deferred


def return_errors(required, pending, declared, done, journal, before_checked, before_journal):
    # Don't authorize a missing receipt by recording a reason alone: explicitly
    # move an actual formerly checked key into pending, and out of the
    # measurement plan. Declared or still measured keys cannot be waived.
    expected = (before_checked & pending & required) - declared - done
    history = set()
    if journal[:len(before_journal)] != before_journal:
        history.update(key for key, _, _ in before_journal)
    new = journal[len(before_journal):]
    actual = {key for key, _, _ in new}
    invented = actual - expected
    if len(actual) != len(new):
        invented.update(actual)
    missing = expected - actual
    approved = (expected & actual) - invented if not history else set()
    return approved, missing, invented, history


def base_sets(base):
    paths = [HERE.relative_to(REPO).as_posix() + "/" + f for f in
             ("not-yet-tested.txt", "checked.txt", "device-scenarios.txt")]
    if not base or base == "0"*40:
        # Weekly/menu runs have no PR base. Pull/queue/push use explicit base SHA.
        if os.environ.get("GITHUB_EVENT_NAME") in {"pull_request", "merge_group", "push"}:
            raise ValueError("PR/queue/push has no coverage baseline")
        return set(), set(), set(), (), ()
    if not re.fullmatch(r"[a-f0-9]{40}", base):
        raise ValueError("Invalid base SHA")
    old = set(subprocess.check_output(
        ["git", "ls-tree", "--name-only", base, "--", *paths],
        cwd=REPO, text=True).splitlines())
    if not old:
        # First PR introducing this lane.
        return set(), set(), set(), (), ()
    if old != set(paths):
        raise ValueError("Incomplete Android coverage baseline")
    retire_path = HERE.relative_to(REPO).as_posix() + "/retired.tsv"
    prior = subprocess.check_output(["git", "ls-tree", "--name-only", base, "--", retire_path],
                                    cwd=REPO, text=True)
    retired = retirement_rows(subprocess.check_output(
        ["git", "show", f"{base}:{retire_path}"], cwd=REPO, text=True),
        retire_path) if prior.strip() else ()
    sets = tuple(names(subprocess.check_output(
        ["git", "show", f"{base}:{p}"], cwd=REPO, text=True), p) for p in paths)
    return_path = HERE.relative_to(REPO).as_posix() + "/returned.tsv"
    prior = subprocess.check_output(["git", "ls-tree", "--name-only", base, "--", return_path],
                                    cwd=REPO, text=True)
    returned = returned_rows(subprocess.check_output(
        ["git", "show", f"{base}:{return_path}"], cwd=REPO, text=True),
        return_path) if prior.strip() else ()
    return (*sets, retired, returned)


def monotonic(pending, done, scenarios, before_pending, before_checked, before_scenarios,
              authorized_returns=frozenset()):
    return (before_checked - done - authorized_returns,
            ((pending - before_pending) & (before_pending | before_checked)) - authorized_returns,
            before_scenarios - scenarios)


def base_measured_counts(done):
    # These buckets are disjoint, and the total is still the exact named-key
    # denominator. Resolution is not proof of calling the function.
    sys.path.insert(0, str(HERE / "mock"))
    from forwarding import selected as mock_selected, ACTIVITY_ARGS
    resolver = {k for k in done if k.startswith("resolve:")}
    direct = {k for k in done & mock_selected() if k.startswith("mock:direct:")}
    return32 = {k for k in done & mock_selected() if k.startswith("mock:direct-return32:")}
    activities = done & mock_selected() & {f"forward:libandroid:{sym}" for sym in ACTIVITY_ARGS}
    builders = {k for k in done & mock_selected() if k.startswith("mock:builder:")}
    mocks = (done & mock_selected()) - direct - return32 - activities - builders
    upstream = {k for k in done if k.startswith("upstream-case:") or k in {
        "app:upstream-jni-tests", "app:ndk-tests-apk", "program:ndk-program-tests-dynamic"}}
    boot = done & {"boot:android17-x86_64", "program:arm64-numeric"}
    app = {k for k in done - upstream if k.startswith(("app:", "bridge:", "jni:", "gfx:"))}
    return {
        "resolver-only": len(resolver), "mock-abi": len(mocks), "direct-adaptor": len(direct),
        "direct-return32": len(return32),
        "custom-activity": len(activities), "builder-route": len(builders), "upstream": len(upstream),
        "app-scenarios": len(app), "boot-program": len(boot),
        "other": len(done - resolver - mocks - direct - return32 - activities - builders - upstream - app - boot),
    }


def measured_counts(done):
    # The independent custom forwarding groups are not ordinary scalar rows.
    # Split them out of the base "other" bucket, preserving its other categories.
    result = base_measured_counts(done)
    from custom_forwarding import callback_keys, window_keys
    from dynamic_forwarding import selected as dynamic_selected
    from remaining_forwarding import callback_keys as ordinary_callbacks, AGGREGATE, D12_KEYS
    from c9_jni import cases as c9_jni_cases
    from c9_procs import cases as c9_proc_cases, GROUPS as c9_proc_groups
    from c10_receipts import entry_receipts as c10_entries
    from itf_forwarding import cases as itf_cases
    import d12_receipts
    guest_cases = set().union(*map(d12_receipts.items, d12_receipts.SHARDS)) - {d12_receipts.FRAME}
    for category, keys in (("custom-callback", callback_keys()),
                           ("custom-window-lock", window_keys()),
                           ("dynamic-procedure", dynamic_selected()),
                           ("ordinary-callback", ordinary_callbacks()),
                           ("aggregate-return", {AGGREGATE}),
                           ("callback-structure-or-interface-table", D12_KEYS | set(itf_cases())),
                           ("variable-contents", {key for key in done if key.startswith("var:")}),
                           ("from-other-cases", derived.keys() - {"app:ndk-tests-apk", "program:ndk-program-tests-dynamic"}),
                           ("jni-abi", set(c9_jni_cases())),
                           ("typed-graphics", set(c10_entries())),
                           ("guest-case", guest_cases),
                           ("ordinary-scalar-procedure", set().union(*(set(c9_proc_cases(g)) for g in c9_proc_groups)))):
        count = len(done & keys)
        if count:
            result[category] = count
            result["other"] -= count
    if result["other"] < 0:
        raise ValueError("Measured custom keys overlap another method")
    return result


def same_value(left, right):
    return json.dumps(left, sort_keys=True) == json.dumps(right, sort_keys=True)


def collect_receipts(directory, image, declared, corrupt):
    results, errors, sdk, failed_platform = {}, [], {}, set()
    boot_keys = {"boot:android17-x86_64", "program:arm64-numeric"}
    sys.path.insert(0, str(HERE / "mock"))
    from forwarding import receipts as mock_receipts, selected as mock_selected
    mock_keys = mock_selected() & declared
    from custom_forwarding import receipts as custom_receipts, selected as custom_selected
    custom_keys = custom_selected() & declared
    from dynamic_forwarding import receipts as dynamic_receipts, selected as dynamic_selected
    dynamic_keys = dynamic_selected() & declared
    from remaining_forwarding import receipts as remaining_receipts, attempt_cases as remaining_cases
    remaining_keys = set(remaining_cases()) & declared
    # Candidate C9 keys stay pending on the initial measurement. If a
    # reviewed later commit registers exact successful keys, only their
    # independent hosted raw receipts may count, never an address lookup
    # or unreviewed candidate aggregate.
    from c9_jni import cases as c9_jni_cases
    from c9_procs import cases as c9_proc_cases, GROUPS as c9_proc_groups
    from c9_receipts import verify_raw as c9_receipts
    c9_groups = {"jni": set(c9_jni_cases()) & declared}
    c9_groups.update({g: set(c9_proc_cases(g)) & declared for g in c9_proc_groups})
    c9_keys = set().union(*c9_groups.values())
    if (sum(map(len, c9_groups.values())) != len(c9_keys)
            or c9_keys & (mock_keys | custom_keys | dynamic_keys | remaining_keys)):
        raise ValueError("Overlapping C9 candidate or previous mock keys")
    # Typed structures, chains and callbacks of the graphics libraries. Some
    # entries need the receipts of two groups.
    from c10_receipts import entry_receipts as c10_entries, accepted_receipts as c10_receipts
    c10_keys = set(c10_entries()) & declared
    if c10_keys & (mock_keys | custom_keys | dynamic_keys | remaining_keys | c9_keys):
        raise ValueError("Overlapping C10 and earlier mock keys")
    # Interface methods that ARM64 code calls through the table it was given.
    from itf_forwarding import cases as itf_cases, receipts as itf_receipts
    itf_keys = set(itf_cases()) & declared
    if itf_keys & (mock_keys | custom_keys | dynamic_keys | remaining_keys | c9_keys | c10_keys):
        raise ValueError("Overlapping interface method and earlier mock keys")
    # Guest cases that a shard runs beside its own results.
    import d12_receipts
    guest_groups = {shard: set(d12_receipts.items(shard)) & declared for shard in d12_receipts.SHARDS}
    guest_keys = set().union(*guest_groups.values())
    if (mock_keys & custom_keys or dynamic_keys & (mock_keys | custom_keys)
            or remaining_keys & (mock_keys | custom_keys | dynamic_keys)):
        raise ValueError("Overlapping scalar, custom, dynamic or ordinary callback mock entries")
    from upstream import check as upstream_check, resolve as resolve_check
    # Computed below from the cases, not reported by a shard of their own.
    derived_keys = derived.keys() & declared
    upstream_groups = {suite: {key for key in declared - derived_keys
                               if key == aggregate or key.startswith(f"upstream-case:{suite}:")}
                       for suite, aggregate in upstream_check.ENTRIES.items()}
    upstream_keys = set().union(*upstream_groups.values())
    resolve_keys = resolve_check.selected() & declared
    program_keys = PROGRAM_KEYS & declared
    assignments = {"boot": boot_keys, "app": declared - boot_keys - program_keys - mock_keys - custom_keys - dynamic_keys - remaining_keys - c9_keys - c10_keys - itf_keys - upstream_keys - resolve_keys - derived_keys - guest_keys}
    if program_keys or guest_groups["program"]:
        assignments["program"] = program_keys
    if resolve_keys:
        assignments["upstream-resolve"] = resolve_keys
    assignments.update({f"upstream-{suite}": keys for suite, keys in upstream_groups.items()
                        if keys or guest_groups.get(f"upstream-{suite}")})
    for shard, expected_keys in assignments.items():
        path = directory / f"android-{image}-{shard}" / "receipt.json"
        if not path.is_file():
            errors.append(f"Missing receipt shard: {shard}")
            continue
        receipt = json.loads(path.read_text())
        if receipt.get("shard") != shard:
            errors.append(f"Wrong shard identity: {path}")
            continue
        shard_keys = expected_keys | guest_groups.get(shard, set())
        environment = health_errors(receipt.get("platform_health"), path.parent, require_prior=shard != "boot")
        if environment:
            failed_platform.update(shard_keys)
            errors.extend(f"{shard}: environment failure: {error}" for error in environment)
        else:
            print(f"{shard}: stable platform: {receipt['platform_health']['start']}")
            print(f"{shard}: {receipt['platform_health']['feature_lines']}")
        if shard == "program":
            setup = receipt.get("bridge_setup", {})
            if setup.get("status") != "observed" or not same_value(setup.get("expected"), setup.get("actual")):
                failed_platform.update(shard_keys)
                errors.append(f"{shard}: actual default bridge setup did not verify")
            try:
                program_report = json.loads((path.parent / "argv0/results.json").read_text())
                waiting = names((HERE / "not-yet-tested.txt").read_text(), "pending")
                if expected_keys != PROGRAM_KEYS - waiting:
                    raise ValueError("Incomplete declared ordinary display-name cases")
                for row in receipt.get("results", []):
                    key = row.get("entry")
                    if key not in expected_keys:
                        raise ValueError(f"Unknown ordinary display-name result {key}")
                    try:
                        argv0_fixture.verify_android_case(
                            path.parent, program_report, row, key.removeprefix("program:exec-argv0-"))
                    except (ValueError, KeyError, TypeError, OSError) as exc:
                        failed_platform.add(key)
                        errors.append(f"{key}: invalid actual display-name raw receipt: {exc}")
            except (ValueError, KeyError, TypeError, OSError) as exc:
                failed_platform.update(expected_keys)
                errors.append(f"{shard}: missing/invalid ordinary display-name receipts: {exc}")
        if shard.startswith("upstream-"):
            setup = receipt.get("bridge_setup", {})
            if setup.get("status") != "observed" or not same_value(setup.get("expected"), setup.get("actual")):
                failed_platform.update(shard_keys)
                errors.append(f"{shard}: actual default bridge setup did not verify")
            suite = shard.removeprefix("upstream-")
            try:
                stored = receipt.get("results", [])
                if suite == "resolve":
                    actual = resolve_check.parse((path.parent / "resolve-values.txt").read_text())
                    if len(stored) != len(resolve_keys):
                        raise ValueError("Incomplete symbol resolution receipt")
                    for row in stored:
                        key = row["entry"]
                        if (key not in resolve_keys or not same_value(row.get("expected"), resolve_check.expected(key))
                                or not same_value(row.get("actual"), actual.get(key))):
                            raise ValueError(f"Raw symbol resolution differs from receipt: {key}")
                    # Information only: candidates are pending, whatever they returned.
                    others = path.parent / "resolve-candidate-values.txt"
                    if others.is_file():
                        print(resolve_check.candidate_summary(resolve_check.candidate_report(
                            others.read_text(), resolve_check.candidates())))
                else:
                    manifest = json.loads((path.parent / "upstream-manifest.json").read_text())
                    actual = upstream_check.measurements(
                        suite, upstream_check.read_rows(path.parent, manifest, suite))
                    expected = upstream_check.measurements(
                        suite, upstream_check.expected_rows(manifest, suite))
                    if (actual.keys() != expected_keys or expected.keys() != expected_keys
                            or len(stored) != len(expected_keys)):
                        raise ValueError("Missing or unexpected raw upstream case results")
                    for row in stored:
                        key = row["entry"]
                        if (key not in expected_keys or not same_value(row.get("expected"), expected[key])
                                or not same_value(row.get("actual"), actual[key])):
                            raise ValueError(f"Actual raw per-case receipt differs from summary: {key}")
            except (ValueError, KeyError, OSError) as exc:
                failed_platform.update(expected_keys)
                errors.append(f"{shard}: missing/invalid upstream raw results: {exc}")
        expected_gpu = "software"
        if receipt.get("gpu_requested") != expected_gpu:
            errors.append(f"Unexpected requested graphics mode for {shard}: {receipt.get('gpu_requested')}")
        print(f"{shard}: requested GPU mode {receipt.get('gpu_requested')}")
        metadata = receipt.get("sdk")
        if not isinstance(metadata, dict) or not metadata.get("package_xml_verified_by_installed_list"):
            errors.append(f"Missing SDK identity: {shard}")
        else:
            sdk[shard] = metadata
            if image == "fixed" and metadata.get("image") != "system-images;android-37.0;google_apis;x86_64":
                errors.append(f"Wrong fixed image: {metadata.get('image')}")
        keys = set()
        for row in receipt.get("results", []):
            key = row.get("entry")
            if not isinstance(key, str) or key in results or key not in expected_keys:
                errors.append(f"Duplicate/unassigned result in {shard}: {key}")
                continue
            keys.add(key)
            if set(("expected", "actual", "status")) - row.keys():
                errors.append(f"Incomplete measurement: {key}")
                continue
            if key == corrupt:
                row["actual"] = {"deliberately_corrupted": True}
            results[key] = row
        for missing in sorted(expected_keys - keys):
            errors.append(f"Missing receipt entry: {missing}")
        if shard == "boot":
            if len(receipt.get("vectors", [])) != 5 or not receipt.get("negative_control"):
                errors.append("Missing actual arithmetic vectors/negative control")
    if mock_keys:
        try:
            rows = mock_receipts(directory / "android-mock-forwarding")
            for row in rows:
                key = row["entry"]
                if key not in mock_keys or key in results:
                    errors.append(f"Duplicate/unassigned mock result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
            for key in sorted(mock_keys - results.keys()):
                errors.append(f"Missing mock receipt: {key}")
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid Android forwarding results: {exc}")
    if custom_keys:
        try:
            for row in custom_receipts(directory / "android-mock-forwarding/custom"):
                key = row["entry"]
                if key not in custom_keys or key in results:
                    errors.append(f"Duplicate/unassigned custom result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
            for key in sorted(custom_keys - results.keys()):
                errors.append(f"Missing custom receipt: {key}")
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid custom forwarding results: {exc}")
    if dynamic_keys:
        try:
            for row in dynamic_receipts(directory / "android-mock-forwarding/dynamic"):
                key = row["entry"]
                if key not in dynamic_keys or key in results:
                    errors.append(f"Duplicate/unassigned ordinary graphics result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
            for key in sorted(dynamic_keys - results.keys()):
                errors.append(f"Missing ordinary graphics receipt: {key}")
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid ordinary graphics results: {exc}")
    if remaining_keys:
        try:
            for row in remaining_receipts(directory / "android-mock-forwarding/remaining", remaining_keys):
                key = row["entry"]
                if key not in remaining_keys or key in results:
                    errors.append(f"Duplicate/unassigned ordinary callback result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
            for key in sorted(remaining_keys - results.keys()):
                errors.append(f"Missing ordinary callback receipt: {key}")
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid ordinary callback results: {exc}")
    for group, accepted in c9_groups.items():
        if not accepted:
            continue
        try:
            rows = c9_receipts(directory / f"android-c9-results-{group}", accepted)
            for row in rows:
                key = row["entry"]
                if key not in accepted or key in results:
                    errors.append(f"Duplicate/unassigned C9 result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
            for key in sorted(accepted - results.keys()):
                errors.append(f"Missing accepted C9 receipt: {key}")
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid C9 exact raw results: {exc}")
    if c10_keys:
        try:
            for row in c10_receipts(directory, c10_keys):
                key = row["entry"]
                if key in results:
                    errors.append(f"Duplicate C10 result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid C10 results: {exc}")
        for key in sorted(c10_keys - results.keys()):
            errors.append(f"Missing C10 receipt: {key}")
    if itf_keys:
        try:
            for row in itf_receipts(directory / "android-mock-forwarding/itf", itf_keys):
                key = row["entry"]
                if key in results:
                    errors.append(f"Duplicate interface method result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid interface method results: {exc}")
        for key in sorted(itf_keys - results.keys()):
            errors.append(f"Missing interface method receipt: {key}")
    for shard, accepted in guest_groups.items():
        if not accepted:
            continue
        try:
            for row in d12_receipts.receipts(directory / f"android-{image}-{shard}", shard, accepted):
                key = row["entry"]
                if key in results:
                    errors.append(f"Duplicate guest case result: {key}")
                    continue
                if key == corrupt:
                    row["actual"] = {"deliberately_corrupted": True}
                results[key] = row
        except (ValueError, KeyError, OSError) as exc:
            errors.append(f"Missing/invalid guest case results of {shard}: {exc}")
        for key in sorted(accepted - results.keys()):
            errors.append(f"Missing guest case receipt: {key}")
    if derived_keys & results.keys():
        raise ValueError("A derived item also has a receipt of its own")
    try:
        for row in derived.receipts(directory, image, results, failed_platform, derived_keys):
            if row["entry"] == corrupt:
                row["actual"] = {"deliberately_corrupted": True}
            results[row["entry"]] = row
    except (ValueError, KeyError, OSError) as exc:
        errors.append(f"Missing/invalid evidence for derived items: {exc}")
    for key in sorted(derived_keys - results.keys()):
        errors.append(f"Missing derived receipt: {key}")
    if "boot" in sdk:
        for shard, identity in sdk.items():
            for field in ("image", "image_revision", "emulator_revision"):
                if sdk["boot"].get(field) != identity.get(field):
                    errors.append(f"SDK revisions differ across shards: {shard}/{field}")
    if corrupt and corrupt not in results:
        raise ValueError(f"Unknown negative-control entry: {corrupt}")
    done = set()
    for entry, row in sorted(results.items()):
        error = measurement_error(entry, row, failed_platform)
        if error is None:
            done.add(entry)
            print(f"Matched value: {entry}")
        else:
            errors.append(error)
            if error == f"Value mismatch: {entry}":
                print(f"Expected: {json.dumps(row['expected'], ensure_ascii=True)}", file=sys.stderr)
                print(f"Actual:   {json.dumps(row['actual'], ensure_ascii=True)}", file=sys.stderr)
    return done, errors, results


def measurement_error(entry, row, failed_platform):
    status = row["status"]
    if entry in failed_platform:
        return f"Unverified: {entry}: environment failure; {status}: {row.get('diagnostic', '')}"
    if status != "observed":
        return f"Unverified: {entry}: test target/fixture failure (platform stable): {status}: {row.get('diagnostic','')}"
    if not same_value(row["actual"], row["expected"]):
        return f"Value mismatch: {entry}"
    return None


def verify_negative_controls(results, declared):
    # Reuse the identical production comparator, one deliberate wrong value
    # per measured key. Parsing multi-thousand raw receipts once is essential
    # to keep the independent all-key controls within the hosted time budget.
    if results.keys() != declared:
        raise ValueError("Missing or undeclared result in negative-control set")
    for entry, row in sorted(results.items()):
        if measurement_error(entry, row, set()) is not None:
            raise ValueError(f"Unverified real result cannot be a negative control: {entry}")
        corrupt = dict(row, actual={"deliberately_corrupted": True})
        expected = f"Value mismatch: {entry}"
        if measurement_error(entry, corrupt, set()) != expected:
            raise ValueError(f"Corrupted result escaped the value comparator: {entry}")
        print(expected)



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--api", type=Path, help="Patched native_bridge_support/android_api")
    parser.add_argument("--write-inventory", type=Path)
    parser.add_argument("--write-unregistered-extras", type=Path)
    parser.add_argument("--inventory", type=Path)
    parser.add_argument("--receipts", type=Path)
    parser.add_argument("--image-mode", choices=("fixed", "latest"))
    parser.add_argument("--corrupt-entry")
    parser.add_argument("--all-negative-controls", action="store_true")
    parser.add_argument("--table", type=Path)
    parser.add_argument("--base")
    args = parser.parse_args()
    if args.api:
        required, unreachable = inventory(args.api)
        args.write_inventory.write_text("\n".join(sorted(required)) + "\n")
        args.write_unregistered_extras.write_text(
            "entry\treason\n" + "\n".join(sorted(unreachable)) + "\n")
        print(f"{len(required)} named Android checks from the build's source")
        print(f"{len(unreachable)} supplement entries with no guest interception (separate report)")
        return
    if not args.inventory.is_file():
        print("Missing Android inventory from component job")
        raise SystemExit(1)
    required = names(args.inventory.read_text(), "build inventory")
    pending = names((HERE / "not-yet-tested.txt").read_text(), "pending")
    declared = names((HERE / "checked.txt").read_text(), "checked")
    excluded, rule_errors = not_tested_items(
        not_tested_rows((HERE / "not-tested.tsv").read_text(), "not-tested"), required)
    done, measurement_errors, results = collect_receipts(args.receipts, args.image_mode, declared, args.corrupt_entry)
    measurement_errors += rule_errors
    for error in measurement_errors: print(error, file=sys.stderr)
    scenarios = names((HERE / "device-scenarios.txt").read_text(), "device scenarios")
    before_pending, before_checked, before_scenarios, before_retired, before_returned = base_sets(args.base)
    retired = retirement_rows((HERE / "retired.tsv").read_text(), "retired")
    returned = returned_rows((HERE / "returned.tsv").read_text(), "returned")
    if args.base and args.base != "0"*40:
        returns = return_errors(required, pending, declared, done, returned, before_checked, before_returned)
    else:
        # Weekly/menu runs have no transition to compare; the append-only
        # records were checked when entering main. All normal gates still run.
        returns = (set(), set(), set(), set())
    # An item that was returned to pending was checked once. Two changes in a row cannot exclude it either.
    partition = partition_errors(required, declared, pending, excluded,
                                 before_checked | {key for key, _, _ in returned})
    omitted = required - pending - done - excluded
    stale = (pending & done) | ((done | pending) - required)
    regression, reopened, missing_scenarios = monotonic(
        pending, done, scenarios, before_pending, before_checked, before_scenarios, returns[0])
    if args.base and args.base != "0"*40:
        retirement = retirement_errors(required, retired, before_pending | before_checked, before_retired)
    else:
        retirement = (set(), set(), set(), required & active_retirements(retired), set())
    active = active_retirements(retired)
    regression -= active
    missing_scenarios -= active
    undeclared = declared ^ done
    if args.table:
        args.table.write_text("item\tstatus\n" + "".join(
            f"{item}\t{('value-checked' if item in done else 'pending' if item in pending else 'not-tested' if item in excluded else 'missing/failed')}\n"
            for item in sorted(required)))

    print(f"required={len(required)} value-checked={len(done)} explicitly pending={len(pending)} not tested={len(excluded)}")
    counts = measured_counts(done)
    print("measured by method: " + " ".join(f"{key}={value}" for key, value in counts.items()))
    print(f"returned-to-pending={len(returns[0])} historical-return-events={len(returned)} "
          f"previously-returned-still-pending={len(pending & {key for key, _, _ in returned})}")
    errors = (*partition, ("Unaccounted", omitted), ("Stale/unknown", stale),
              ("Previously checked but not checked now", regression),
              ("Reopened checked item", reopened), ("Deleted device scenario", missing_scenarios),
              ("Declared/receipt disagreement", undeclared),
              ("Removed without retirement", retirement[0]),
              ("Restored without restoration event", retirement[1]),
              ("Lifecycle event lacks actual baseline transition", retirement[2]),
              ("Retired but still in denominator", retirement[3]),
              ("Changed or deleted past lifecycle event", retirement[4]),
              ("Returned without new CI evidence", returns[1]),
              ("Return event lacks actual checked-to-pending transition", returns[2]),
              ("Changed or deleted past return event", returns[3]))
    for title, diff in errors:
        for item in sorted(diff):
            print(f"{title}: {item}", file=sys.stderr)
    if measurement_errors or any(diff for _, diff in errors):
        raise SystemExit(1)
    if args.all_negative_controls:
        verify_negative_controls(results, declared)


if __name__ == "__main__":
    main()

