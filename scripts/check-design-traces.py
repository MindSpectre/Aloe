#!/usr/bin/env python3
"""Checks the design page under docs/design against the code, CMake and real runs of its scripts.

Always: every trace's lanes and groups are ones the page knows, every step's file exists and defines the function its
call names, every trace's script or test exists, index.html loads exactly the trace files there are, and the map's
edges are the module-level links the CMake files declare, each through the sub-targets that declare it.

    check-design-traces.py [--root DIR]               the checks above; DIR defaults to this checkout
    check-design-traces.py --build build/debug        also runs that build's scenario_capture on every trace's script
                                                      and compares, at every step that carries a script line, the
                                                      trace's state with what the run recorded after that line
    check-design-traces.py --browser google-chrome    also runs the page's self-test and opens every trace in headless
                                                      Chrome, failing on a FAIL line or a page error

Prints one line per problem and exits 1, or prints a summary starting "ok:" and exits 0. Python 3 standard library only.
"""

import argparse
import html
import json
import os
import re
import subprocess
import sys
from pathlib import Path

LANES = ["peer", "app", "runtime", "queue", "ipv4", "stack", "receiver", "lifecycle", "ack", "transmitter", "wheel"]
GROUPS = ["connection", "congestion", "rtt", "timers", "retransmission", "receive", "events", "packets", "shard"]
EXTERNAL = {"Aloe::Dpdk": "dpdk", "STDEXEC::stdexec": "stdexec", "quill::quill": "quill"}
QUEUE_FIELDS = ["range", "reported", "lost", "lent"]
SCOPES = {"PUBLIC", "PRIVATE", "INTERFACE"}


class Problems:
    def __init__(self):
        self.lines = []

    def add(self, message):
        self.lines.append(message)


def read_call(path, name):
    """The JSON argument of the one call `Aloe.<name>(...)` a data file holds."""
    text = path.read_text()
    if not re.match(r"\s*Aloe\." + re.escape(name) + r"\(", text):
        raise ValueError(f"is not one call to Aloe.{name}")
    return json.loads(text[text.index("(") + 1:text.rindex(")")])


# ---------------------------------------------------------------------------------------------------------------------
# CMake.

def strip_comments(text):
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def link_blocks(text):
    """(target, [items]) for every target_link_libraries in a CMake file."""
    for match in re.finditer(r"target_link_libraries\s*\(([^)]*)\)", strip_comments(text)):
        words = match.group(1).split()
        if words:
            yield words[0], [word for word in words[1:] if word not in SCOPES]


def subtarget_name(target, caps):
    """`${CORE}.Clock` as `Core.Clock`, from the module's `set(CORE ${COMMON}.Core)`."""
    match = re.fullmatch(r"\$\{(\w+)\}\.(\w+)", target)
    if match and match.group(1) in caps:
        return f"{caps[match.group(1)]}.{match.group(2)}"
    return None


def cmake_edges(root):
    """{(from, to): set of sub-targets} for every module and consumer, and the module ids."""
    modules = {}  # id -> directory
    for group in ("common", "devices", "fixtures"):
        for umbrella in sorted((root / group).glob("*/export/aloe/*")):
            if umbrella.is_file():
                modules[umbrella.name] = umbrella.parents[2]
    aliases = {}
    for module, directory in modules.items():
        cmake = directory / "CMakeLists.txt"
        if cmake.is_file():
            for alias in re.findall(r"add_library\s*\(\s*(Aloe::\w+::\w+)\s+ALIAS", cmake.read_text()):
                aliases[alias] = module

    edges = {}

    def link(source, item, via):
        target = aliases.get(item) or EXTERNAL.get(item)
        if target is None or target == source:
            return
        edges.setdefault((source, target), set())
        if via:
            edges[(source, target)].add(via)

    for module, directory in modules.items():
        cmake = directory / "CMakeLists.txt"
        if not cmake.is_file():
            continue
        text = cmake.read_text()
        caps = dict(re.findall(r"set\s*\(\s*(\w+)\s+\$\{\w+\}\.(\w+)\s*\)", strip_comments(text)))
        for target, items in link_blocks(text):
            via = subtarget_name(target, caps) or target
            for item in items:
                link(module, item, via)

    consumers = [(f"example:{cmake.parent.name}", cmake) for cmake in sorted((root / "examples").glob("*/CMakeLists.txt"))]
    tick = root / "benchmarks" / "tick_to_trade" / "CMakeLists.txt"
    if tick.is_file():
        consumers.append(("benchmark:tick_to_trade", tick))
    for consumer, cmake in consumers:
        for _, items in link_blocks(cmake.read_text()):
            for item in items:
                link(consumer, item, None)
    return edges, set(modules)


