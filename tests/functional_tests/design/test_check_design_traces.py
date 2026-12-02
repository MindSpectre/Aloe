"""Tests of scripts/check-design-traces.py over small trees built in a temporary directory.

Each test writes two modules' CMake files and umbrellas, the design page's data files, one trace, one source file and,
for --build, a fake scenario_capture that prints canned JSON; then it runs the check and reads its exit code and output.
"""

import json
import os
import stat
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

CHECK = Path(os.environ.get("ALOE_CHECK_SCRIPT",
                            Path(__file__).resolve().parents[3] / "scripts" / "check-design-traces.py"))

CORE_CMAKE = """\
set(CORE ${COMMON}.Core)
add_library(${CORE}.Clock STATIC
        clock/clock.hpp
)
add_combined_library(${CORE} DIRECTORIES export SOURCES export/aloe/core LIBRARIES ${CORE}.Clock)
add_library(Aloe::Common::Core ALIAS ${CORE})
"""

WIRE_CMAKE = """\
set(WIRE ${COMMON}.Wire)
add_library(${WIRE}.Bytes INTERFACE
        bytes/bytes.hpp
)
target_link_libraries(${WIRE}.Bytes INTERFACE
        Aloe::Common::Core
)
add_library(${WIRE}.Ethernet INTERFACE
        ethernet/ethernet.hpp
)
target_link_libraries(${WIRE}.Ethernet INTERFACE
        ${WIRE}.Bytes
)
add_library(Aloe::Common::Wire ALIAS ${WIRE})
"""

MAP = {
    "modules": [
        {"id": "core", "group": "common", "kind": "foundation", "page": "docs/architecture/core.md",
         "summary": "s", "types": [], "subtargets": ["Core.Clock"]},
        {"id": "wire", "group": "common", "kind": "foundation", "page": "docs/architecture/wire.md",
         "summary": "s", "types": [], "subtargets": ["Wire.Bytes", "Wire.Ethernet"]},
    ],
    "external": [],
    "consumers": [],
    "edges": [{"from": "wire", "to": "core", "via": ["Wire.Bytes"]}],
}

CAPTURED_KEYS = {"stack": ["nodes_available", "send_nodes_available"], "connection": ["state", "snd.una", "queue"]}


def trace(**overrides):
    base = {
        "id": "t", "title": "T", "summary": "s", "script": "tests/scenarios/tcp/x.pkt", "test": None,
        "descriptor": 4, "bound": [3, 3], "lanes": ["peer", "stack"], "initial": {},
        "steps": [
            {"lane": "stack", "from": "peer", "call": "Bytes::parse", "at": "common/wire/bytes/bytes.hpp",
             "text": "t", "set": {"connection": {"state": "Established"}}, "line": 3},
        ],
    }
    base.update(overrides)
    return base


def capture(lines):
    return {"script": "x.pkt", "congestion": "newreno", "neighbours": "static", "lines": lines}


def connection(**values):
    record = {"descriptor": 4, "state": "Established", "snd.una": 1, "queue": []}
    record.update(values)
    return record


def line(number, connections, nodes=10):
    return {"line": number, "stack": {"nodes_available": nodes, "send_nodes_available": 9},
            "connections": connections}


