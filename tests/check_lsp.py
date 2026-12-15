#!/usr/bin/env python3
"""Drive `acvm lsp` over its real stdio framing and assert what an editor would see.

The language server is part of the compiler, so every answer it gives is the front
end's answer to the same question `acvm check` asks. That is what these checks pin
down: the capabilities announced in `initialize`, diagnostics that land on the exact
bytes the compiler complained about, symbols that reflect the checked tree, a
definition that lands on the declaration Sema resolved a name to, a hover that names
the type, and completion that offers the locals in scope.

The client is deliberately raw -- Content-Length frames, JSON-RPC 2.0, UTF-16
positions -- because the framing, the encoding conversion and the lifecycle are as
much of the contract as the answers are. Requests are sent with `ensure_ascii=True`
so non-ASCII text arrives as `\\uXXXX` escapes (including surrogate pairs), which is
what editors send and what the server's decoder has to reassemble.

Usage:

    python tests/check_lsp.py [path/to/acvm]

Exits non-zero and prints each failed check. The `acvm` argument defaults to
`build/bin/acvm.exe` (or `build/bin/acvm` on other hosts) under the repository root.
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# The fixture is a program that exercises every declaration kind the outline and
# hover know about: a struct with a method, a variant (with and without payload), a
# union, an enum, a global, a free function with parameters, a match with bindings,
# and a main that uses all of them.
FIXTURE = """\
struct Point {
    int x;
    int y;

    function sum(self):int {
        return self.x + self.y;
    }
};

variant Shape {
    At(Point),
    Circle(int),
    Nothing,
};

union Number {
    int i;
    float f;
};

enum Color { RED, GREEN };

global int counter = 7;

function add(int a, int b):int {
    return a + b;
}

function describe(Shape s):int {
    match (s) {
        case At(p): return p.sum();
        case Circle(r): return r;
        case Nothing: return 0;
    }
    eof: pass;
}

function main():void {
    Point p = {1, 2};
    int n = p.sum();
    Shape s = Shape.Circle(3);
    int d = describe(s);
    Number num;
    num.i = 5;
    Color c = GREEN;
    int total = add(n, d) + num.i;
    if (c == GREEN) { print(total); print("\\n"); }
    eof: pass;
}
"""

IMPORTED = """\
function twice(int x):int {
    return x * 2;
}
"""

IMPORTING = """\
import "helper.ax";