def check_map(root, design, problems):
    declared, modules = cmake_edges(root)
    try:
        data = read_call(design / "map.js", "map")
    except FileNotFoundError:
        data = {"modules": [], "edges": []}
        problems.add("map.js: missing")
    except (ValueError, json.JSONDecodeError) as error:
        problems.add(f"map.js: {error}")
        return
    drawn = {}
    for edge in data.get("edges", []):
        drawn[(edge.get("from"), edge.get("to"))] = set(edge.get("via", []))
    for (source, target), via in sorted(declared.items()):
        if (source, target) not in drawn:
            through = f" (via {', '.join(sorted(via))})" if via else ""
            problems.add(f"map.js: edge {source} -> {target}{through} is declared in CMake but not in the map")
        elif drawn[(source, target)] != via:
            problems.add(f"map.js: edge {source} -> {target} comes through {', '.join(sorted(via)) or 'no sub-target'} "
                         f"in CMake, the map says {', '.join(sorted(drawn[(source, target)])) or 'none'}")
    for source, target in sorted(drawn):
        if (source, target) not in declared:
            problems.add(f"map.js: edge {source} -> {target} is in the map but not declared in CMake")
    on_map = {module.get("id") for module in data.get("modules", [])}
    if data.get("modules"):
        for module in sorted(modules - on_map):
            problems.add(f"map.js: module {module} is not on the map")


# ---------------------------------------------------------------------------------------------------------------------
# Traces.

def apply(state, patch):
    """One step's `set`, as viewer.js applies it: each key replaced, null deleting it."""
    for group, keys in (patch or {}).items():
        target = state.setdefault(group, {})
        for key, value in (keys or {}).items():
            if value is None:
                target.pop(key, None)
            else:
                target[key] = json.loads(json.dumps(value))
        if not target:
            del state[group]
    return state


def load_traces(design, problems):
    traces = []
    for path in sorted((design / "traces").glob("*.js")):
        where = f"traces/{path.name}"
        try:
            data = read_call(path, "trace")
        except (ValueError, json.JSONDecodeError) as error:
            problems.add(f"{where}: {error}")
            continue
        if data.get("id") != path.stem:
            problems.add(f"{where}: id {data.get('id')} does not match the file name")
        traces.append((where, path.stem, data))
    return traces


def check_index(design, traces, problems):
    index = design / "index.html"
    loaded = re.findall(r'<script\s+src="traces/([^"]+)\.js"', index.read_text()) if index.is_file() else []
    present = {stem for _, stem, _ in traces} | {path.stem for path in (design / "traces").glob("*.js")}
    for stem in sorted(present - set(loaded)):
        problems.add(f"index.html: traces/{stem}.js is not loaded")
    for stem in loaded:
        if stem not in present:
            problems.add(f"index.html: loads traces/{stem}.js, which does not exist")


