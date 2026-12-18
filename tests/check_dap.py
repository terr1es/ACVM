#!/usr/bin/env python3
"""Drive `acvm dap` over its real stdio framing and assert what an editor sees.

The debug adapter is part of the compiler now, so this is the same set of
observations the editor's own tests make, without an editor: the handshake and
capability table, breakpoints verified against the compiler's line table, the
entry stop, the lazy backtrace, scopes and the note explaining why there are no
variable values, continuing to a breakpoint, stepping, a program that does not
compile, a program that runs to completion and the lifecycle of `terminated`.

Usage:

    python tests/check_dap.py [path/to/acvm]

Exits non-zero and prints each failed check.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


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


class Client:
    """One `acvm dap` process spoken to in Content-Length frames."""

    def __init__(self, acvm):
        self.proc = subprocess.Popen(
            [acvm, "dap"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.seq = 1
        self.messages = []
        # A session that stopped answering must fail the test, not hang ctest.
        self.watchdog = threading.Timer(60.0, self.proc.kill)
        self.watchdog.daemon = True
        self.watchdog.start()

    def send_frame(self, message):
        body = json.dumps(message).encode("utf-8")
        self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.proc.stdin.flush()

    def send_raw_frame(self, body_bytes):
        self.proc.stdin.write(
            b"Content-Length: %d\r\n\r\n" % len(body_bytes) + body_bytes
        )
        self.proc.stdin.flush()

    def send(self, command, arguments=None):
        message = {"seq": self.seq, "type": "request", "command": command}
        self.seq += 1
        if arguments is not None:
            message["arguments"] = arguments
        self.send_frame(message)

    def read_message(self):
        headers = {}
        while True:
            line = self.proc.stdout.readline()
            if not line:
                return None
            line = line.decode("ascii", "replace").strip()
            if not line:
                break
            name, _, value = line.partition(":")
            headers[name.strip().lower()] = value.strip()
        if "content-length" not in headers:
            raise AssertionError("frame without Content-Length: %r" % headers)
        length = int(headers["content-length"])
        body = self.proc.stdout.read(length)
        if not body or len(body) != length:
            return None
        message = json.loads(body.decode("utf-8"))
        self.messages.append(message)
        return message

    def wait_for(self, predicate, what, start=0):
        for index in range(start, len(self.messages)):
            if predicate(self.messages[index]):
                return self.messages[index]
        while True:
            message = self.read_message()
            if message is None:
                raise AssertionError("adapter closed while waiting for " + what)
            if predicate(message):
                return message

    def request(self, command, arguments=None):
        start = len(self.messages)
        self.send(command, arguments)
        return self.wait_for(
            lambda m: m.get("type") == "response" and m.get("command") == command,
            command,
            start,
        )

    def ok_request(self, command, arguments=None):
        response = self.request(command, arguments)
        if not response.get("success"):
            raise AssertionError("%s failed: %s" % (command, response.get("message")))
        return response.get("body")

    def event(self, name, start=0):
        return self.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == name, name, start
        )

    def output_text(self):
        return "".join(
            m.get("body", {}).get("output", "")
            for m in self.messages
            if m.get("type") == "event" and m.get("event") == "output"
        )

    def events(self, name):
        return [m for m in self.messages if m.get("type") == "event" and m.get("event") == name]

    def close(self):
        self.watchdog.cancel()
        if self.proc.poll() is None:
            self.proc.kill()
        try:
            self.proc.wait(timeout=10)
        except Exception:  # noqa: BLE001 - a stuck child is already a failed check
            pass


def check_handshake_and_debugging(checks, acvm):
    program = os.path.join(ROOT, "examples", "quicksort.ax")
    client = Client(acvm)
    try:
        # A malformed frame is skipped, not fatal: the adapter keeps reading.
        client.send_raw_frame(b"{not json")
        init = client.ok_request(
            "initialize",
            {"clientID": "check_dap", "adapterID": "axiom", "linesStartAt1": True,
             "columnsStartAt1": True},
        )
        checks.equal(init.get("supportsConfigurationDoneRequest"), True,
                     "configurationDone is advertised")
        checks.equal(init.get("supportsTerminateRequest"), True, "terminate is advertised")
        checks.equal(init.get("supportsFunctionBreakpoints"), False, "function breakpoints off")
        checks.equal(init.get("supportsConditionalBreakpoints"), False, "conditional breakpoints off")
        checks.equal(init.get("supportsEvaluateForHovers"), True, "evaluate for hovers on")
        checks.equal(init.get("supportsStepBack"), False, "step back off")
        checks.equal(init.get("exceptionBreakpointFilters"), [], "no exception filters")
        checks.equal(init.get("completionTriggerCharacters"), [], "no completion triggers")

        launch = client.request(
            "launch", {"program": program, "stopOnEntry": True, "optimization": "-O0"}
        )
        checks.equal(launch.get("success"), True, "launch succeeds")
        checks.check("body" not in launch, "launch response carries no body")
        client.event("initialized")

        body = client.ok_request(
            "setBreakpoints",
            {"source": {"path": program}, "breakpoints": [{"line": 167}, {"line": 166}]},
        )
        breakpoints = body.get("breakpoints", [])
        checks.equal(len(breakpoints), 2, "setBreakpoints returns both")
        checks.equal(breakpoints[0].get("verified"), True, "line 167 owns instructions")
        checks.equal(breakpoints[0].get("line"), 167, "verified breakpoint line")
        checks.check("message" not in breakpoints[0], "verified breakpoint has no message")
        checks.equal(breakpoints[1].get("verified"), False, "line 166 has no instructions")
        checks.equal(breakpoints[1].get("line"), 166, "unverified breakpoint keeps its line")
        checks.check("no bytecode" in breakpoints[1].get("message", ""),
                     "unverified breakpoint explains why", breakpoints[1])
        checks.check("-O0" in breakpoints[1].get("message", ""),
                     "unverified breakpoint names the level", breakpoints[1])

        client.ok_request("configurationDone", {})
        stopped = client.event("stopped")
        checks.equal(stopped["body"]["reason"], "entry", "first stop is the entry point")
        checks.check("quicksort.ax" in stopped["body"]["description"],
                     "entry stop names the file", stopped["body"])
        checks.equal(stopped["body"]["threadId"], 1, "stopped thread id")
        checks.equal(stopped["body"]["allThreadsStopped"], True, "all threads stopped")

        threads = client.ok_request("threads", {})
        checks.equal(threads.get("threads"), [{"id": 1, "name": "program"}], "threads")

        body = client.ok_request("stackTrace", {"threadId": 1})
        frames = body.get("stackFrames", [])
        checks.check(len(frames) >= 1, "at least one stack frame")
        checks.equal(body.get("totalFrames"), len(frames), "totalFrames matches the slice")
        top = frames[0]
        checks.equal(top["source"]["path"], program, "frame source path is the program")
        checks.check(top["line"] > 0, "frame has a line", top)
        checks.equal(top["column"], 1, "frame column is 1")
        checks.check(top["name"].startswith("main"), "top frame names main", top["name"])
        checks.check("+" in top.get("instructionPointerReference", ""),
                     "frame carries an instruction pointer reference", top)

        body = client.ok_request("scopes", {"frameId": top["id"]})
        scopes = body.get("scopes", [])
        checks.equal(len(scopes), 1, "one scope")
        scope = scopes[0]
        checks.equal(scope["name"], "Locals", "scope name")
        checks.equal(scope["variablesReference"], max(1, top["id"]),
                     "scope reference is the frame id")

        body = client.ok_request(
            "variables", {"variablesReference": scope["variablesReference"]}
        )
        variables = {v["name"]: v for v in body.get("variables", [])}
        checks.check("count" in variables, "named local is listed", sorted(variables))
        checks.check(re.match(r"^-?\d+$", variables.get("count", {}).get("value", "")),
                     "integer local has a numeric value", variables.get("count"))
        checks.check("data" in variables, "aggregate local is listed", sorted(variables))
        checks.check("bytes" in variables.get("data", {}).get("value", ""),
                     "aggregate local shows its size", variables.get("data"))
        checks.equal(variables["count"]["variablesReference"], 0,
                     "scalar local is not expandable")

        evaluated = client.ok_request("evaluate", {"expression": "count", "frameId": top["id"]})
        checks.equal(evaluated.get("result"), variables["count"]["value"],
                     "evaluate returns the local's value")
        failed = client.request("evaluate", {"expression": "no_such_name", "frameId": top["id"]})
        checks.equal(failed.get("success"), False, "unknown evaluate is refused")
        checks.check("unknown variable" in failed.get("message", ""),
                     "unknown evaluate explains why", failed.get("message"))

        body = client.ok_request("setExceptionBreakpoints", {"filters": []})
        checks.equal(body.get("breakpoints"), [], "setExceptionBreakpoints is acknowledged")

        paused = client.request("pause", {"threadId": 1})
        checks.equal(paused.get("success"), True, "pause while stopped is a successful no-op")

        unknown = client.request("source", {"source": {"path": program}})
        checks.equal(unknown.get("success"), True, "an unsupported request is answered politely")
        checks.equal(unknown.get("body"), {}, "unsupported request body is empty")

        start = len(client.messages)
        client.ok_request("continue", {"threadId": 1})
        stopped = client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "stopped",
            "the breakpoint stop",
            start,
        )
        checks.equal(stopped["body"]["reason"], "breakpoint", "continue stops at a breakpoint")
        checks.check(":167" in stopped["body"]["description"],
                     "stop names line 167", stopped["body"])
        checks.check(any(m.get("event") == "continued" for m in client.messages[start:]),
                     "continued event was sent")

        client.ok_request("disconnect", {})
        client.event("terminated", start)
        checks.equal(len(client.events("terminated")), 1, "exactly one terminated event")
        checks.equal(client.proc.wait(timeout=10), 0, "adapter exits 0 after disconnect")
    finally:
        client.close()


def check_compile_failure(checks, acvm, workdir):
    bad = os.path.join(workdir, "bad.ax")
    with open(bad, "w", encoding="utf-8") as handle:
        handle.write("function main():void {\n    int x = ;\n}\n")
    client = Client(acvm)
    try:
        client.ok_request("initialize", {"clientID": "check_dap", "adapterID": "axiom"})
        client.request("launch", {"program": bad, "stopOnEntry": True})
        client.event("initialized")
        body = client.ok_request(
            "setBreakpoints",
            {"source": {"path": bad}, "breakpoints": [{"line": 2}]},
        )
        checks.equal(body["breakpoints"][0]["verified"], True,
                     "no line table means breakpoints are not greyed out")
        client.ok_request("configurationDone", {})
        client.event("terminated")
        output = client.output_text()
        checks.check("error:" in output, "compiler diagnostics reach the console", output[:300])
        checks.check(not client.events("stopped"),
                     "a program that does not compile produces no stop")
        exited = client.events("exited")
        checks.check(exited and exited[0]["body"].get("exitCode") != 0,
                     "exit event reports the failed run", exited)
        checks.equal(len(client.events("terminated")), 1,
                     "a failed launch sends one terminated event")
    finally:
        client.close()


def check_run_to_completion(checks, acvm):
    program = os.path.join(ROOT, "examples", "hello.ax")
    client = Client(acvm)
    try:
        client.ok_request("initialize", {"clientID": "check_dap", "adapterID": "axiom"})
        client.request("launch", {"program": program, "optimization": "-O0"})
        client.ok_request("configurationDone", {})
        client.event("terminated")
        output = client.output_text()
        checks.check("Hello, World!" in output, "program output reaches the console", output)
        checks.check(not client.events("stopped"), "no stop without stopOnEntry")
        checks.check(not re.search(r"\[\d+\] (stop at|breakpoint)\b", output),
                     "debugger stop reports do not leak into output", output[:200])
        checks.check("CONST_STR" not in output,
                     "instruction lines do not leak into output", output[:200])
        exited = client.events("exited")
        checks.check(exited and exited[0]["body"].get("exitCode") == 0,
                     "program reports exit code 0", exited)
        checks.equal(len(client.events("terminated")), 1, "one terminated event")
    finally:
        client.close()


def check_stop_on_entry_and_step(checks, acvm):
    program = os.path.join(ROOT, "examples", "hello.ax")
    client = Client(acvm)
    try:
        client.ok_request("initialize", {"clientID": "check_dap", "adapterID": "axiom"})
        client.request(
            "launch", {"program": program, "stopOnEntry": True, "optimization": "-O0"}
        )
        client.ok_request("configurationDone", {})
        stopped = client.event("stopped")
        checks.equal(stopped["body"]["reason"], "entry", "stopOnEntry parks at the entry point")

        start = len(client.messages)
        client.ok_request("next", {"threadId": 1})
        stopped = client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "stopped",
            "the stepped stop",
            start,
        )
        checks.equal(stopped["body"]["reason"], "step", "next reports a step stop")
        checks.check("hello.ax" in stopped["body"]["description"],
                     "the step stop names the file", stopped["body"])
        checks.check(any(m.get("event") == "continued" for m in client.messages[start:]),
                     "continued event was sent for the step")

        body = client.ok_request("stackTrace", {"threadId": 1})
        checks.check(len(body.get("stackFrames", [])) >= 1, "stack trace answers after stepping")

        client.ok_request("disconnect", {})
        client.event("terminated", start)
    finally:
        client.close()


STEP_PROGRAM = """function add(int a, int b):int {
    return a + b;
}

