#!/usr/bin/env python3
"""Drive the structured-output commands of `acvm` and assert their contracts.

`calls`, `size --json`, `ir --json` and `bench` are the data behind everything an
editor panel shows: the call graph, the bytecode listing, the size breakdown and
the optimisation comparison. Their JSON is a contract with the tools that read
it, so these checks pin down the field names and the relationships between them
(on `size`, the bytes add up; on `calls`, a recursive function is flagged and an
indirect call is not invented as an edge) rather than exact timings.

Usage:

    python tests/check_tooling.py [path/to/acvm]

Exits non-zero and prints each failed check.
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIXTURE = os.path.join(ROOT, "tests", "tooling_fixture.ax")

# A program with the three shapes a direct-call graph cannot answer alone:
# a function only reached through a function value (`target`), a function no
# path reaches (`unused`), and a self-recursive one (`recurse`).
GRAPH = """\
function target(int x):int {
    return x;
}

function apply(int value, Func<int, int> transform):int {
    return transform(value);
}

function unused():void {
    eof: pass;
}

function recurse(int n):int {
    if (n <= 0) { return 0; }
    return recurse(n - 1);
}

function main():void {
    int r = apply(3, target);
    int s = recurse(2);
    print(r + s); print("\\n");
    eof: pass;
}
"""


class Checks:
    def __init__(self):
        self.passed = 0
        self.failures = []

    def check(self, condition, label, detail=""):
        if condition:
            self.passed += 1
            return True
        message = label + (": " + str(detail) if detail else "")
        self.failures.append(message)
        print("FAIL: " + message)
        return False

    def equal(self, actual, expected, label):
        return self.check(actual == expected, label, "got %r, want %r" % (actual, expected))


def run(acvm, args):
    return subprocess.run(
        [acvm] + args, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )


def decode(data):
    return data.decode("utf-8", "replace")


def parse_json(checks, result, label):
    if not checks.check(result.returncode == 0, label + " exits 0", decode(result.stderr)[:300]):
        return None
    try:
        return json.loads(decode(result.stdout))
    except Exception as error:  # noqa: BLE001 - a parse failure is the check
        checks.check(False, label + " prints JSON", str(error))
        return None


def check_help(checks, acvm):
    reply = run(acvm, ["help"])
    text = decode(reply.stdout)
    for word in ("calls", "bench", "dap", "size"):
        checks.check(("  " + word) in text, "help lists " + word, text[:600])
    rejected = run(acvm, ["dap", "extra"])
    checks.check(rejected.returncode != 0, "'dap' rejects arguments")
    checks.check(
        b"'dap' takes no arguments" in rejected.stderr,
        "'dap' argument error names the command",
        rejected.stderr[:200],
    )
    rejected = run(acvm, ["run", FIXTURE, "--json"])
    checks.check(rejected.returncode != 0, "'--json' is not accepted by 'run'")
    checks.check(
        b"'--json' is only supported by 'ir', 'size', 'calls' and 'bench'" in rejected.stderr,
        "'--json' rejection names the commands that take it",
        rejected.stderr[:300],
    )


def check_calls(checks, acvm, workdir):
    text = run(acvm, ["calls", "tests/tooling_fixture.ax"])
    checks.equal(text.returncode, 0, "calls text exits 0")
    output = decode(text.stdout)
    checks.check(
        "4 function(s), 3 direct call site(s), 0 indirect call site(s)" in output,
        "calls header counts",
        output.splitlines()[:1],
    )
    for expected in (
        "main  tooling_fixture.ax:35  [entry]",
        "-> first  tooling_fixture.ax:36",
        "-> second  tooling_fixture.ax:37",
        "-> third  tooling_fixture.ax:38",
    ):
        checks.check(expected in output, "calls text has " + expected, output[:500])
    checks.check("uncalled:" not in output, "fixture has no uncalled functions")
    checks.check("recursive:" not in output, "fixture has no recursive functions")

    data = parse_json(checks, run(acvm, ["calls", FIXTURE, "--json"]), "calls --json")
    if data is None:
        return
    for key in ("file", "optimize", "functions", "edges", "roots", "uncalled", "recursive",
                "directCallSites", "indirectCallSites"):
        checks.check(key in data, "calls JSON has " + key)
    checks.check("\\" not in data.get("file", "\\"), "calls file uses forward slashes")
    checks.equal(data.get("optimize"), "O2", "calls optimize level")
    checks.equal(data.get("directCallSites"), 3, "calls direct site count")
    checks.equal(data.get("indirectCallSites"), 0, "calls indirect site count")

    functions = data["functions"]
    checks.equal([f["name"] for f in functions], ["first", "second", "third", "main"],
                 "calls functions are in module order")
    by_name = {f["name"]: f for f in functions}
    for index, function in enumerate(functions):
        checks.equal(function["index"], index, function["name"] + " index matches position")
        checks.check(function["file"] and function["file"].endswith("tooling_fixture.ax"),
                     function["name"] + " has the source file")
        checks.check(function["kind"] == "function", function["name"] + " kind")
    checks.equal(by_name["main"]["line"], 35, "main declaration line")
    checks.equal(by_name["main"]["signature"], "function main(): void", "main signature")
    checks.check(by_name["main"]["root"] and by_name["main"]["reachable"], "main is root and reachable")
    checks.check(by_name["first"]["line"] == 13, "first declaration line")
    checks.equal(by_name["first"]["signature"], "function first(int32 a, int32 b): int32",
                 "first signature")
    checks.equal([c["name"] for c in by_name["main"]["calls"]],
                 ["first", "second", "third"], "main's callees")

    edges = data["edges"]
    checks.equal(len(edges), 3, "calls edge count")
    main_index = by_name["main"]["index"]
    checks.equal([(e["from"], e["to"], e["line"], e["tail"]) for e in edges],
                 [(main_index, 0, 36, False), (main_index, 1, 37, False), (main_index, 2, 38, False)],
                 "calls edges")
    for edge in edges:
        checks.check(edge["file"].endswith("tooling_fixture.ax"), "edge has source file")
    checks.equal(data["roots"], [main_index], "calls roots")
    checks.equal(data["uncalled"], [], "fixture uncalled")
    checks.equal(data["recursive"], [], "fixture recursive")

    graph = os.path.join(workdir, "graph.ax")
    with open(graph, "w", encoding="utf-8") as handle:
        handle.write(GRAPH)

    checks.equal(run(acvm, ["run", graph]).returncode, 0, "graph fixture runs")
    graph_text = decode(run(acvm, ["calls", graph]).stdout)
    checks.check("-> <value>  graph.ax:6" in graph_text, "indirect call site shown", graph_text)
    checks.check("recursive: recurse" in graph_text, "recursive function listed", graph_text)
    checks.check("uncalled: target unused" in graph_text, "uncalled functions listed", graph_text)
    checks.check("[recursive]" in graph_text, "recursive function marked")

    graph_data = parse_json(checks, run(acvm, ["calls", graph, "--json"]), "calls graph --json")
    if graph_data is None:
        return
    graph_functions = {f["name"]: f for f in graph_data["functions"]}
    checks.equal(graph_data["directCallSites"], 3, "graph direct site count")
    checks.equal(graph_data["indirectCallSites"], 1, "graph indirect site count")
    target = graph_functions["target"]
    checks.check(not target["reachable"], "function reached only through a value is not marked reachable")
    checks.check(not target["root"], "target is not a root")
    checks.equal(graph_data["uncalled"], [graph_functions["target"]["index"],
                                          graph_functions["unused"]["index"]],
                 "graph uncalled list")
    recurse = graph_functions["recurse"]
    checks.check(recurse["recursive"], "self call marks the function recursive")
    checks.equal(graph_data["recursive"], [recurse["index"]], "graph recursive list")
    apply = graph_functions["apply"]
    checks.equal(apply["calls"], [], "apply has no direct callee")
    checks.equal(len(apply["indirectCalls"]), 1, "apply has one indirect call")
    checks.check(apply["indirectCalls"][0]["line"] == 6, "indirect call line")
    checks.check(apply["indirectCalls"][0]["file"].endswith("graph.ax"), "indirect call file")
    checks.equal(graph_data["roots"], [graph_functions["main"]["index"]], "graph roots")


def check_size(checks, acvm):
    text = run(acvm, ["size", "tests/tooling_fixture.ax"])
    checks.equal(text.returncode, 0, "size text exits 0")
    output = decode(text.stdout)
    checks.check("largest: main" in output, "size text names largest", output)
    checks.check("bytes of bytecode" in output, "size text prints total", output)
    checks.check("{" not in output, "size text is not JSON")

    data = parse_json(checks, run(acvm, ["size", FIXTURE, "--json"]), "size --json")
    if data is None:
        return
    for key in ("file", "optimize", "instructionSize", "totalBytes", "totalInstructions",
                "largest", "functions"):
        checks.check(key in data, "size JSON has " + key)
    checks.check("\\" not in data["file"], "size file uses forward slashes")
    checks.equal(data["optimize"], "O2", "size optimize level")
    checks.equal(data["instructionSize"], 12, "instruction size")
    functions = data["functions"]
    checks.equal(len(functions), 4, "size function count")
    checks.check(all(f["bytes"] == f["instructions"] * data["instructionSize"] for f in functions),
                 "every function's bytes are its instructions times the instruction size")
    checks.equal(data["totalBytes"], sum(f["bytes"] for f in functions), "totalBytes is the sum")
    checks.equal(data["totalInstructions"], sum(f["instructions"] for f in functions),
                 "totalInstructions is the sum")
    checks.equal(data["totalBytes"], data["totalInstructions"] * data["instructionSize"],
                 "totalBytes matches totalInstructions")
    sizes = [f["bytes"] for f in functions]
    checks.equal(sizes, sorted(sizes, reverse=True), "size rows are sorted by bytes")
    for function in functions:
        for key in ("index", "name", "bytes", "share", "instructions", "constants", "frame",
                    "synthetic"):
            checks.check(key in function, "size row has " + key)
        checks.check(abs(function["share"] - function["bytes"] / data["totalBytes"]) < 1e-9,
                     function["name"] + " share is bytes over total")
    checks.check(abs(sum(f["share"] for f in functions) - 1.0) < 1e-9, "shares sum to 1")
    largest = data["largest"]
    checks.equal(largest["name"], "main", "largest is main")
    checks.equal(largest["bytes"], max(sizes), "largest has the largest byte count")


def check_ir(checks, acvm):
    text = run(acvm, ["ir", "tests/tooling_fixture.ax"])
    checks.equal(text.returncode, 0, "ir text exits 0")
    checks.check("function first" in decode(text.stdout), "ir text lists functions")

    data = parse_json(checks, run(acvm, ["ir", FIXTURE, "--json"]), "ir --json")
    if data is None:
        return
    for key in ("file", "optimize", "summary", "globals", "functions"):
        checks.check(key in data, "ir JSON has " + key)
    checks.equal(data["optimize"], "O2", "ir optimize level")
    summary = data["summary"]
    for key in ("functions", "synthetic", "globals", "strings", "memTypes", "globalDataSize",
                "instructions", "entryPoint", "initFunction"):
        checks.check(key in summary, "ir summary has " + key)
    functions = data["functions"]
    checks.equal(len(functions), 4, "ir function count")
    checks.equal(summary["functions"], 4, "ir summary user function count")
    checks.equal(summary["instructions"], sum(f["instructions"] for f in functions),
                 "ir summary instruction count")
    for index, function in enumerate(functions):
        checks.equal(function["index"], index, function["name"] + " index")
        checks.equal(function["instructions"], len(function["code"]),
                     function["name"] + " instruction count matches code length")
        checks.equal([instruction["ip"] for instruction in function["code"]],
                     list(range(len(function["code"]))), function["name"] + " ips are sequential")
        for key in ("name", "args", "frame", "returnsValue", "isProcess", "isEventCondition",
                    "synthetic", "external", "externalLibrary", "externalSymbol", "instructions",
                    "constants", "code"):
            checks.check(key in function, "ir function has " + key)
        for instruction in function["code"]:
            for key in ("ip", "op", "operands", "a", "b", "file", "line"):
                checks.check(key in instruction, "ir instruction has " + key)

    first = functions[0]
    checks.equal(first["name"], "first", "ir first function name")
    checks.equal(first["args"], 2, "first takes two args")
    checks.equal(first["returnsValue"], True, "first returns a value")
    checks.equal(first["code"][0]["op"], "LOAD_LOCAL", "first instruction opcode")
    checks.equal(first["code"][0]["operands"], "frame+4 i32", "first instruction operands")
    checks.equal(first["code"][0]["line"], 14, "first instruction line")
    checks.check(first["code"][0]["file"].endswith("tooling_fixture.ax"), "first instruction file")
    checks.equal(summary["entryPoint"], functions[3]["index"], "entryPoint indexes main")
    checks.equal(summary["initFunction"], -1, "fixture has no init function")

    unoptimized = parse_json(checks, run(acvm, ["ir", FIXTURE, "-O0", "--json"]), "ir -O0 --json")
    if unoptimized is not None:
        checks.equal(unoptimized["optimize"], "O0", "ir honours -O0 in JSON")
        checks.check(unoptimized["summary"]["instructions"] >= summary["instructions"],
                     "-O0 has at least as many instructions as -O2")


def check_bench(checks, acvm):
    data = parse_json(checks, run(acvm, ["bench", FIXTURE, "--runs", "1", "--json"]),
                      "bench --json")
    if data is None:
        return
    for key in ("file", "runs", "jitSupported", "tiers", "cells"):
        checks.check(key in data, "bench JSON has " + key)
    checks.equal(data["runs"], 1, "bench runs count")
    tiers = data["tiers"]
    checks.check(tiers and tiers[0] == "interp", "bench starts with the interpreter")
    if data["jitSupported"]:
        checks.check("jit-c1" in tiers and "jit-c2" in tiers, "JIT tiers listed when supported")
    else:
        checks.equal(tiers, ["interp"], "only the interpreter without JIT")
    cells = data["cells"]
    checks.equal(len(cells), 5 * len(tiers), "bench cell count")
    pairs = set()
    for cell in cells:
        for key in ("optimize", "tier", "ok", "timeMs", "instructions", "codeBytes", "functions"):
            checks.check(key in cell, "bench cell has " + key)
        checks.check(cell["ok"] is True, "bench cell " + cell["optimize"] + "/" + cell["tier"] + " ok")
        checks.check(isinstance(cell["timeMs"], (int, float)) and cell["timeMs"] >= 0,
                     "bench time is a non-negative number")
        checks.check(cell["codeBytes"] > 0, "bench code size is positive")
        checks.equal(cell["functions"], 4, "bench function count")
        if cell["tier"] == "interp":
            checks.check(isinstance(cell["instructions"], int) and cell["instructions"] > 0,
                         "interpreter counts instructions")
        else:
            checks.check(cell["instructions"] is None, "JIT cells have no instruction count")
        pairs.add((cell["optimize"], cell["tier"]))
    expected = {(o, t) for o in ("O0", "O1", "O2", "O3", "O4") for t in tiers}
    checks.equal(pairs, expected, "bench covers every level and tier")

    text = run(acvm, ["bench", "tests/tooling_fixture.ax", "--runs", "1"])
    checks.equal(text.returncode, 0, "bench text exits 0")
    output = decode(text.stdout)
    checks.check("optimize  tier" in output and "time(ms)" in output, "bench table header", output)
    checks.check("O0        interp" in output, "bench table has O0 interpreter row", output)
    checks.check("-O4" in output, "bench notes what -O4 changes", output)

    bad = run(acvm, ["bench", FIXTURE, "--runs", "0"])
    checks.check(bad.returncode != 0, "bench rejects --runs 0")
    checks.check(b"--runs" in bad.stderr, "bench --runs error names the flag", bad.stderr[:200])


def main():
    if len(sys.argv) > 1:
        acvm = sys.argv[1]
    else:
        candidate = os.path.join(ROOT, "build", "bin", "acvm.exe" if os.name == "nt" else "acvm")
        acvm = candidate if os.path.exists(candidate) else "acvm"
    acvm = os.path.abspath(acvm)

    checks = Checks()
    workdir = tempfile.mkdtemp(prefix="acvm_tooling_")
    try:
        check_help(checks, acvm)
        check_calls(checks, acvm, workdir)
        check_size(checks, acvm)
        check_ir(checks, acvm)
        check_bench(checks, acvm)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    if checks.failures:
        print("\ncheck_tooling.py: %d of %d checks failed" % (
            len(checks.failures), checks.passed + len(checks.failures)))
        return 1
    print("check_tooling.py: %d checks passed" % checks.passed)
    return 0


if __name__ == "__main__":
    sys.exit(main())