def check_trace(root, where, data, problems):
    lanes = data.get("lanes") or []
    for lane in lanes:
        if lane not in LANES:
            problems.add(f"{where}: lane {lane} is not one the page knows")
    if data.get("script"):
        if not (root / data["script"]).is_file():
            problems.add(f"{where}: script not found: {data['script']}")
    elif data.get("test"):
        test = data["test"]
        path = root / test.get("file", "")
        if not path.is_file() or test.get("name", "") not in path.read_text():
            problems.add(f"{where}: test not found: {test.get('name')} in {test.get('file')}")
    else:
        problems.add(f"{where}: neither a script nor a test")
    if data.get("script") and data.get("descriptor") is not None:
        bound = data.get("bound")
        if not (isinstance(bound, list) and len(bound) == 2 and all(isinstance(line, int) for line in bound)):
            problems.add(f"{where}: a trace with a script and a descriptor names no bound, the first and last script "
                         f"lines its connection has a descriptor")
    sources = {}
    for number, step in enumerate(data.get("steps") or [], start=1):
        here = f"{where}: step {number}"
        if step.get("lane") not in lanes:
            problems.add(f"{here}: lane {step.get('lane')} not declared")
        if "from" in step and step["from"] not in lanes:
            problems.add(f"{here}: from {step['from']} not declared")
        for field in ("call", "at", "text"):
            if not isinstance(step.get(field), str) or not step.get(field):
                problems.add(f"{here}: no {field}")
        for group in (step.get("set") or {}):
            if group not in GROUPS:
                problems.add(f"{here}: unknown group {group}")
        if "line" in step and not isinstance(step["line"], int):
            problems.add(f"{here}: line {step['line']} is not a number")
        at = step.get("at")
        if isinstance(at, str) and at:
            path = root / at
            if not path.is_file():
                problems.add(f"{here}: file not found: {at}")
            elif isinstance(step.get("call"), str):
                name = step["call"].split("::")[-1]
                text = sources.setdefault(at, path.read_text())
                if not re.search(r"\b" + re.escape(name) + r"\s*\(", text):
                    problems.add(f"{here}: {name} not found in {at}")
                elif path.suffix == ".hpp" and "::" in step["call"]:
                    # `at` is the file that defines the function: a header that only declares it is the wrong one
                    # when the source beside it holds `Class::name(` (or `Class<T>::name(`).
                    source = path.with_suffix(".cpp")
                    owner = re.escape(step["call"].rsplit("::", 1)[0].split("::")[-1])
                    if source.is_file() and re.search(r"\b" + owner + r"(<[^>]*>)?::" + re.escape(name) + r"\s*\(",
                                                      sources.setdefault(str(source), source.read_text())):
                        problems.add(f"{here}: {step['call']} is defined in {source.relative_to(root)}")
        see = step.get("see")
        if isinstance(see, str) and not (root / see.split("#", 1)[0]).exists():
            problems.add(f"{here}: see not found: {see}")
    return len(data.get("steps") or [])


# ---------------------------------------------------------------------------------------------------------------------
# The capture.

def find_capture(build):
    for path in sorted(build.rglob("scenario_capture")):
        if path.is_file() and os.access(path, os.X_OK):
            return path
    return None


def compare_capture(root, capture, where, data, problems, seen_keys):
    command = [str(capture), str(root / data["script"])]
    if data.get("congestion"):
        command += ["--congestion", data["congestion"]]
    run = subprocess.run(command, capture_output=True, text=True, timeout=120)
    if run.returncode != 0:
        problems.add(f"{where}: the capture failed: {run.stderr.strip()}")
        return 0
    document = json.loads(run.stdout)
    lines = {entry["line"]: entry for entry in document.get("lines", [])}
    for entry in lines.values():
        seen_keys["stack"].update(entry.get("stack", {}))
        for record in entry.get("connections", []):
            seen_keys["connection"].update(key for key in record if key != "descriptor")
    descriptor = data.get("descriptor")
    held = sorted(number for number, entry in lines.items()
                  if any(record.get("descriptor") == descriptor for record in entry.get("connections", [])))
    bound = data.get("bound")
    if descriptor is not None and isinstance(bound, list) and len(bound) == 2:
        inside = sorted(number for number in lines if bound[0] <= number <= bound[1])
        if held != inside:
            holds = f"from line {held[0]} to line {held[-1]}" if held else "at no line"
            problems.add(f"{where}: bound is [{bound[0]}, {bound[1]}], the capture holds descriptor {descriptor} {holds}")
    compared = 0
    compared_connection = 0
    state = apply({}, data.get("initial"))
    for number, step in enumerate(data.get("steps") or [], start=1):
        apply(state, step.get("set"))
        if "line" not in step:
            continue
        line = step["line"]
        captured = lines.get(line)
        if captured is None:
            problems.add(f"{where}: step {number}: line {line} is not in the capture")
            continue
        flat = {key: value for group in state.values() for key, value in group.items()}
        expected = dict(captured.get("stack", {}))
        record = next((item for item in captured.get("connections", [])
                       if item.get("descriptor") == data.get("descriptor")), None)
        if record is not None:
            expected.update({key: value for key, value in record.items() if key != "descriptor"})
        for key, value in expected.items():
            if key not in flat:
                continue
            mine = flat[key]
            if key == "queue" and isinstance(mine, list):
                mine = [{field: row.get(field) for field in QUEUE_FIELDS} for row in mine]
                value = [{field: row.get(field) for field in QUEUE_FIELDS} for row in value]
            if mine == value:
                compared += 1
                if key not in captured.get("stack", {}):
                    compared_connection += 1
            else:
                problems.add(f"{where}: step {number} (line {line}): {key} is {json.dumps(mine)}, "
                             f"the capture says {json.dumps(value)}")
    if descriptor is not None and compared_connection == 0:
        problems.add(f"{where}: no connection value was compared: check the descriptor, the bound and the keys")
    return compared