function main():void {
    int total = add(1, 2);
    print(total);
    print("\\n");
    eof: pass;
}
"""


def write_step_program(workdir):
    path = os.path.join(workdir, "steps.ax")
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(STEP_PROGRAM)
    return path


def launch_to_breakpoint(client, program, lines):
    client.ok_request("initialize", {"clientID": "check_dap", "adapterID": "axiom"})
    client.request("launch", {"program": program, "optimization": "-O0", "cwd": os.path.dirname(program)})
    client.event("initialized")
    client.ok_request(
        "setBreakpoints",
        {"source": {"path": program}, "breakpoints": [{"line": line} for line in lines]},
    )
    client.ok_request("configurationDone", {})


def top_frame(client):
    body = client.ok_request("stackTrace", {"threadId": 1})
    frames = body.get("stackFrames", [])
    return frames[0] if frames else {}


def frame_variables(client, frame_id):
    body = client.ok_request("scopes", {"frameId": frame_id})
    reference = body["scopes"][0]["variablesReference"]
    listing = client.ok_request("variables", {"variablesReference": reference})
    return {v["name"]: v["value"] for v in listing.get("variables", [])}


def check_line_stepping_and_variables(checks, acvm, workdir):
    program = write_step_program(workdir)
    client = Client(acvm)
    try:
        launch_to_breakpoint(client, program, [6])
        stopped = client.event("stopped")
        checks.equal(stopped["body"]["reason"], "breakpoint", "line breakpoint stops the run")
        top = top_frame(client)
        checks.equal(top.get("line"), 6, "breakpoint stop is on line 6")
        variables = frame_variables(client, top["id"])
        checks.equal(variables.get("total"), "0", "total is 0 before the call returns")

        # Step in enters add and stops on its first source line.
        start = len(client.messages)
        client.ok_request("stepIn", {"threadId": 1})
        stopped = client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "stopped",
            "the step-in stop", start,
        )
        checks.equal(stopped["body"]["reason"], "step", "stepIn reports a step stop")
        top = top_frame(client)
        checks.equal(top.get("line"), 2, "stepIn enters add at line 2")
        variables = frame_variables(client, top["id"])
        checks.equal(variables.get("a"), "1", "parameter a is readable in add")
        checks.equal(variables.get("b"), "2", "parameter b is readable in add")

        # Step out returns to main, still on line 6.
        start = len(client.messages)
        client.ok_request("stepOut", {"threadId": 1})
        client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "stopped",
            "the step-out stop", start,
        )
        top = top_frame(client)
        checks.equal(top.get("line"), 6, "stepOut returns to the caller's line")

        # Step over finishes the statement and lands on the next source line.
        start = len(client.messages)
        client.ok_request("next", {"threadId": 1})
        stopped = client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "stopped",
            "the step-over stop", start,
        )
        checks.equal(stopped["body"]["reason"], "step", "next reports a step stop")
        top = top_frame(client)
        checks.equal(top.get("line"), 7, "next lands on the next source line")
        variables = frame_variables(client, top["id"])
        checks.equal(variables.get("total"), "3", "total is 3 after the call")

        # Continue with no breakpoint ahead runs to completion.
        start = len(client.messages)
        client.ok_request("continue", {"threadId": 1})
        client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "terminated",
            "terminated after continue", start,
        )
        checks.check(any(m.get("event") == "exited" and m.get("body", {}).get("exitCode") == 0
                         for m in client.messages[start:]),
                     "continued run exits 0")
        output = "".join(m.get("body", {}).get("output", "")
                         for m in client.messages[start:]
                         if m.get("type") == "event" and m.get("event") == "output")
        checks.check("3" in output, "program output reaches the console", output[:200])
    finally:
        client.close()


def check_continue_does_not_rehit(checks, acvm, workdir):
    """Continuing from a line breakpoint must not fire on the rest of that
    line -- e.g. when a call on the line returns to the same source line."""
    program = write_step_program(workdir)
    client = Client(acvm)
    try:
        launch_to_breakpoint(client, program, [6])
        client.event("stopped")
        start = len(client.messages)
        client.ok_request("continue", {"threadId": 1})
        client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "terminated",
            "terminated after continue", start,
        )
        stops = [m for m in client.messages[start:]
                 if m.get("type") == "event" and m.get("event") == "stopped"]
        checks.equal(len(stops), 0, "continue does not stop on the same line again")
        exited = [m for m in client.messages[start:] if m.get("event") == "exited"]
        checks.check(exited and exited[0]["body"].get("exitCode") == 0,
                     "the program runs to exit code 0", exited)
    finally:
        client.close()


def check_pause(checks, acvm, workdir):
    program = os.path.join(workdir, "longloop.ax")
    with open(program, "w", encoding="utf-8") as handle:
        handle.write(
            "function main():void {\n"
            "    int s = 0;\n"
            "    for (int i = 0; i < 400000000; i += 1) {\n"
            "        s = s ^ i;\n"
            "    }\n"
            "    print(s);\n"
            "}\n"
        )
    client = Client(acvm)
    try:
        client.ok_request("initialize", {"clientID": "check_dap", "adapterID": "axiom"})
        client.request("launch", {"program": program, "optimization": "-O0", "cwd": workdir})
        client.ok_request("configurationDone", {})
        time.sleep(0.08)
        start = len(client.messages)
        paused = client.request("pause", {"threadId": 1})
        checks.equal(paused.get("success"), True, "pause request is acknowledged while running")
        stopped = client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "stopped",
            "the pause stop", start,
        )
        checks.equal(stopped["body"]["reason"], "pause", "paused stop names the reason")
        top = top_frame(client)
        checks.check("longloop.ax" in top.get("source", {}).get("path", ""),
                     "paused frame is in the running program", top.get("source"))
        variables = frame_variables(client, top["id"])
        checks.check(re.match(r"^-?\d+$", variables.get("i", "")),
                     "loop counter is readable while paused", variables)
        checks.check(re.match(r"^-?\d+$", variables.get("s", "")),
                     "accumulator is readable while paused", variables)
    finally:
        client.close()


def check_attach(checks, acvm, workdir):
    program = write_step_program(workdir)
    pipe = "acvm_dap_attach_%d" % os.getpid()
    child = subprocess.Popen(
        [acvm, "run", program, "--adb-listen", pipe],
        cwd=workdir, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    client = None
    try:
        line = child.stderr.readline().decode("utf-8", "replace")
        checks.check("waiting for a debugger" in line, "waiting program announces its pipe", line)
        client = Client(acvm)
        client.ok_request("initialize", {"clientID": "check_dap", "adapterID": "axiom"})
        attach = client.request(
            "attach",
            {"program": program, "pipe": pipe, "optimization": "-O0", "cwd": workdir},
        )
        checks.equal(attach.get("success"), True, "attach succeeds")
        client.event("initialized")
        client.ok_request(
            "setBreakpoints",
            {"source": {"path": program}, "breakpoints": [{"line": 6}]},
        )
        client.ok_request("configurationDone", {})
        stopped = client.event("stopped")
        checks.equal(stopped["body"]["reason"], "breakpoint",
                     "attached session stops at the breakpoint")
        top = top_frame(client)
        checks.equal(top.get("line"), 6, "attached stop is on line 6")
        variables = frame_variables(client, top["id"])
        checks.equal(variables.get("total"), "0", "attached frame exposes locals")
        start = len(client.messages)
        client.ok_request("continue", {"threadId": 1})
        client.wait_for(
            lambda m: m.get("type") == "event" and m.get("event") == "terminated",
            "terminated after attach continue", start,
        )
        output, _ = child.communicate(timeout=10)
        checks.check(b"3" in output, "the attached program prints its result", output[:100])
        checks.equal(child.returncode, 0, "the attached program exits 0")
    finally:
        if client is not None:
            client.close()
        if child.poll() is None:
            child.kill()


def main():
    if len(sys.argv) > 1:
        acvm = sys.argv[1]
    else:
        candidate = os.path.join(ROOT, "build", "bin", "acvm.exe" if os.name == "nt" else "acvm")
        acvm = candidate if os.path.exists(candidate) else "acvm"
    acvm = os.path.abspath(acvm)

    checks = Checks()
    workdir = tempfile.mkdtemp(prefix="acvm_dap_")
    try:
        check_handshake_and_debugging(checks, acvm)
        check_compile_failure(checks, acvm, workdir)
        check_run_to_completion(checks, acvm)
        check_stop_on_entry_and_step(checks, acvm)
        check_line_stepping_and_variables(checks, acvm, workdir)
        check_continue_does_not_rehit(checks, acvm, workdir)
        check_pause(checks, acvm, workdir)
        check_attach(checks, acvm, workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    if checks.failures:
        print("\ncheck_dap.py: %d of %d checks failed" % (
            len(checks.failures), checks.passed + len(checks.failures)))
        return 1
    print("check_dap.py: %d checks passed" % checks.passed)
    return 0


if __name__ == "__main__":
    sys.exit(main())