class CheckDesignTraces(unittest.TestCase):

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        self.write("common/core/CMakeLists.txt", CORE_CMAKE)
        self.write("common/core/export/aloe/core", "#pragma once\n")
        self.write("common/wire/CMakeLists.txt", WIRE_CMAKE)
        self.write("common/wire/export/aloe/wire", "#pragma once\n")
        self.write("common/wire/bytes/bytes.hpp", "inline int parse(int x) { return x; }\n")
        self.write("tests/scenarios/tcp/x.pkt", "0 socket(..., SOCK_STREAM, IPPROTO_TCP) = 3\n")
        self.write_map(MAP)
        self.write("docs/design/captured-keys.js", f"Aloe.capturedKeys({json.dumps(CAPTURED_KEYS)});\n")
        self.write_trace(trace())
        self.write_index(["t"])

    def tearDown(self):
        self.directory.cleanup()

    def write(self, relative, text):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def write_map(self, data):
        self.write("docs/design/map.js", f"Aloe.map({json.dumps(data, indent=2)});\n")

    def write_trace(self, data, name="t"):
        self.write(f"docs/design/traces/{name}.js", f"Aloe.trace({json.dumps(data, indent=2)});\n")

    def write_index(self, names):
        scripts = "\n".join(f'<script src="traces/{name}.js"></script>' for name in names)
        self.write("docs/design/index.html", f"<!doctype html>\n<script src=\"viewer.js\"></script>\n{scripts}\n")

    def fake_capture(self, document=None, fail=None):
        """A scenario_capture under build/ that prints `document` as JSON, or fails with `fail` on stderr."""
        build = self.root / "build"
        if fail is not None:
            body = f"echo {json.dumps(fail)} >&2\nexit 1\n"
        else:
            (build / "capture.json").parent.mkdir(parents=True, exist_ok=True)
            (build / "capture.json").write_text(json.dumps(document))
            body = f'cat "{build / "capture.json"}"\n'
        path = self.write("build/tests/unit_tests/scenarios/scenario_capture", "#!/bin/sh\n" + body)
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
        return build

    def check(self, *arguments):
        result = subprocess.run([sys.executable, str(CHECK), "--root", str(self.root), *arguments],
                                capture_output=True, text=True, timeout=60)
        return result.returncode, result.stdout + result.stderr

    def assert_fails_with(self, expected, *arguments):
        code, output = self.check(*arguments)
        self.assertEqual(code, 1, output)
        self.assertIn(expected, output)

    def test_a_consistent_tree_passes(self):
        code, output = self.check()
        self.assertEqual(code, 0, output)
        self.assertIn("ok: 1 traces, 1 steps", output)
        build = self.fake_capture(capture([line(3, [connection()])]))
        code, output = self.check("--build", str(build))
        self.assertEqual(code, 0, output)
        self.assertIn("1 captured values compared", output)

    def test_an_edge_missing_from_the_map_fails(self):
        self.write_map({**MAP, "edges": []})
        self.assert_fails_with("map.js: edge wire -> core (via Wire.Bytes) is declared in CMake but not in the map")

    def test_an_edge_cmake_does_not_declare_fails(self):
        self.write_map({**MAP, "edges": MAP["edges"] + [{"from": "core", "to": "wire", "via": ["Core.Clock"]}]})
        self.assert_fails_with("map.js: edge core -> wire is in the map but not declared in CMake")

    def test_a_function_missing_from_its_file_fails(self):
        data = trace()
        data["steps"][0]["call"] = "Bytes::missing"
        self.write_trace(data)
        self.assert_fails_with("traces/t.js: step 1: missing not found in common/wire/bytes/bytes.hpp")

    def test_a_header_whose_source_defines_the_function_fails(self):
        self.write("common/wire/bytes/bytes.hpp", "class Bytes { int parse(int x); };\n")
        self.write("common/wire/bytes/bytes.cpp", "int Bytes::parse(int x) { return x; }\n")
        data = trace()
        data["steps"][0]["call"] = "Bytes::parse"
        self.write_trace(data)
        self.assert_fails_with("traces/t.js: step 1: Bytes::parse is defined in common/wire/bytes/bytes.cpp")

    def test_an_undeclared_lane_fails(self):
        data = trace()
        data["steps"][0]["lane"] = "receiver"
        self.write_trace(data)
        self.assert_fails_with("traces/t.js: step 1: lane receiver not declared")

    def test_a_trace_file_the_page_does_not_load_fails(self):
        self.write_index([])
        self.assert_fails_with("index.html: traces/t.js is not loaded")

    def test_a_captured_value_that_differs_fails(self):
        build = self.fake_capture(capture([line(3, [connection(state="SynReceived")])]))
        self.assert_fails_with('traces/t.js: step 1 (line 3): state is "Established", the capture says "SynReceived"',
                               "--build", str(build))

    def test_connection_keys_are_skipped_before_the_descriptor_is_bound(self):
        data = trace(bound=[4, 4])
        data["steps"][0]["set"]["shard"] = {"nodes_available": 10}
        data["steps"].append({"lane": "stack", "call": "Bytes::parse", "at": "common/wire/bytes/bytes.hpp",
                              "text": "t", "line": 4})
        self.write_trace(data)
        build = self.fake_capture(capture([line(3, []), line(4, [connection()])]))
        code, output = self.check("--build", str(build))
        self.assertEqual(code, 0, output)
        self.assertIn("3 captured values compared", output)  # nodes at 3; nodes and state at 4, not state at 3

    def test_a_bound_the_capture_disagrees_with_fails(self):
        self.write_trace(trace(bound=[3, 3]))
        build = self.fake_capture(capture([line(3, [connection()]), line(4, [connection()])]))
        self.assert_fails_with("traces/t.js: bound is [3, 3], the capture holds descriptor 4 from line 3 to line 4",
                               "--build", str(build))

    def test_a_trace_that_compares_no_connection_value_fails(self):
        data = trace(descriptor=5)
        self.write_trace(data)
        build = self.fake_capture(capture([line(3, [connection()])]))
        self.assert_fails_with("traces/t.js: no connection value was compared", "--build", str(build))

    def test_a_script_trace_without_a_bound_fails(self):
        data = trace()
        del data["bound"]
        self.write_trace(data)
        self.assert_fails_with("traces/t.js: a trace with a script and a descriptor names no bound")

    def test_a_deleted_key_is_not_compared(self):
        data = trace(bound=[3, 4])
        data["steps"].append({"lane": "stack", "call": "Bytes::parse", "at": "common/wire/bytes/bytes.hpp",
                              "text": "t", "set": {"connection": {"state": None}}, "line": 4})
        self.write_trace(data)
        build = self.fake_capture(capture([line(3, [connection()]), line(4, [connection(state="Closed")])]))
        code, output = self.check("--build", str(build))
        self.assertEqual(code, 0, output)
        self.assertIn("1 captured values compared", output)

    def test_a_failing_capture_fails_with_its_message(self):
        build = self.fake_capture(fail="x.pkt:6: the segment does not match")
        code, output = self.check("--build", str(build))
        self.assertEqual(code, 1, output)
        self.assertIn("traces/t.js: the capture failed:", output)
        self.assertIn("x.pkt:6: the segment does not match", output)

    def test_a_queue_is_compared_row_by_row(self):
        row = {"range": "1:1001", "reported": False, "lost": False, "lent": True}
        data = trace()
        data["steps"][0]["set"]["retransmission"] = {"queue": [{**row, "packet": "P2"}]}
        self.write_trace(data)
        build = self.fake_capture(capture([line(3, [connection(queue=[row])])]))
        code, output = self.check("--build", str(build))
        self.assertEqual(code, 0, output)
        self.assertIn("2 captured values compared", output)
        build = self.fake_capture(capture([line(3, [connection(queue=[{**row, "lent": False}])])]))
        self.assert_fails_with("traces/t.js: step 1 (line 3): queue is", "--build", str(build))


if __name__ == "__main__":
    unittest.main()