def check_captured_keys(design, seen_keys, problems):
    if not seen_keys["connection"]:
        return
    try:
        listed = read_call(design / "captured-keys.js", "capturedKeys")
    except (FileNotFoundError, ValueError, json.JSONDecodeError) as error:
        problems.add(f"captured-keys.js: {error}")
        return
    for group in ("stack", "connection"):
        names = set(listed.get(group, [])) if isinstance(listed, dict) else set()
        for key in sorted(names - seen_keys[group]):
            problems.add(f"captured-keys.js: {group} key {key} is listed but the capture has no such key")
        for key in sorted(seen_keys[group] - names):
            problems.add(f"captured-keys.js: the capture has the {group} key {key}, which is not listed")


# ---------------------------------------------------------------------------------------------------------------------
# The browser.

def dump_dom(chrome, url):
    run = subprocess.run([chrome, "--headless", "--disable-gpu", "--no-sandbox", "--dump-dom", url],
                         capture_output=True, text=True, timeout=120)
    return run.stdout


def text_of(fragment):
    return html.unescape(re.sub(r"<[^>]+>", "\n", fragment)).strip()


def check_browser(chrome, design, traces, problems):
    page = (design / "index.html").resolve().as_uri()
    dom = dump_dom(chrome, f"{page}?selftest")
    match = re.search(r'id="selftest-result"[^>]*>([^<]*)<', dom)
    result = html.unescape(match.group(1)).strip() if match else ""
    if not result.startswith("PASS"):
        for line in result.splitlines() or ["no result: the page did not run"]:
            problems.add(f"selftest: {line}")
    for where, stem, _ in traces:
        dom = dump_dom(chrome, f"{page}#{stem}/1")
        errors = re.search(r'<div id="errors"[^>]*>(.*?)</div>', dom, re.S)
        for line in (text_of(errors.group(1)).splitlines() if errors else []):
            if line.strip():
                problems.add(f"{where}: page error: {line.strip()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--build", type=Path, help="a build directory holding scenario_capture")
    parser.add_argument("--browser", help="a Chrome or Chromium executable, for the self-test and the page errors")
    arguments = parser.parse_args()
    root = arguments.root.resolve()
    design = root / "docs" / "design"
    problems = Problems()

    check_map(root, design, problems)
    traces = load_traces(design, problems)
    check_index(design, traces, problems)
    steps = sum(check_trace(root, where, data, problems) for where, _, data in traces)

    compared = 0
    if arguments.build:
        capture = find_capture(arguments.build.resolve())
        if capture is None:
            problems.add(f"--build: no scenario_capture under {arguments.build}")
        else:
            seen_keys = {"stack": set(), "connection": set()}
            for where, _, data in traces:
                if data.get("script"):
                    compared += compare_capture(root, capture, where, data, problems, seen_keys)
            check_captured_keys(design, seen_keys, problems)

    if arguments.browser:
        check_browser(arguments.browser, design, traces, problems)

    for line in problems.lines:
        print(line)
    if problems.lines:
        return 1
    print(f"ok: {len(traces)} traces, {steps} steps, {compared} captured values compared")
    return 0


if __name__ == "__main__":
    sys.exit(main())