function main():void {
    int value = twice(21);
    print(value); print("\\n");
    eof: pass;
}
"""


class Session:
    """One `acvm lsp` process spoken to in Content-Length JSON-RPC frames."""

    def __init__(self, acvm):
        self.proc = subprocess.Popen(
            [acvm, "lsp"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.next_id = 1
        self.notifications = []
        # A server that stopped answering must fail the test, not hang ctest.
        self.watchdog = threading.Timer(60.0, self.proc.kill)
        self.watchdog.daemon = True
        self.watchdog.start()

    def close_pipes(self):
        self.watchdog.cancel()

    def send(self, message):
        body = json.dumps(message).encode("utf-8")
        self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.proc.stdin.flush()

    def send_raw(self, body_bytes):
        self.proc.stdin.write(
            b"Content-Length: %d\r\n\r\n" % len(body_bytes) + body_bytes
        )
        self.proc.stdin.flush()

    def notify(self, method, params=None):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        self.send(message)

    def request(self, method, params=None):
        ident = self.next_id
        self.next_id += 1
        message = {"jsonrpc": "2.0", "id": ident, "method": method}
        if params is not None:
            message["params"] = params
        self.send(message)
        return self.reply_to(ident, method)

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
        if len(body) != length:
            return None
        return json.loads(body.decode("utf-8"))

    def reply_to(self, ident, method):
        while True:
            message = self.read_message()
            if message is None:
                raise AssertionError("server closed while waiting for %s" % method)
            if "method" not in message and message.get("id") == ident:
                return message
            self.notifications.append(message)

    def wait_for(self, predicate, what):
        for index, message in enumerate(self.notifications):
            if predicate(message):
                return self.notifications.pop(index)
        while True:
            message = self.read_message()
            if message is None:
                raise AssertionError("server closed while waiting for " + what)
            if "method" in message and predicate(message):
                return message
            self.notifications.append(message)

    def diagnostics_for(self, uri):
        return self.wait_for(
            lambda m: m.get("method") == "textDocument/publishDiagnostics"
            and m.get("params", {}).get("uri") == uri,
            "publishDiagnostics for " + uri,
        )["params"]

    def open(self, path, text, version=1):
        uri = path_to_uri(path)
        self.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": uri,
                    "languageId": "axiom",
                    "version": version,
                    "text": text,
                }
            },
        )
        return uri, self.diagnostics_for(uri)

    def change(self, uri, text, version):
        self.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": uri, "version": version},
                "contentChanges": [{"text": text}],
            },
        )
        return self.diagnostics_for(uri)

    def shutdown_and_exit(self):
        reply = self.request("shutdown")
        self.notify("exit")
        code = self.proc.wait(timeout=10)
        self.close_pipes()
        stderr = self.proc.stderr.read().decode("utf-8", "replace")
        return reply, code, stderr


def path_to_uri(path):
    return "file:///" + os.path.abspath(path).replace("\\", "/")


def utf16_length(text):
    return len(text.encode("utf-16-le")) // 2


def position(text, line_substring, token, occurrence=1, delta=0):
    """UTF-16 LSP position of `token` on the line containing `line_substring`.

    `occurrence` selects among lines containing the substring (1-based);
    `delta` offsets the character column within that line's text.
    """
    lines = text.split("\n")
    matches = [i for i, line in enumerate(lines) if line_substring in line]
    if len(matches) < occurrence:
        raise AssertionError("no line containing %r" % line_substring)
    line_index = matches[occurrence - 1]
    content = lines[line_index]
    if token not in content:
        raise AssertionError("%r not in %r" % (token, content))
    index = content.index(token) + delta
    return {"line": line_index, "character": utf16_length(content[:index])}


def loc_span(text, line_substring, token, length, occurrence=1, token_delta=0):
    """A one-line LSP range for `token` on the matching line."""
    start = position(text, line_substring, token, occurrence, token_delta)
    return {
        "start": start,
        "end": {"line": start["line"], "character": start["character"] + length},
    }


def hover_markdown(reply):
    result = reply.get("result")
    if result is None:
        return None
    contents = result["contents"]
    if isinstance(contents, dict):
        return contents.get("value")
    return contents


def definition_of(session, uri, pos):
    return session.request(
        "textDocument/definition", {"textDocument": {"uri": uri}, "position": pos}
    ).get("result")


def hover_at(session, uri, pos):
    return session.request(
        "textDocument/hover", {"textDocument": {"uri": uri}, "position": pos}
    )


def completion_at(session, uri, pos):
    result = session.request(
        "textDocument/completion", {"textDocument": {"uri": uri}, "position": pos}
    )["result"]
    if isinstance(result, dict):
        result = result["items"]
    return {item["label"]: item for item in result}, [i["label"] for i in result]


def initialize(session):
    reply = session.request(
        "initialize",
        {"processId": None, "rootUri": None, "capabilities": {}},
    )
    session.notify("initialized", {})
    return reply["result"]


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


def check_cli(checks, acvm, version):
    help_reply = subprocess.run(
        [acvm, "help"], stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    text = help_reply.stdout.decode("utf-8", "replace")
    for word in ("lsp", "deps", "verify"):
        checks.check(
            ("  " + word) in text or (" " + word + " ") in text,
            "acvm help lists " + word,
            text[:400],
        )

    rejected = subprocess.run(
        [acvm, "lsp", "extra"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    checks.check(rejected.returncode != 0, "'lsp' rejects arguments")
    checks.check(
        b"'lsp' takes no arguments" in rejected.stderr,
        "'lsp' argument error names the command",
        rejected.stderr[:200],
    )

    eof = subprocess.run(
        [acvm, "lsp"], input=b"", stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    checks.equal(eof.returncode, 1, "closing the pipe without shutdown exits 1")

    cli_version = subprocess.run(
        [acvm, "version"], stdout=subprocess.PIPE, stderr=subprocess.PIPE
    ).stdout.decode("utf-8", "replace").strip()
    checks.equal(cli_version, "acvm " + version, "acvm version matches serverInfo")


def check_capabilities_and_symbols(checks, acvm, workdir):
    session = Session(acvm)
    result = initialize(session)
    capabilities = result["capabilities"]
    checks.equal(capabilities.get("positionEncoding"), "utf-16", "announces utf-16")
    sync = capabilities.get("textDocumentSync", {})
    checks.equal(sync.get("openClose"), True, "sync open/close")
    checks.equal(sync.get("change"), 1, "sync is full-text (kind 1)")
    for provider in ("documentSymbolProvider", "definitionProvider", "hoverProvider"):
        checks.equal(capabilities.get(provider), True, "announces " + provider)
    checks.check("completionProvider" in capabilities, "announces completionProvider")
    checks.equal(result["serverInfo"]["name"], "acvm", "serverInfo.name")
    server_version = result["serverInfo"]["version"]
    checks.equal(server_version, "0.2.0", "serverInfo.version is the tool version")

    path = os.path.join(workdir, "main.ax")
    write_text(path, FIXTURE)
    uri, params = session.open(path, FIXTURE)
    checks.equal(params.get("diagnostics"), [], "clean program publishes no diagnostics")
    checks.equal(params.get("version"), 1, "diagnostics carry the document version")

    reply = session.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
    symbols = reply["result"]
    by_name = {}
    for symbol in symbols:
        by_name[symbol["name"]] = symbol
        for child in symbol.get("children", []):
            by_name[child["name"]] = child

    checks.equal(
        [s["name"] for s in symbols],
        ["Point", "Shape", "Number", "Color", "counter", "add", "describe", "main"],
        "outline lists the root file's declarations in order",
    )
    point = by_name.get("Point", {})
    checks.equal(point.get("kind"), 23, "struct symbol kind")
    checks.equal(point.get("detail"), "struct", "struct detail")
    children = {c["name"]: c for c in point.get("children", [])}
    checks.equal(sorted(children), ["sum", "x", "y"], "struct children")
    checks.equal(children["x"]["kind"], 8, "field kind")
    checks.equal(children["x"].get("detail"), "int32", "field type detail")
    checks.equal(children["sum"]["kind"], 6, "method kind")
    checks.equal(
        children["sum"].get("detail"),
        "function Point.sum(self): int32",
        "method signature in the outline",
    )
    checks.equal(by_name["Shape"].get("kind"), 10, "variant symbol kind")
    checks.equal(by_name["Shape"].get("detail"), "variant", "variant detail")
    cases = {c["name"]: c for c in by_name["Shape"]["children"]}
    checks.equal(sorted(cases), ["At", "Circle", "Nothing"], "variant cases")
    checks.equal(cases["At"]["kind"], 22, "variant case kind")
    checks.equal(cases["At"].get("detail"), "Point", "variant case payload detail")
    checks.check("detail" not in cases["Nothing"], "bare case has no payload detail")
    checks.equal(by_name["Number"].get("detail"), "union", "union detail")
    checks.equal(
        {c["name"]: c.get("detail") for c in by_name["Number"]["children"]},
        {"i": "int32", "f": "float32"},
        "union fields",
    )
    checks.equal(
        [(c["name"], c["kind"], c.get("detail")) for c in by_name["Color"]["children"]],
        [("RED", 22, "= 0"), ("GREEN", 22, "= 1")],
        "enum members with values",
    )
    checks.equal(by_name["counter"]["kind"], 13, "global variable kind")
    checks.equal(by_name["add"].get("detail"), "function add(int32 a, int32 b): int32",
                 "function detail")
    checks.equal(by_name["main"]["kind"], 12, "function kind")
    checks.check(
        by_name["main"]["range"]["end"]["line"] > by_name["main"]["range"]["start"]["line"],
        "function range covers its body",
    )
    contained = True
    for symbol in symbols:
        stack = [symbol]
        while stack:
            item = stack.pop()
            sel, full = item["selectionRange"], item["range"]
            starts_before = (sel["start"]["line"], sel["start"]["character"]) >= (
                full["start"]["line"], full["start"]["character"])
            ends_after = (sel["end"]["line"], sel["end"]["character"]) <= (
                full["end"]["line"], full["end"]["character"])
            contained = contained and starts_before and ends_after
            stack.extend(item.get("children", []))
    checks.check(contained, "every selectionRange lies inside its range")

    # --- definition: each name resolves to the declaration Sema bound it to ---
    def expect_definition(label, pos, expected_uri, expected_range):
        location = definition_of(session, uri, pos)
        if not checks.check(isinstance(location, dict), "definition " + label,
                            location):
            return
        checks.equal(location.get("uri"), expected_uri, "definition " + label + " uri")
        checks.equal(location.get("range"), expected_range, "definition " + label + " range")

    expect_definition(
        "function call",
        position(FIXTURE, "int total = add(n, d)", "add("),
        uri,
        loc_span(FIXTURE, "function add(int a", "add", 3),
    )
    expect_definition(
        "local variable use",
        position(FIXTURE, "print(total)", "total"),
        uri,
        loc_span(FIXTURE, "int total = add", "total", 5),
    )
    param_start = position(FIXTURE, "function add(int a", "a,")
    expect_definition(
        "parameter use",
        position(FIXTURE, "return a + b", "a +"),
        uri,
        {"start": param_start, "end": {"line": param_start["line"],
                                       "character": param_start["character"] + 1}},
    )
    expect_definition(
        "enum constant",
        position(FIXTURE, "Color c = GREEN;", "GREEN"),
        uri,
        loc_span(FIXTURE, "enum Color", "GREEN", 5),
    )
    expect_definition(
        "type name",
        position(FIXTURE, "Color c = GREEN;", "Color"),
        uri,
        loc_span(FIXTURE, "enum Color", "Color", 5),
    )
    expect_definition(
        "method call",
        position(FIXTURE, "int n = p.sum()", "sum"),
        uri,
        loc_span(FIXTURE, "function sum(self)", "sum", 3),
    )
    expect_definition(
        "variant constructor case",
        position(FIXTURE, "Shape s = Shape.Circle(3)", "Circle"),
        uri,
        loc_span(FIXTURE, "    Circle(int),", "Circle", 6),
    )
    expect_definition(
        "variant constructor type",
        position(FIXTURE, "Shape s = Shape.Circle(3)", "Shape.Circle", delta=1),
        uri,
        loc_span(FIXTURE, "variant Shape", "Shape", 5),
    )
    expect_definition(
        "match case",
        position(FIXTURE, "case At(p)", "At"),
        uri,
        loc_span(FIXTURE, "    At(Point),", "At", 2),
    )
    expect_definition(
        "match binding use",
        position(FIXTURE, "case At(p): return p.sum()", "p.sum"),
        uri,
        {"start": position(FIXTURE, "case At(p)", "p)"),
         "end": {"line": position(FIXTURE, "case At(p)", "p)")["line"],
                 "character": position(FIXTURE, "case At(p)", "p)")["character"] + 1}},
    )
    expect_definition(
        "field through receiver",
        position(FIXTURE, "return self.x + self.y", "self.x", delta=5),
        uri,
        loc_span(FIXTURE, "int x;", "x", 1),
    )
    expect_definition(
        "union field",
        position(FIXTURE, "num.i = 5", "num.i", delta=4),
        uri,
        loc_span(FIXTURE, "int i;", "i;", 1),
    )
    checks.equal(
        definition_of(session, uri, position(FIXTURE, "eof: pass;", "pass")),
        None,
        "definition on a keyword is null",
    )

    # --- hover: type of a name, signature of a call, case of a constructor ---
    def expect_hover(label, pos, expected_text, expected_range=None):
        reply = hover_at(session, uri, pos)
        checks.equal(hover_markdown(reply), "```axiom\n" + expected_text + "\n```",
                     "hover " + label)
        if expected_range is not None and reply.get("result") is not None:
            checks.equal(reply["result"]["range"], expected_range,
                         "hover " + label + " range")

    expect_hover(
        "local use",
        position(FIXTURE, "print(total)", "total"),
        "(local) total: int32",
        loc_span(FIXTURE, "print(total)", "total", 5),
    )
    expect_hover(
        "variable declaration",
        position(FIXTURE, "int total = add", "total"),
        "(variable) total: int32",
        loc_span(FIXTURE, "int total = add", "total", 5),
    )
    expect_hover(
        "function call",
        position(FIXTURE, "int total = add(n, d)", "add("),
        "function add(int32 a, int32 b): int32",
    )
    expect_hover(
        "method call",
        position(FIXTURE, "int n = p.sum()", "sum"),
        "function Point.sum(self): int32",
    )
    expect_hover(
        "method declaration",
        position(FIXTURE, "function sum(self)", "sum"),
        "function Point.sum(self): int32",
    )
    expect_hover(
        "field",
        position(FIXTURE, "return self.x + self.y", "self.x", delta=5),
        "field x: int32",
        {"start": position(FIXTURE, "return self.x + self.y", "self.x"),
         "end": {"line": position(FIXTURE, "return self.x + self.y", "self.x")["line"],
                 "character": position(FIXTURE, "return self.x + self.y", "self.x")["character"] + 6}},
    )
    expect_hover(
        "union field",
        position(FIXTURE, "num.i = 5", "num.i", delta=4),
        "field i: int32",
    )
    expect_hover(
        "variant constructor case",
        position(FIXTURE, "Shape s = Shape.Circle(3)", "Circle"),
        "variant case Shape.Circle(int32)",
        loc_span(FIXTURE, "Shape s = Shape.Circle(3)", "Circle", 6),
    )
    expect_hover(
        "variant constructor type",
        position(FIXTURE, "Shape s = Shape.Circle(3)", "Shape.Circle", delta=1),
        "variant Shape",
        loc_span(FIXTURE, "Shape s = Shape.Circle(3)", "Shape.Circle", 5),
    )
    expect_hover(
        "match case",
        position(FIXTURE, "case At(p)", "At"),
        "variant case Shape.At(Point)",
    )
    expect_hover(
        "match binding",
        position(FIXTURE, "case At(p)", "p)"),
        "(binding) p: Point",
    )
    expect_hover(
        "enum constant",
        position(FIXTURE, "Color c = GREEN;", "GREEN"),
        "enum member Color.GREEN = 1",
    )
    expect_hover(
        "type in parameter",
        position(FIXTURE, "function describe(Shape s)", "Shape"),
        "type Shape",
    )
    expect_hover(
        "receiver",
        position(FIXTURE, "return self.x + self.y", "self",),
        "(const parameter) self: Point",
    )
    blank_line = FIXTURE.split("\n").index("")
    checks.equal(
        hover_at(session, uri, {"line": blank_line, "character": 0}).get("result"),
        None,
        "hover on a blank line is null",
    )

    # --- completion: locals and parameters of the enclosing function, plus globals ---
    in_main, main_labels = completion_at(
        session, uri, position(FIXTURE, "if (c == GREEN)", "if (")
    )
    checks.equal(main_labels, sorted(main_labels), "completion is sorted by label")
    expected_locals = {
        "p": ("Point", 6),
        "n": ("int32", 6),
        "s": ("Shape", 6),
        "d": ("int32", 6),
        "num": ("Number", 6),
        "c": ("Color", 6),
        "total": ("int32", 6),
    }
    for label, (detail, kind) in expected_locals.items():
        item = in_main.get(label)
        if checks.check(item is not None, "completion offers local " + label):
            checks.equal(item.get("detail"), detail, "completion detail for " + label)
            checks.equal(item.get("kind"), kind, "completion kind for " + label)
    checks.check(
        in_main.get("add", {}).get("kind") == 3
        and "function add(int32 a, int32 b): int32" == in_main["add"].get("detail"),
        "completion offers function add with signature",
        in_main.get("add"),
    )
    checks.check(
        in_main.get("GREEN", {}).get("kind") == 20
        and in_main["GREEN"].get("detail") == "Color = 1",
        "completion offers enum member GREEN",
        in_main.get("GREEN"),
    )
    checks.equal(in_main.get("Shape", {}).get("kind"), 22, "completion enum/struct kind")
    checks.equal(in_main.get("Shape", {}).get("detail"), "variant", "completion variant detail")
    checks.check(
        in_main.get("function", {}).get("kind") == 14, "completion offers keyword function"
    )
    checks.check(
        in_main.get("int", {}).get("kind") == 14
        and in_main["int"].get("detail") == "type",
        "completion offers type int",
        in_main.get("int"),
    )
    checks.equal(in_main.get("counter", {}).get("detail"), "int32",
                 "completion offers global counter")
    for absent in ("a", "b", "x", "y", "Circle"):
        checks.check(absent not in in_main, "completion in main omits " + absent)

    in_add, _ = completion_at(
        session, uri, position(FIXTURE, "return a + b;", "return")
    )
    checks.equal(in_add.get("a", {}).get("detail"), "int32", "parameter a is offered")
    checks.equal(in_add.get("b", {}).get("detail"), "int32", "parameter b is offered")
    checks.check("total" not in in_add, "add does not see main's locals")
    checks.check("p" not in in_add, "add does not see main's p")

    # --- didChange re-analyses and moves the diagnostic ---
    broken = FIXTURE.replace("return a + b;", "return a + nope;")
    params = session.change(uri, broken, 2)
    checks.equal(params.get("version"), 2, "edited diagnostics carry version 2")
    diagnostics = params.get("diagnostics", [])
    if checks.equal(len(diagnostics), 1, "one diagnostic after the edit"):
        diagnostic = diagnostics[0]
        checks.equal(diagnostic.get("severity"), 1, "diagnostic severity is Error")
        checks.equal(diagnostic.get("source"), "acvm", "diagnostic source")
        checks.equal(diagnostic.get("message"), "undefined variable 'nope'",
                     "diagnostic message")
        checks.equal(
            diagnostic.get("range"),
            loc_span(broken, "return a + nope;", "nope", 4),
            "diagnostic range covers the undefined name",
        )
    params = session.change(uri, FIXTURE, 3)
    checks.equal(params.get("diagnostics"), [], "fixing the text clears the diagnostic")
    reply = session.request("textDocument/hover", {
        "textDocument": {"uri": uri},
        "position": position(FIXTURE, "print(total)", "total"),
    })
    checks.equal(hover_markdown(reply), "```axiom\n(local) total: int32\n```",
                 "hover works again after recovery")

    reply, code, stderr = session.shutdown_and_exit()
    checks.equal(reply.get("result"), None, "shutdown returns null")
    checks.equal(code, 0, "shutdown then exit exits 0")
    checks.equal(stderr, "", "server writes nothing to stderr")


def write_text(path, text):
    with open(path, "wb") as out:
        out.write(text.encode("utf-8"))


def check_imports(checks, acvm, workdir):
    directory = os.path.join(workdir, "project")
    os.makedirs(directory)
    helper = os.path.join(directory, "helper.ax")
    app = os.path.join(directory, "app.ax")
    write_text(helper, IMPORTED)
    write_text(app, IMPORTING)

    session = Session(acvm)
    initialize(session)
    uri, params = session.open(app, IMPORTING)
    checks.equal(params.get("diagnostics"), [], "importing program is clean")
    helper_uri = path_to_uri(helper)

    result = session.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
    checks.equal(
        [s["name"] for s in result["result"]],
        ["main"],
        "outline only reports declarations from the root file",
    )

    location = definition_of(session, uri, position(IMPORTING, "twice(21)", "twice"))
    checks.check(isinstance(location, dict), "imported function has a definition", location)
    if isinstance(location, dict):
        checks.equal(location.get("uri"), helper_uri, "definition crosses to the imported file")
        checks.equal(location.get("range"), loc_span(IMPORTED, "function twice", "twice", 5),
                     "definition lands on the imported declaration")

    reply = hover_at(session, uri, position(IMPORTING, "twice(21)", "twice"))
    checks.equal(hover_markdown(reply), "```axiom\nfunction twice(int32 x): int32\n```",
                 "hover shows the imported signature")

    # An error in the imported file is published under that file's own URI, without
    # borrowing the root document's version number.
    broken_helper = "function twice(int x):int {\n    return x * nope;\n}\n"
    write_text(helper, broken_helper)
    session.notify("textDocument/didChange", {
        "textDocument": {"uri": uri, "version": 2},
        "contentChanges": [{"text": IMPORTING}],
    })
    root_params = session.diagnostics_for(uri)
    helper_params = session.diagnostics_for(helper_uri)
    checks.equal(root_params.get("diagnostics"), [], "root stays clean while the import breaks")
    checks.check("version" not in helper_params,
                 "imported file diagnostics carry no root version",
                 helper_params.get("version"))
    checks.equal(len(helper_params.get("diagnostics", [])), 1,
                 "imported file gets its own diagnostic")
    if helper_params.get("diagnostics"):
        diag = helper_params["diagnostics"][0]
        checks.equal(diag.get("message"), "undefined variable 'nope'",
                     "imported diagnostic message")
        checks.equal(diag.get("range"), loc_span(broken_helper, "return x * nope;", "nope", 4),
                     "imported diagnostic range")
    write_text(helper, IMPORTED)

    session.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
    closed = session.diagnostics_for(uri)
    checks.equal(closed.get("diagnostics"), [], "didClose clears diagnostics")
    checks.equal(
        hover_at(session, uri, position(IMPORTING, "twice(21)", "twice")).get("result"),
        None,
        "requests for a closed document answer null",
    )

    _, code, stderr = session.shutdown_and_exit()
    checks.equal(code, 0, "import session exits cleanly")
    checks.equal(stderr, "", "import session writes nothing to stderr")


def check_encodings(checks, acvm, workdir):
    session = Session(acvm)
    initialize(session)

    # Non-ASCII before the cursor on the same line: three-byte CJK characters and a
    # four-byte emoji, which is two UTF-16 code units to an editor and four bytes to
    # the compiler.
    path = os.path.join(workdir, "utf16.ax")
    text = (
        'function main():void {\n'
        '    string s = "中文😀"; print(s); int bad = missing;\n'
        '    eof: pass;\n'
        '}\n'
    )
    write_text(path, text)
    uri, params = session.open(path, text)
    line = text.split("\n")[1]
    missing_chars = line.index("missing")
    s_chars = line.index("print(s)") + len("print(")
    missing_col = utf16_length(line[:missing_chars])
    s_col = utf16_length(line[:s_chars])
    checks.check(missing_col > missing_chars, "fixture really has astral characters before the error",
                 (missing_col, missing_chars))
    diagnostics = params.get("diagnostics", [])
    if checks.equal(len(diagnostics), 1, "utf-16 document reports its error"):
        checks.equal(diagnostics[0]["range"], {
            "start": {"line": 1, "character": missing_col},
            "end": {"line": 1, "character": missing_col + len("missing")},
        }, "diagnostic columns are UTF-16 code units")
    reply = hover_at(session, uri, {"line": 1, "character": s_col})
    checks.equal(hover_markdown(reply), "```axiom\n(local) s: string\n```",
                 "hover after an emoji resolves at the UTF-16 column")
    location = definition_of(session, uri, {"line": 1, "character": s_col})
    checks.check(isinstance(location, dict) and location["range"]["start"]["line"] == 1,
                 "definition after an emoji resolves at the UTF-16 column", location)

    # CRLF line endings: offsets count \r\n in bytes but editors count lines without it.
    crlf_path = os.path.join(workdir, "crlf.ax")
    crlf = "function main():void {\r\n    int x = nope;\r\n    eof: pass;\r\n}\r\n"
    write_text(crlf_path, crlf)
    crlf_uri, crlf_params = session.open(crlf_path, crlf)
    crlf_diags = crlf_params.get("diagnostics", [])
    if checks.equal(len(crlf_diags), 1, "crlf document reports its error"):
        checks.equal(crlf_diags[0]["range"], {
            "start": {"line": 1, "character": 12},
            "end": {"line": 1, "character": 16},
        }, "diagnostic range with CRLF line endings")
    reply = hover_at(session, crlf_uri, {"line": 1, "character": 8})
    checks.equal(hover_markdown(reply), "```axiom\n(variable) x: int32\n```",
                 "hover works in a CRLF document")

    _, code, stderr = session.shutdown_and_exit()
    checks.equal(code, 0, "encoding session exits cleanly")
    checks.equal(stderr, "", "encoding session writes nothing to stderr")


def check_framing(checks, acvm):
    """The wire format, byte for byte: headers end `\\r\\n\\r\\n` and nothing doubles it.

    A Windows build that leaves stdout in text mode turns the protocol's `\\r\\n` into
    `\\r\\r\\n`, and a client looking for `\\r\\n\\r\\n` then never finds the end of the
    header block. Session.read_message strips whitespace, so only this raw look catches it.
    """
    proc = subprocess.Popen(
        [acvm, "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                           "params": {}}).encode("utf-8")
        proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        proc.stdin.flush()
        header = proc.stdout.readline()
        blank = proc.stdout.readline()
        checks.check(
            header.endswith(b"\r\n") and not header.endswith(b"\r\r\n"),
            "header line ends with a single CRLF",
            header,
        )
        checks.check(blank == b"\r\n", "blank header terminator is exactly CRLF", blank)
        name, _, value = header.decode("ascii", "replace").strip().partition(":")
        checks.equal(name.strip().lower(), "content-length", "first header names length")
        length = int(value.strip())
        payload = proc.stdout.read(length)
        checks.equal(len(payload), length, "body is exactly Content-Length bytes")
        parsed = json.loads(payload.decode("utf-8"))
        checks.equal(parsed.get("id"), 1, "framed reply carries the request id")
        checks.check(
            b"\r\r\n" not in payload and b"\n" not in payload,
            "no raw newline bytes in the JSON body",
        )
    finally:
        proc.kill()
        proc.wait(timeout=10)
        proc.stdin.close()
        proc.stdout.close()
        proc.stderr.close()


def check_recovery_and_protocol(checks, acvm, workdir):
    session = Session(acvm)
    initialize(session)
    path = os.path.join(workdir, "broken.ax")
    broken = "function main(:void {\n    int x = ;\n}\n"
    write_text(path, broken)
    uri, params = session.open(path, broken)
    diagnostics = params.get("diagnostics", [])
    checks.check(len(diagnostics) >= 2, "a parse error yields parser diagnostics",
                 len(diagnostics))
    checks.check(all(d["severity"] == 1 and d["source"] == "acvm" for d in diagnostics),
                 "parser diagnostics are errors from acvm")
    checks.check(all(d["range"]["start"]["line"] <= d["range"]["end"]["line"]
                     for d in diagnostics),
                 "parser diagnostic ranges are ordered")
    result = session.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
    checks.check(isinstance(result.get("result"), list),
                 "documentSymbol still answers on a parse error")
    reply = hover_at(session, uri, {"line": 0, "character": 9})
    checks.check("result" in reply, "hover still answers on a parse error")
    reply = session.request("textDocument/completion", {
        "textDocument": {"uri": uri}, "position": {"line": 1, "character": 4},
    })
    checks.check(isinstance(reply.get("result"), list),
                 "completion still answers on a parse error")

    good = "function main():void {\n    int x = 1;\n    eof: pass;\n}\n"
    checks.equal(session.change(uri, good, 2).get("diagnostics"), [],
                 "a valid text clears parser diagnostics")

    # Unknown methods get method-not-found; garbage gets parse-error with a null id.
    reply = session.request("textDocument/rename", {})
    checks.equal(reply.get("error", {}).get("code"), -32601, "unknown request -> -32601")
    checks.check("result" not in reply, "unknown request has no result")

    session.send_raw(b"{this is not json")
    garbage = session.read_message()
    checks.check(garbage is not None and garbage.get("id") is None,
                 "parse error carries a null id", garbage)
    checks.equal(garbage.get("error", {}).get("code"), -32700,
                 "malformed JSON -> -32700")

    # An unknown notification is ignored and the conversation continues.
    session.notify("$/progress", {"token": "x"})
    session.request("shutdown")
    session.notify("exit")
    code = session.proc.wait(timeout=10)
    session.close_pipes()
    checks.equal(code, 0, "conversation survives unknown notifications")
    checks.equal(session.proc.stderr.read(), b"", "recovery session writes nothing to stderr")

    # exit without shutdown is the LSP error case.
    abrupt = Session(acvm)
    initialize(abrupt)
    abrupt.notify("exit")
    checks.equal(abrupt.proc.wait(timeout=10), 1, "exit without shutdown exits 1")
    abrupt.close_pipes()

    # shutdown then closing the pipe (no exit) is still a clean shutdown.
    quiet = Session(acvm)
    initialize(quiet)
    quiet.request("shutdown")
    quiet.proc.stdin.close()
    checks.equal(quiet.proc.wait(timeout=10), 0, "shutdown then closed input exits 0")
    quiet.close_pipes()
    checks.equal(quiet.proc.stderr.read(), b"", "quiet session writes nothing to stderr")


def main():
    if len(sys.argv) > 1:
        acvm = sys.argv[1]
    else:
        candidate = os.path.join(ROOT, "build", "bin",
                                 "acvm.exe" if os.name == "nt" else "acvm")
        acvm = candidate if os.path.exists(candidate) else "acvm"
    acvm = os.path.abspath(acvm)

    checks = Checks()
    workdir = tempfile.mkdtemp(prefix="acvm_lsp_")
    try:
        check_cli(checks, acvm, "0.2.0")
        check_framing(checks, acvm)
        check_capabilities_and_symbols(checks, acvm, workdir)
        check_imports(checks, acvm, workdir)
        check_encodings(checks, acvm, workdir)
        check_recovery_and_protocol(checks, acvm, workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    if checks.failures:
        print("\ncheck_lsp.py: %d of %d checks failed" % (
            len(checks.failures), checks.passed + len(checks.failures)))
        return 1
    print("check_lsp.py: %d checks passed" % checks.passed)
    return 0


if __name__ == "__main__":
    sys.exit(main())
