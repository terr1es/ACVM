#!/usr/bin/env node
//  The extension's tests.
//
//  Ground rule: no fixture is typed out by hand when the compiler can produce
//  it. Every parser here (`parseDiagnostics`, `parseIr`, `parseStop`) is fed the
//  real output of a real `acvm`, on a real file, because the failure mode worth
//  catching is not "the parser is wrong about my fixture" but "the compiler
//  changed what it prints". A hand-written fixture would keep passing.
//
//  What is tested and what is not:
//
//    parse.js     fully -- it takes text and returns data
//    adb.js       the session, against a live `acvm run --adb`
//    bytecode.js  the HTML it returns, as text
//    extension.js only the parts visible from outside: its syntax, and whether
//                 the commands it registers agree with the manifest
//
//  Run with `npm test`. Exits non-zero on the first failure's account, after
//  running the rest -- one broken parser should not hide the others.

'use strict';

const { spawn, spawnSync } = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');

const { parseDiagnostics, parseIr, linesWithCode, isFromFile } = require('../src/parse');
const { render, escapeHtml, LEVELS } = require('../src/bytecode');
const { AdbSession, parseStop } = require('../src/adb');

const ROOT = path.resolve(__dirname, '..');
const REPO = path.resolve(ROOT, '..', '..');
const NODE = process.execPath;

//  ── harness -------------------------------------------------------------

const cases = [];

function test(name, fn) {
    cases.push({ name, fn });
}

function skip(name, why) {
    cases.push({ name, skip: why });
}

//  Configuration the extension reads, owned by the tests. The editor fills this
//  from package.json; a stub that answered `undefined` for everything would let
//  a wrong default pass unnoticed.
const settings = {};

function fail(message) {
    throw new Error(message);
}

function ok(condition, message) {
    if (!condition) {
        fail(message);
    }
}

function equal(actual, expected, message) {
    if (actual !== expected) {
        fail(`${message}: expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)}`);
    }
}

function contains(haystack, needle, message) {
    if (!haystack.includes(needle)) {
        fail(`${message}: ${JSON.stringify(needle)} not found`);
    }
}

//  ── running acvm --------------------------------------------------------

function findAcvm() {
    const name = process.platform === 'win32' ? 'acvm.exe' : 'acvm';
    const candidates = [process.env.AXIOM_ACVM, path.join(REPO, 'build', 'bin', name)];
    for (const dir of fs.readdirSync(REPO, { withFileTypes: true })) {
        if (dir.isDirectory() && /^(build|out)/.test(dir.name)) {
            candidates.push(path.join(REPO, dir.name, 'bin', name));
        }
    }
    return candidates.find((candidate) => candidate && fs.existsSync(candidate)) || null;
}

const ACVM = findAcvm();

function acvm(args, cwd) {
    const result = spawnSync(ACVM, args, {
        cwd: cwd || REPO,
        encoding: 'utf8',
        maxBuffer: 64 * 1024 * 1024,
    });
    return {
        code: result.status,
        stdout: result.stdout || '',
        stderr: result.stderr || '',
    };
}

//  A scratch directory for the two programs the tests need: one that compiles
//  and one that does not. Both live under os.tmpdir() rather than a literal
//  `/tmp`, which the native binary would resolve differently from the shell.
const scratch = fs.mkdtempSync(path.join(os.tmpdir(), 'axiom-ext-'));

function writeScratch(name, text) {
    const file = path.join(scratch, name);
    fs.writeFileSync(file, text, 'utf8');
    return file;
}

//  ── sources -------------------------------------------------------------

const SOURCES = ['src', 'tools', 'test'].flatMap((dir) =>
    fs
        .readdirSync(path.join(ROOT, dir))
        .filter((name) => name.endsWith('.js'))
        .map((name) => path.join(dir, name))
);

test('every JavaScript file parses', () => {
    ok(SOURCES.length >= 6, `only found ${SOURCES.length} source files`);
    for (const file of SOURCES) {
        const result = spawnSync(NODE, ['--check', path.join(ROOT, file)], { encoding: 'utf8' });
        if (result.status !== 0) {
            fail(`${file}: ${(result.stderr || '').split('\n').slice(0, 4).join(' ')}`);
        }
    }
    return `${SOURCES.length} files`;
});

//  A comment ending early is the one syntax error `node --check` reports far
//  from its cause: a `*/` inside a `/** */` block closes the comment, and the
//  parser resynchronises dozens of lines later -- which is how the first version
//  of `src/extension.js` came to be reported at line 224 for a mistake on line
//  115. This test looks for the cause instead of the symptom.
//
//  It follows the house style rather than a full lexer: a block comment here
//  opens on a line of its own and closes on a line of its own, so a `/*` that is
//  not at the start of a line is a glob or a string and is skipped.
test('no comment is closed early by */ inside it', () => {
    const offenders = [];
    for (const file of SOURCES) {
        const text = fs.readFileSync(path.join(ROOT, file), 'utf8');
        let inside = false;
        text.split('\n').forEach((line, index) => {
            const trimmed = line.trim();
            if (!inside) {
                if (!trimmed.startsWith('/*')) {
                    return;
                }
                //  A comment that opens and closes on one line cannot be closed
                //  early, and the file is full of them (`/** @type {...} */`).
                if (trimmed.indexOf('*/', 2) !== -1) {
                    return;
                }
                inside = true;
                return;
            }
            if (trimmed === '*/') {
                inside = false;
                return;
            }
            const close = line.indexOf('*/');
            if (close !== -1) {
                offenders.push(`${file}:${index + 1}: ${trimmed}`);
            }
        });
        ok(!inside, `${file} ends inside a block comment`);
    }
    if (offenders.length > 0) {
        fail(offenders.join(' | '));
    }
    return 'clean';
});

//  ── manifest vs code ----------------------------------------------------

const manifest = JSON.parse(fs.readFileSync(path.join(ROOT, 'package.json'), 'utf8'));
const extension = fs.readFileSync(path.join(ROOT, 'src', 'extension.js'), 'utf8');

function registeredCommands() {
    const found = new Set();
    for (const match of extension.matchAll(/register\('(axiom\.[\w.-]+)'/g)) {
        found.add(match[1]);
    }
    return found;
}

test('the manifest and the code declare the same commands', () => {
    const declared = new Set(manifest.contributes.commands.map((entry) => entry.command));
    const registered = registeredCommands();
    ok(declared.size > 10, `manifest declares only ${declared.size} commands`);

    const missing = [...declared].filter((id) => !registered.has(id));
    const extra = [...registered].filter((id) => !declared.has(id));
    if (missing.length > 0 || extra.length > 0) {
        fail(`declared but not registered: [${missing}] · registered but not declared: [${extra}]`);
    }
    return `${declared.size} commands`;
});

test('every keybinding and menu item points at a real command', () => {
    const declared = new Set(manifest.contributes.commands.map((entry) => entry.command));
    const bindings = manifest.contributes.keybindings || [];
    ok(bindings.length > 5, `only ${bindings.length} keybindings`);

    for (const binding of bindings) {
        ok(declared.has(binding.command), `keybinding for unknown command ${binding.command}`);
        //  Either an Axiom file, or one of our own debug sessions -- the two
        //  conditions that keep a binding from firing in unrelated files.
        const when = binding.when || '';
        ok(
            when.includes('editorLangId == axiom') || when.includes('axiom.debugging'),
            `${binding.command} fires outside Axiom files: "${when}"`
        );
    }
    for (const menu of Object.values(manifest.contributes.menus || {})) {
        for (const item of menu) {
            ok(declared.has(item.command), `menu entry for unknown command ${item.command}`);
        }
    }
    return `${bindings.length} keybindings`;
});

//  F10 and F11 are the editor's own debug keys. A binding that claims them
//  unconditionally would shadow the DAP debugger, which is the thing most worth
//  having -- so the stepping keys have to be scoped to a session of ours, and
//  starting one must not be offered while it is already running.
test('the stepping keys defer to the editor while a DAP session runs', () => {
    const byCommand = new Map(manifest.contributes.keybindings.map((binding) => [binding.command, binding.when || '']));

    for (const id of ['axiom.debug.stepOver', 'axiom.debug.stepInto', 'axiom.debug.stepOut', 'axiom.debug.continue']) {
        const when = byCommand.get(id);
        ok(when !== undefined, `${id} is not bound to a key`);
        ok(when.includes('axiom.debugging'), `${id} is bound without a session guard: "${when}"`);
    }

    const start = byCommand.get('axiom.debug.start');
    ok(start && start.includes('!axiom.debugging'), `axiom.debug.start should be suppressed during a session: "${start}"`);
    return 'scoped';
});

test('a debugger is contributed, which is what F5 looks for', () => {
    const debuggers = manifest.contributes.debuggers;
    ok(Array.isArray(debuggers) && debuggers.length === 1, 'contributes.debuggers is missing');

    const debuggerEntry = debuggers[0];
    equal(debuggerEntry.type, 'axiom', 'debugger type');
    ok((debuggerEntry.languages || []).includes('axiom'), 'the debugger does not claim the axiom language');

    const launch = debuggerEntry.configurationAttributes.launch;
    ok(launch && launch.properties && launch.properties.program, 'no launch configuration');
    ok(
        (debuggerEntry.initialConfigurations || []).some((entry) => entry.type === 'axiom' && entry.request === 'launch'),
        'no initial configuration, so "create a launch.json" would produce nothing usable'
    );

    //  Activation has to include the debug events: F5 on a launch.json with no
    //  .ax file open would otherwise find an extension that is not loaded.
    const events = manifest.activationEvents || [];
    ok(events.includes('onDebug') || events.includes('onDebugResolve:axiom'), `activationEvents: ${events}`);
    return `${debuggerEntry.type}, ${Object.keys(launch.properties).length} launch fields`;
});

test('the gutter accepts breakpoints, which needs contributes.breakpoints', () => {
    //  The predicate in workbench.desktop.main.js, verbatim:
    //
    //      canSetBreakpointsIn(e){
    //        let t = e.getLanguageId();
    //        return !t || t === "jsonc" || t === "log" ? !1
    //             : this.configurationService.getValue("debug").allowBreakpointsEverywhere ? !0
    //             : this.breakpointContributions.some(i => i.language === t && i.enabled)
    //      }
    //
    //  `debug.allowBreakpointsEverywhere` ships as `default: !1`, and
    //  `breakpointContributions` is filled from an extension point named
    //  "breakpoints" -- a different registration from "debuggers". That is how a
    //  working F5 and a dead gutter coexist: contributes.debuggers makes the
    //  launch resolve, contributes.breakpoints makes the margin clickable.
    //
    //  The contribution is mirrored here rather than trusted, because a
    //  misspelled key fails silently: the editor ignores it, no error is shown,
    //  the click just does nothing.
    const entries = manifest.contributes.breakpoints;
    ok(Array.isArray(entries), 'contributes.breakpoints is missing, so the gutter ignores axiom files');

    const language = manifest.contributes.languages[0].id;

    //  additionalProperties is false on this extension point, so a key the
    //  editor does not know is a key nobody honours.
    for (const entry of entries) {
        const unknown = Object.keys(entry).filter((key) => !['language', 'when'].includes(key));
        ok(!unknown.length, `contributes.breakpoints has keys the editor does not read: ${unknown}`);
        equal(entry.language, language, 'the breakpoint contribution names a language nobody speaks');
        //  `enabled` is `!when || contextKeyService.contextMatchesRules(when)`.
        //  A `when` here would need a live context, which a unit test does not
        //  have, so the contribution is kept unconditional on purpose.
        ok(!entry.when, `contributes.breakpoints uses when: ${entry.when}, which the test cannot evaluate`);
    }

    //  And the same call the editor makes, for the language this extension owns.
    const allowBreakpointsEverywhere = false;
    const canSetBreakpointsIn = entries.some((entry) => entry.language === language && !entry.when);
    ok(canSetBreakpointsIn || allowBreakpointsEverywhere, `the gutter would refuse a click in a ${language} file`);

    return `${entries.length} unconditional contribution for ${language}`;
});

test('a run in a terminal asks for machine code, at -O2', () => {
    //  The command line `Run File` types into the terminal. It is a pure
    //  function in src/command.js, so this needs no stub and no ordering; the
    //  whole assertion is about ordering *within the command*: the jit flag has
    //  to be an option of `acvm`, and `--` ends the compiler's options. Put the
    //  flag after it and it becomes an argument to the program, which the
    //  compiler never sees -- a JIT run that silently runs interpreted, with the
    //  only symptom being a program that is slower than it should be.
    //  eslint-disable-next-line global-require
    const { runCommand } = require('../src/command');
    ok(typeof runCommand === 'function', 'runCommand is not exported');

    const file = path.join(REPO, 'examples', 'quicksort.ax');
    const acvm = 'acvm';

    //  -O2 is the default level, and what the run was asked to use.
    const withJit = runCommand(acvm, file, '-O2', true, []);
    contains(withJit, '-O2', 'the optimisation level');

    //  `--jit-c1`, not `--jit`: the tier is named, so a command can be compared
    //  with one that says `--jit-c2` without looking up what the short form
    //  means. Matched with a boundary, because a plain substring test for
    //  `--jit` also matches `--jit-c1` and would keep passing if the flag were
    //  changed back.
    ok(/--jit-c1(?=\s|$)/.test(withJit), `the tier is not named: ${withJit}`);
    ok(!/--jit(?!-c1)(?=\s|$)/.test(withJit), `the bare --jit spelling came back: ${withJit}`);

    ok(withJit.indexOf('--jit-c1') > withJit.indexOf('-O2'), 'the flag is not after the level');
    ok(withJit.endsWith('--jit-c1'), `the flag is not the last word: ${withJit}`);

    //  With program arguments the `--` separator moves to the end, and the flag
    //  has to stay in front of it or it is passed to the program instead.
    const withArgs = runCommand(acvm, file, '-O2', true, ['one', 'two']);
    contains(withArgs, '--jit-c1 -- one two', 'the separator or the arguments moved');
    ok(!/--\s+one two.*--jit-c1/.test(withArgs), `the flag landed after the separator: ${withArgs}`);

    //  Turned off: no flag at all, rather than a wrong one.
    const withoutJit = runCommand(acvm, file, '-O2', false, []);
    ok(!withoutJit.includes('--jit'), `a jit flag survived being turned off: ${withoutJit}`);
    contains(withoutJit, '-O2', 'the level disappeared with the flag');

    //  A path with a space has to be quoted, and the quote must not swallow the
    //  flags that follow.
    const spaced = path.join(REPO, 'examples', 'with space.ax');
    const quoted = runCommand(acvm, spaced, '-O2', true, []);
    contains(quoted, `"${spaced}"`, 'a path with a space is not quoted');
    ok(quoted.includes('-O2 --jit-c1'), `quoting broke the flags: ${quoted}`);

    return 'O2 + --jit-c1, before the --';
});

test('the language id and extensions agree with the grammar', () => {
    const language = manifest.contributes.languages[0];
    equal(language.id, 'axiom', 'language id');

    const grammarContribution = manifest.contributes.grammars.find(
        (entry) => entry.language === language.id
    );
    ok(grammarContribution, 'no grammar is contributed for the language');
    equal(grammarContribution.scopeName, 'source.axiom', 'scope name');

    const grammar = JSON.parse(fs.readFileSync(path.join(ROOT, grammarContribution.path), 'utf8'));
    const fromManifest = language.extensions.map((ext) => ext.replace(/^\./, '')).sort().join(',');
    equal(grammar.fileTypes.slice().sort().join(','), fromManifest, 'file types');
    return fromManifest;
});

test('the bundled grammar is a copy of the repository one', () => {
    const result = spawnSync(NODE, [path.join(ROOT, 'tools', 'sync-grammar.js'), '--check'], {
        cwd: ROOT,
        encoding: 'utf8',
    });
    if (result.status !== 0) {
        fail((result.stdout + result.stderr).trim() || 'sync-grammar --check failed');
    }
    return 'in sync';
});

//  `engines.vscode` is a hard gate: an editor whose reported version is below it
//  refuses to load the extension, with a message about compatibility rather than
//  about the manifest. Editors built on VS Code often report a base version far
//  older than the release they derive from, so a floor chosen by habit is a
//  plausible way to ship something that will not start. This checks the floor
//  against the editor actually installed here.
test('the editor installed here would load this manifest', () => {
    const cli = process.platform === 'win32' ? 'code.cmd' : 'code';
    const version = spawnSync(cli, ['--version'], { encoding: 'utf8', shell: true, timeout: 20000 });
    if (version.status !== 0 || !version.stdout) {
        return 'skipped: no "code" on PATH';
    }

    const host = /^(\d+)\.(\d+)\.(\d+)/.exec(version.stdout.trim());
    ok(host, `could not read a version out of ${JSON.stringify(version.stdout.slice(0, 40))}`);

    const floor = /^\^?(\d+)\.(\d+)\.(\d+)/.exec(manifest.engines.vscode);
    ok(floor, `unreadable engines.vscode: ${manifest.engines.vscode}`);

    const asNumber = (match) => Number(match[1]) * 10000 + Number(match[2]) * 100 + Number(match[3]);
    const hostVersion = asNumber(host);
    const floorVersion = asNumber(floor);
    if (hostVersion < floorVersion) {
        fail(`the editor reports ${host[0]}, below engines.vscode ${manifest.engines.vscode}`);
    }

    //  And the reverse: a floor set so low that it claims support for APIs that
    //  do not exist yet is a lie in the other direction. `webview.cspSource`
    //  arrived in 1.38 and is the newest thing used, so anything below that is
    //  wrong.
    ok(floorVersion >= 13800, `engines.vscode ${manifest.engines.vscode} predates the APIs in use`);
    return `host ${host[0]} >= floor ${floor[0]}`;
});

test('activation registers what the manifest promised', () => {
    //  Load `extension.js` against a stand-in for the editor API. This is the
    //  only way to exercise `activate()` without an editor, and it catches the
    //  mistakes that a manifest check cannot: a handler that throws on
    //  registration, a command registered under a name built at runtime, an
    //  id that only looks right.
    const calls = [];
    const providers = [];
    const warnings = [];
    const stub = {
        commands: {
            registerCommand(id, handler) {
                calls.push(id);
                ok(typeof handler === 'function', `${id} has no handler`);
                return { dispose() {} };
            },
            executeCommand() {
                return Promise.resolve();
            },
        },
        window: {
            activeTextEditor: undefined,
            visibleTextEditors: [],
            createOutputChannel(name) {
                return { appendLine() {}, append() {}, show() {}, dispose() {}, name };
            },
            createStatusBarItem() {
                return { show() {}, hide() {}, dispose() {} };
            },
            createTextEditorDecorationType() {
                return { dispose() {} };
            },
            createWebviewPanel() {
                return {
                    webview: { html: '', cspSource: 'vscode-resource:', onDidReceiveMessage() {}, asWebviewUri: (u) => u },
                    onDidDispose() {},
                    onDidChangeViewState() {},
                    reveal() {},
                    dispose() {},
                };
            },
            showWarningMessage(message) {
                warnings.push(String(message));
                return Promise.resolve(undefined);
            },
            showErrorMessage() {
                return Promise.resolve(undefined);
            },
            showInformationMessage() {
                return Promise.resolve(undefined);
            },
            onDidChangeActiveTextEditor() {
                return { dispose() {} };
            },
            onDidChangeTextEditorSelection() {
                return { dispose() {} };
            },
            terminals: [],
            createTerminal() {
                return { show() {}, sendText() {}, dispose() {} };
            },
        },
        workspace: {
            getConfiguration() {
                return {
                    get(key, fallback) {
                        return key in settings ? settings[key] : fallback;
                    },
                };
            },
            getWorkspaceFolder() {
                return { uri: { fsPath: REPO } };
            },
            workspaceFolders: [{ uri: { fsPath: REPO } }],
            onDidSaveTextDocument() {
                return { dispose() {} };
            },
            onDidOpenTextDocument() {
                return { dispose() {} };
            },
            onDidChangeConfiguration() {
                return { dispose() {} };
            },
            openTextDocument() {
                return Promise.resolve({ uri: { fsPath: '' }, getText: () => '' });
            },
            applyEdit() {
                return Promise.resolve(true);
            },
            asRelativePath(p) {
                return p;
            },
        },
        languages: {
            createDiagnosticCollection() {
                return { set() {}, clear() {}, dispose() {} };
            },
        },
        debug: {
            registerDebugAdapterDescriptorFactory(type, factory) {
                calls.push(`debug:${type}`);
                ok(typeof factory.createDebugAdapterDescriptor === 'function', `${type} has no descriptor factory`);
                return { dispose() {} };
            },
            registerDebugConfigurationProvider(type, provider) {
                calls.push(`config:${type}`);
                providers.push(provider);
                return { dispose() {} };
            },
            registerDebugAdapterTrackerFactory() {
                return { dispose() {} };
            },
        },
        DebugAdapterExecutable: class {
            constructor(command, args, options) {
                Object.assign(this, { command, args, options });
            }
        },
        window$: null,
        Uri: { file: (p) => ({ fsPath: p }) },
        ThemeColor: class {
            constructor(id) {
                this.id = id;
            }
        },
        Diagnostic: class {
            constructor(range, message, severity) {
                Object.assign(this, { range, message, severity });
            }
        },
        Range: class {
            constructor(a, b, c, d) {
                Object.assign(this, { a, b, c, d });
            }
        },
        Position: class {
            constructor(line, character) {
                Object.assign(this, { line, character });
            }
        },
        DiagnosticSeverity: { Error: 0, Warning: 1, Information: 2, Hint: 3 },
        ViewColumn: { One: 1, Beside: 2 },
        DecorationRangeBehavior: { ClosedClosed: 2 },
        StatusBarAlignment: { Left: 1, Right: 2 },
        ConfigurationTarget: { Workspace: 2 },
        env: { openExternal() {} },
        extensions: { getExtension: () => undefined },
    };

    const Module = require('module');
    const original = Module._load;
    Module._load = function load(request, ...rest) {
        if (request === 'vscode') {
            return stub;
        }
        return original.call(this, request, ...rest);
    };

    let disposed;
    try {
        //  eslint-disable-next-line global-require
        const api = require(path.join(ROOT, 'src', 'extension.js'));
        const context = { subscriptions: [], extensionPath: ROOT, globalState: { get() {}, update() {} } };
        return Promise.resolve(api.activate(context)).then(() => {
            const declared = manifest.contributes.commands.map((entry) => entry.command).sort();
            //  The debug factory is registered through the same `calls` list so
            //  that a missing one shows up here rather than as "F5 does
            //  nothing" in a running editor.
            const commands = calls.filter((id) => id.startsWith('axiom.')).sort();
            equal(commands.join(','), declared.join(','), 'registered commands');
            ok(calls.includes('debug:axiom'), 'no debug adapter factory was registered for "axiom"');
            ok(calls.includes('config:axiom'), 'no debug configuration provider was registered for "axiom"');
            ok(context.subscriptions.length > 0, 'activate() registered nothing to dispose');

            //  ── what F5 actually asks the provider ───────────────────────
            //
            //  In a workspace with no launch.json the editor calls
            //  resolveDebugConfiguration with an empty object and starts the
            //  session only if something usable comes back. Returning nothing
            //  cancels it -- and a cancelled session never reaches the adapter,
            //  so nothing is logged and F5 simply appears to do nothing. This
            //  is the shape that made "运行还是不行" possible right after the
            //  breakpoints started working.
            const provider = providers[0];
            ok(provider && typeof provider.resolveDebugConfiguration === 'function', 'provider has no resolver');

            const quicksort = path.join(REPO, 'examples', 'quicksort.ax');
            const axiomDocument = { uri: { fsPath: quicksort }, languageId: 'axiom' };

            //  No .ax file in front: refuse, and say why, rather than starting
            //  an adapter that would immediately fail.
            stub.window.activeTextEditor = undefined;
            warnings.length = 0;
            equal(provider.resolveDebugConfiguration(undefined, {}), undefined, 'an empty workspace with no .ax file');
            ok(warnings.length === 1, 'cancelling without a word leaves the user with a dead F5 key');

            //  An .ax file open: the session starts with that file, no
            //  launch.json needed.
            stub.window.activeTextEditor = { document: axiomDocument };
            warnings.length = 0;
            const fromNothing = provider.resolveDebugConfiguration(undefined, {});
            ok(fromNothing, 'F5 with an open .ax file and no launch.json produced no configuration');
            equal(fromNothing.type, 'axiom', 'type');
            equal(fromNothing.request, 'launch', 'request');
            equal(fromNothing.program, quicksort, 'program, resolved rather than left as ${file}');
            equal(fromNothing.optimization, '-O0', 'a debug session has to default to -O0');
            equal(warnings.length, 0, 'a configuration that works should not warn');

            //  A launch.json written from the snippet: ${file} reaches the hook
            //  unsubstituted, so the hook has to resolve it.
            const fromSnippet = provider.resolveDebugConfiguration(undefined, {
                type: 'axiom',
                request: 'launch',
                name: 'Axiom: launch program',
                program: '${file}',
            });
            equal(fromSnippet.program, quicksort, '${file} left unresolved reaches the adapter as a file named ${file}');

            //  ${workspaceFolder} in a launch.json, on a platform whose
            //  separators need no translation here.
            const fromWorkspace = provider.resolveDebugConfiguration(
                { uri: { fsPath: REPO } },
                { type: 'axiom', request: 'launch', name: 'x', program: '${workspaceFolder}/examples/quicksort.ax' }
            );
            equal(fromWorkspace.program, path.join(REPO, 'examples', 'quicksort.ax'), '${workspaceFolder} is not expanded');

            //  And a configuration that names nothing is refused rather than
            //  handed on to become "Failed to launch: program is undefined".
            stub.window.activeTextEditor = undefined;
            warnings.length = 0;
            equal(
                provider.resolveDebugConfiguration(undefined, { type: 'axiom', request: 'launch', name: 'x' }),
                undefined,
                'a launch configuration with no program'
            );
            ok(warnings.length === 1, 'refusing a programless configuration silently');

            api.deactivate();
            return `${calls.length} registrations, 4 launch shapes`;
        });
    } finally {
        Module._load = original;
        if (disposed) {
            disposed();
        }
    }
});

//  ── diagnostics, from a real failed compile ------------------------------

test('diagnostics come out of the compiler, not out of a fixture', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const bad = writeScratch(
        'bad.ax',
        ['module "bad" version "1.0.0";', '', 'function main():void {', '    int a = nosuchthing;', '    string s = 5;', '}', ''].join('\n')
    );
    const result = acvm(['check', bad]);
    ok(result.code !== 0, 'a program with two errors compiled');

    //  What the compiler said, counted independently of the parser.
    const headers = result.stderr.split('\n').filter((line) => /:\d+:\d+: (error|warning|note):/.test(line));
    ok(headers.length >= 2, `expected at least two diagnostics, compiler printed ${headers.length}`);

    const parsed = parseDiagnostics(result.stderr);
    equal(parsed.length, headers.length, 'diagnostic count');

    const first = parsed[0];
    equal(first.line, 4, 'first diagnostic line');
    equal(first.column, 13, 'first diagnostic column');
    equal(first.severity, 'error', 'first diagnostic severity');
    contains(first.message, "undefined variable 'nosuchthing'", 'first diagnostic message');
    contains(first.file, 'bad.ax', 'first diagnostic file');

    const second = parsed[1];
    equal(second.line, 5, 'second diagnostic line');
    contains(second.message, "cannot initialise 'string'", 'second diagnostic message');

    //  The source echo and the caret row must not have been folded in: a
    //  message that ends in `^^^^^^^^^^^` is the bug this line guards against.
    ok(!/\^/.test(first.message), `caret row leaked into the message: ${first.message}`);
    ok(!/^\d+ \|/.test(first.message), `source echo leaked into the message: ${first.message}`);
    return `${parsed.length} diagnostics`;
});

test('a clean compile produces no diagnostics', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const result = acvm(['check', path.join(REPO, 'examples', 'quicksort.ax')]);
    equal(result.code, 0, 'quicksort.ax failed to compile');
    equal(parseDiagnostics(result.stderr).length, 0, 'diagnostics on a clean compile');
    return 'none';
});

//  ── the IR listing -------------------------------------------------------

const irCache = new Map();

function irOf(name) {
    if (!irCache.has(name)) {
        const result = acvm(['ir', path.join(REPO, 'examples', name)]);
        if (result.code !== 0) {
            fail(`acvm ir ${name} failed: ${result.stderr.slice(0, 300)}`);
        }
        irCache.set(name, result.stdout);
    }
    return irCache.get(name);
}

function ir() {
    return irOf('shapes.ax');
}

test('the IR listing is parsed without losing instructions', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const text = ir();
    const module = parseIr(text);
    ok(module.summary, 'no module summary was found');
    ok(module.summary.functions > 200, `only ${module.summary.functions} functions`);

    //  Count the instruction lines independently, with a looser pattern than
    //  the parser uses. The two numbers agreeing means nothing fell through --
    //  which is how the carriage-return bug below was found: one row in 11539
    //  was being skipped, and only a count could have noticed.
    const lines = text.split('\n').filter((line) => /^\s{4}\d{4}\s/.test(line)).length;
    const parsed = module.functions.reduce((total, fn) => total + fn.code.length, 0);
    equal(parsed, lines, 'instruction count');

    //  `%-16s` is a minimum width, so a long position such as `shapes.ax:1234`
    //  runs straight into the opcode with no space between. A row parsed by
    //  splitting on whitespace would drop these, and they are the majority.
    const squashed = text.split('\n').filter((line) => /^\s{4}\d{4}\s+\S+:\d+[A-Z][A-Z_0-9]*/.test(line)).length;
    ok(squashed > 100, `only ${squashed} squashed rows in the listing to test against`);
    const located = module.functions.reduce(
        (total, fn) => total + fn.code.filter((instruction) => instruction.file !== null).length,
        0
    );
    const unpositioned = module.functions.reduce(
        (total, fn) => total + fn.code.filter((instruction) => instruction.file === null).length,
        0
    );
    //  A synthetic function's instructions have no position at all, and the
    //  listing prints `-` in that field. They still have to be parsed.
    equal(located + unpositioned, lines, 'positioned plus unpositioned instructions');
    ok(unpositioned > 0, 'this program has no unpositioned instructions to test the `-` column with');

    //  The disassembler prints string bytes literally, so an operand can hold a
    //  carriage return, and `.*` will not cross one. That row must survive with
    //  the character intact rather than be dropped or truncated.
    const control = module.functions
        .flatMap((fn) => fn.code)
        .filter((instruction) => instruction.operands.includes('\r'));
    ok(control.length > 0, 'the operand that holds a carriage return was lost');
    equal(control[0].op, 'CONST_STR', 'the carriage return is not on a string constant');

    //  Every opcode must be an upper-case mnemonic with an optional operand
    //  string; an empty one means the row was split in the wrong place.
    for (const fn of module.functions) {
        for (const instruction of fn.code) {
            ok(/^[A-Z][A-Z_0-9]*$/.test(instruction.op), `bad opcode ${JSON.stringify(instruction.op)} in ${fn.name}`);
            ok(Number.isInteger(instruction.ip), `bad address in ${fn.name}`);
        }
    }
    return `${module.functions.length} functions, ${lines} instructions, ${control.length} with a CR operand`;
});

test('the summary agrees with what was parsed', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    //  `module: 3 function(s), 2 global(s) (+2 compiler-generated)` counts the
    //  program's own functions only; the generated ones follow a banner and are
    //  extra. Both halves are checked, because a parser that ignored the banner
    //  would put library code in the caller's file.
    const text = irOf('concurrency.ax');
    const module = parseIr(text);
    const summary = module.summary;
    equal(summary.functions, 3, 'functions in the summary');
    equal(summary.globals, 2, 'globals in the summary');
    equal(summary.generated, 2, 'generated functions in the summary');

    equal(module.globals.length, summary.globals, 'globals parsed');
    equal(module.functions.length, summary.functions + summary.generated, 'functions parsed');
    const synthetic = module.functions.filter((fn) => fn.synthetic);
    equal(synthetic.length, summary.generated, 'functions marked compiler-generated');
    ok(
        synthetic.every((fn) => typeof fn.name === 'string' && fn.name.startsWith('__')),
        `a generated function is not named like one: ${synthetic.map((fn) => fn.name)}`
    );

    //  Generated code has no source position, and must not claim one.
    equal(
        synthetic.flatMap((fn) => fn.code).filter((instruction) => instruction.file !== null).length,
        0,
        'generated instructions carry a source position'
    );
    return `${summary.functions}+${summary.generated} functions, ${summary.globals} globals`;
});

test('a position is carried through to the parsed instruction', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const module = parseIr(ir());
    const add = module.functions.find((fn) => fn.name === 'Vec2.add');
    ok(add, 'Vec2.add is missing from shapes.ax');

    //  Read the first code row for that function out of the raw text, so the
    //  expectation comes from the compiler rather than from the parser.
    const rows = ir().split('\n');
    const start = rows.findIndex((line) => line.startsWith('function Vec2.add '));
    ok(start !== -1, 'no header for Vec2.add');
    const first = rows.slice(start).find((line) => /^\s{4}\d{4}\s/.test(line));
    const expected = /(\S+):(\d+)\s+([A-Z][A-Z_0-9]*)/.exec(first);
    ok(expected, `could not read a position out of ${JSON.stringify(first)}`);

    equal(add.code[0].file, expected[1], 'file of the first instruction');
    equal(add.code[0].line, Number(expected[2]), 'line of the first instruction');
    equal(add.code[0].op, expected[3], 'opcode of the first instruction');
    return `${expected[1]}:${expected[2]} ${expected[3]}`;
});

test('grepping one file out of the module is exact', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const module = parseIr(ir());
    const lines = linesWithCode(module, 'shapes.ax');
    ok(lines.size > 10, `only ${lines.size} lines carry code`);

    //  `shapes.ax` must lose nothing and the library must lose everything.
    const own = module.functions.filter((fn) => isFromFile(fn, 'shapes.ax'));
    ok(own.length > 0 && own.length < module.functions.length, 'file filter did not separate anything');
    for (const fn of own) {
        ok(
            fn.code.every((instruction) => instruction.file === 'shapes.ax' || instruction.file === null),
            `${fn.name} is from shapes.ax but carries code from elsewhere`
        );
    }

    //  The whole point of the filter: the library functions are most of the
    //  module and none of the file.
    const library = module.functions.filter((fn) => !isFromFile(fn, 'shapes.ax'));
    ok(library.length > 0, 'every function in the module came from shapes.ax');
    ok(
        library.every((fn) => fn.code.every((instruction) => instruction.file !== 'shapes.ax')),
        'a function counted as library code carries a shapes.ax instruction'
    );
    return `${lines.size} lines in ${own.length} of ${module.functions.length} functions`;
});

//  ── the webview ----------------------------------------------------------

test('the bytecode panel opens the function the cursor is in', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const module = parseIr(ir());
    const lines = [...linesWithCode(module, 'shapes.ax')];
    const cursorLine = lines[Math.floor(lines.length / 2)];

    const html = render({
        basename: 'shapes.ax',
        level: '-O2',
        showAll: false,
        cursorLine,
        module,
        nonce: 'n0nce',
        cspSource: 'vscode-resource:',
        error: null,
    });

    equal((html.match(/<details open>/g) || []).length, 1, 'open sections');
    ok(html.includes(`<tr data-line="${cursorLine}"`), `no row for line ${cursorLine}`);
    ok(html.includes('class="current"'), 'the current row is not marked');
    ok(html.includes('<option value="-O2" selected>'), 'the level is not selected in the picker');
    ok(html.includes('nonce-n0nce') || html.includes("'nonce-n0nce'"), 'the CSP nonce is missing');
    ok(/content="[^"]*script-src 'nonce-n0nce'/.test(html), 'the nonce is not in the CSP');

    //  Structure, not prose: the panel must be a document with the table.
    ok(html.startsWith('<!DOCTYPE html>'), 'not a document');
    ok(html.includes('<table>'), 'no instruction table');

    //  Library code is hidden by default and shown on request.
    const all = render({
        basename: 'shapes.ax',
        level: '-O2',
        showAll: true,
        cursorLine,
        module,
        nonce: 'n',
        cspSource: '',
        error: null,
    });
    ok(all.length > html.length, 'showing everything produced less HTML');
    ok(/\d+ of \d+ function\(s\)/.test(html), 'no function count');
    return `${html.length} bytes, ${all.length} bytes with library code`;
});

test('the panel escapes what it prints', () => {
    equal(escapeHtml('<b> & "q"'), '&lt;b&gt; &amp; &quot;q&quot;', 'escaping');

    //  A compiler error goes into the panel verbatim, and it can contain the
    //  source line it is about.
    const html = render({
        basename: 'x.ax',
        level: '-O0',
        showAll: false,
        cursorLine: 0,
        module: { summary: null, globals: [], functions: [] },
        nonce: 'n',
        cspSource: '',
        error: 'x.ax:1:1: error: unexpected <script>',
    });
    ok(!html.includes('<script>'), 'an error message injected a script tag');
    ok(html.includes('&lt;script&gt;'), 'the error message was dropped instead of escaped');
    return 'escaped';
});

test('a module with nothing from this file says so', () => {
    const html = render({
        basename: 'absent.ax',
        level: '-O2',
        showAll: false,
        cursorLine: 3,
        module: { summary: { functions: 1, globals: 0, generated: 0 }, globals: [], functions: [] },
        nonce: 'n',
        cspSource: '',
        error: null,
    });
    ok(html.includes('No function carries instructions from this file'), 'no explanation');
    return 'explained';
});

//  ── the debugger ---------------------------------------------------------

test('a stop line is read correctly in all three shapes', () => {
    const entry = parseStop('[1] stop at C:\\work\\quicksort.ax:167  main');
    equal(entry.index, 1, 'entry stop index');
    equal(entry.breakpoint, null, 'entry stop breakpoint');
    equal(entry.line, 167, 'entry stop line');
    equal(entry.function, 'main', 'entry stop function');
    ok(entry.file.endsWith('quicksort.ax'), `entry stop file is ${entry.file}`);

    const hit = parseStop('[2] breakpoint 1 at quicksort.ax:167  main');
    equal(hit.index, 2, 'breakpoint stop index');
    equal(hit.breakpoint, 1, 'breakpoint number');
    equal(hit.line, 167, 'breakpoint line');

    //  A stop in a function with no position -- a library routine, or a
    //  synthetic initialiser -- is reported as an offset instead.
    const offset = parseStop('[3] stop at __acvm_init_globals+2');
    equal(offset.line, 0, 'offset stop has no line');
    equal(offset.offset, 2, 'offset stop offset');
    equal(offset.function, '__acvm_init_globals', 'offset stop function');

    equal(parseStop('(adb) '), null, 'a prompt is not a stop');
    equal(parseStop('    0000  quicksort.ax:167  CALL  1'), null, 'an instruction is not a stop');
    return '3 shapes';
});

test('a debug session stops, steps and shuts down', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const session = new AdbSession({ acvm: ACVM, cwd: REPO });
    const output = [];
    session.on('output', (text) => output.push(text));

    //  167 is `fillPseudoRandom(#data[0], count, 12345u32);` -- a line that owns
    //  instructions. Its neighbours do not: 166 is a declaration with none, and
    //  a breakpoint there can never fire.
    let atBreakpoint = null;

    return session
        .start(path.join(REPO, 'examples', 'quicksort.ax'), ['quicksort.ax:167'], [], '-O0')
        .then((entry) => {
            ok(entry.stop, `no stop on entry; exit code ${entry.exitCode}, text ${entry.text.slice(0, 200)}`);
            ok(entry.stop.function.length > 0, 'the entry stop names no function');
            atBreakpoint = entry.stop;

            //  Breakpoints given on the command line may fire before the first
            //  prompt, so the first stop is either the entry point or the
            //  breakpoint; in the second case there is nothing to continue from.
            if (entry.stop.line === 167) {
                ok(entry.stop.file.endsWith('quicksort.ax'), `stopped in ${entry.stop.file}`);
                return null;
            }
            return session.send('c').then((continued) => {
                ok(continued.stop, 'the breakpoint never fired');
                equal(continued.stop.line, 167, 'breakpoint line');
                ok(continued.stop.file.endsWith('quicksort.ax'), `stopped in ${continued.stop.file}`);
                //  adb numbers breakpoints from zero, so the first one given on
                //  the command line is 0 and a test that expected 1 would pass
                //  only by never running.
                equal(continued.stop.breakpoint, 0, 'the stop does not name the breakpoint that caused it');
                atBreakpoint = continued.stop;
                return null;
            });
        })
        .then(() => session.send('n'))
        .then((stepped) => {
            ok(stepped.stop, 'stepping produced no stop');
            //  A step can legitimately land on the same source line -- one line
            //  compiles to many instructions -- so the assertion is that it is a
            //  new stop, not a new line.
            ok(stepped.stop.index > atBreakpoint.index, `stop counter did not advance: ${stepped.stop.index}`);
            ok(
                stepped.stop.line >= 167,
                `stepping went backwards, from 167 to ${stepped.stop.line}`
            );
            return session.send('bt');
        })
        .then((backtrace) => {
            ok(backtrace.text.includes('main'), `backtrace does not mention main: ${backtrace.text.slice(0, 120)}`);
            session.dispose();
            return `${output.length} chunks, stopped twice`;
        })
        .catch((error) => {
            session.dispose();
            throw error;
        });
});

test('a program that does not compile exits without a prompt', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const session = new AdbSession({ acvm: ACVM, cwd: REPO });
    const errors = [];
    session.on('output', (text) => errors.push(text));
    return session.start(path.join(scratch, 'bad.ax'), [], [], '-O0').then((entry) => {
        equal(entry.stop, null, 'a program that does not compile produced a stop');
        ok(entry.exitCode !== 0, 'the compiler exited zero on a file with errors');
        ok(errors.join('').includes('error:'), 'the compiler said nothing about the errors');
        session.dispose();
        return `exit ${entry.exitCode}`;
    });
});

//  ── the debug adapter ----------------------------------------------------

/**
 * A DAP client good enough to hold up the other end of the wire.
 *
 * The adapter is spawned as its own process -- which is how the editor runs it,
 * with `ELECTRON_RUN_AS_NODE` -- so this exercises the framing, the message
 * order and the child process, not just the handler functions.
 */
function openAdapter() {
    const child = spawn(process.execPath, [path.join(ROOT, 'src', 'dap.js')], {
        cwd: REPO,
        env: Object.assign({}, process.env, { AXIOM_ACVM: ACVM }),
        stdio: ['pipe', 'pipe', 'pipe'],
    });

    const messages = [];
    const waiters = [];
    let buffer = Buffer.alloc(0);
    let seq = 1;

    child.stdout.on('data', (chunk) => {
        buffer = Buffer.concat([buffer, chunk]);
        for (;;) {
            const header = buffer.indexOf('\r\n\r\n');
            if (header === -1) {
                return;
            }
            const length = Number(/Content-Length:\s*(\d+)/i.exec(buffer.slice(0, header).toString('latin1'))[1]);
            if (buffer.length < header + 4 + length) {
                return;
            }
            const message = JSON.parse(buffer.slice(header + 4, header + 4 + length).toString('utf8'));
            buffer = buffer.slice(header + 4 + length);
            messages.push(message);
            for (const waiter of waiters.slice()) {
                if (waiter.match(message)) {
                    waiters.splice(waiters.indexOf(waiter), 1);
                    waiter.resolve(message);
                }
            }
        }
    });

    const stderr = [];
    child.stderr.on('data', (chunk) => stderr.push(String(chunk)));

    function waitFor(match, timeout, what, from) {
        //  A stop event from an earlier step is still in `messages`, so waiting
        //  for "the next stop" has to start looking after the request that
        //  caused it. Without this the second wait returns the first stop and
        //  the assertion about stepping silently checks nothing.
        const start = from === undefined ? 0 : from;
        const found = messages.slice(start).find(match);
        if (found) {
            return Promise.resolve(found);
        }
        return new Promise((resolve, reject) => {
            const timer = setTimeout(() => {
                const index = waiters.indexOf(waiter);
                if (index !== -1) {
                    waiters.splice(index, 1);
                }
                reject(
                    new Error(
                        `timed out waiting for ${what}; saw [${messages.map((m) => m.event || m.command || m.type).join(', ')}]` +
                            (stderr.length ? `; stderr: ${stderr.join('').slice(0, 200)}` : '')
                    )
                );
            }, timeout || 15000);
            const waiter = {
                match: (message) => messages.indexOf(message) >= start && match(message),
                resolve: (message) => {
                    clearTimeout(timer);
                    resolve(message);
                },
            };
            waiters.push(waiter);
        });
    }

    return {
        messages,
        stderr,
        mark() {
            return messages.length;
        },
        send(command, args) {
            const json = JSON.stringify({ seq: seq++, type: 'request', command, arguments: args });
            child.stdin.write(`Content-Length: ${Buffer.byteLength(json, 'utf8')}\r\n\r\n${json}`);
        },
        waitFor,
        /** Every request, answered in order; failures surface as a rejected wait. */
        async request(command, args) {
            this.send(command, args);
            const response = await waitFor(
                (message) => message.type === 'response' && message.command === command
            );
            if (!response.success) {
                throw new Error(`${command} failed: ${response.message}`);
            }
            return response.body;
        },
        close() {
            child.kill();
        },
    };
}

test('the adapter answers the handshake F5 sends', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const client = openAdapter();
    const program = path.join(REPO, 'examples', 'quicksort.ax');

    return client
        .request('initialize', { clientID: 'test', adapterID: 'axiom', linesStartAt1: true, columnsStartAt1: true })
        .then((body) => {
            ok(body.supportsConfigurationDoneRequest, 'configurationDone is not supported, so nothing would start');
            return client.request('launch', { program, stopOnEntry: true, optimization: '-O0' });
        })
        //  `initialized` is what tells the client to send its breakpoints; without
        //  it the adapter starts before it knows about them.
        .then(() =>
            client.waitFor((message) => message.type === 'event' && message.event === 'initialized', 10000, 'initialized')
        )
        .then(() =>
            client.request('setBreakpoints', {
                source: { path: program },
                breakpoints: [{ line: 167 }, { line: 166 }],
            })
        )
        .then((body) => {
            const [live, dead] = body.breakpoints;
            //  167 owns instructions; 166 is a declaration, and adb would have
            //  accepted both and silently never stopped at the second.
            equal(live.verified, true, 'a breakpoint on a line with code is not verified');
            equal(dead.verified, false, 'a breakpoint on a line without code was reported as verified');
            ok(dead.message && dead.message.includes('no bytecode'), 'the unverified breakpoint says nothing');
            return client.request('configurationDone', {});
        })
        .then(() => client.waitFor((message) => message.type === 'event' && message.event === 'stopped', 20000, 'the first stop'))
        .then((stopped) => {
            equal(stopped.body.reason, 'entry', 'the first stop is not the entry point');
            ok(stopped.body.description.includes('quicksort.ax'), `the stop does not name a file: ${stopped.body.description}`);
            return client.request('stackTrace', { threadId: 1 });
        })
        .then((body) => {
            ok(body.stackFrames.length >= 1, 'no stack frames');
            equal(body.stackFrames[0].source.path, program, 'the frame points at the wrong source');
            ok(body.stackFrames[0].line > 0, 'the frame has no line');
            return client.request('scopes', { frameId: body.stackFrames[0].id });
        })
        .then((body) => {
            equal(body.scopes.length, 1, 'scope count');
            return client.request('variables', { variablesReference: body.scopes[0].variablesReference });
        })
        .then((body) => {
            //  The absence of variables is a property of the VM, and the panel
            //  says so instead of looking broken.
            const note = body.variables.find((variable) => variable.name === 'note');
            ok(note, 'nothing explains why there are no variables');
            contains(note.value, 'no variable values', 'the note');
            const mark = client.mark();
            return client.request('continue', { threadId: 1 }).then(() => mark);
        })
        .then((mark) =>
            client.waitFor((message) => message.type === 'event' && message.event === 'stopped', 20000, 'the breakpoint', mark)
        )
        .then((stopped) => {
            equal(stopped.body.reason, 'breakpoint', 'continuing did not stop at a breakpoint');
            ok(stopped.body.description.includes(':167'), `stopped at ${stopped.body.description} instead of line 167`);
            client.send('disconnect', {});
            return client.waitFor((message) => message.type === 'event' && message.event === 'terminated', 10000, 'terminated');
        })
        .then(() => {
            //  Exactly one: a second `terminated` after a disconnect is a
            //  protocol error the editor reports.
            const count = client.messages.filter((m) => m.type === 'event' && m.event === 'terminated').length;
            equal(count, 1, 'terminated events');
            client.close();
            return `${client.messages.length} messages`;
        })
        .catch((error) => {
            client.close();
            throw error;
        });
});

test('a program that does not compile fails the launch, not the editor', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const client = openAdapter();
    const program = path.join(scratch, 'bad.ax');

    return client
        .request('initialize', { clientID: 'test', adapterID: 'axiom' })
        .then(() => client.request('launch', { program, stopOnEntry: true }))
        .then(() => client.request('configurationDone', {}))
        .then(() => client.waitFor((message) => message.type === 'event' && message.event === 'terminated', 20000, 'terminated'))
        .then(() => {
            const output = client.messages
                .filter((m) => m.type === 'event' && m.event === 'output')
                .map((m) => m.body.output)
                .join('');
            contains(output, 'error:', 'the compiler diagnostics');
            const stopped = client.messages.some((m) => m.type === 'event' && m.event === 'stopped');
            ok(!stopped, 'a program that does not compile produced a stop');
            client.close();
            return 'diagnostics reached the console';
        })
        .catch((error) => {
            client.close();
            throw error;
        });
});

//  ── run ----------------------------------------------------------------

test('F5 with no stopOnEntry runs the program instead of parking on line 2', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const client = openAdapter();
    const program = path.join(REPO, 'examples', 'hello.ax');

    return client
        .request('initialize', { clientID: 'test', adapterID: 'axiom' })
        //  No `stopOnEntry`: this is the launch a user gets, because the
        //  configuration provider fills in `false`. Parking on the first line
        //  without running anything is what "一个黄色箭头指向一行代码，
        //  然后没有实际运行结果" describes.
        .then(() => client.request('launch', { program, optimization: '-O0' }))
        .then(() => client.request('configurationDone', {}))
        .then(() => client.waitFor((message) => message.type === 'event' && message.event === 'terminated', 20000, 'terminated'))
        .then(() => {
            const output = client.messages
                .filter((m) => m.type === 'event' && m.event === 'output')
                .map((m) => m.body.output)
                .join('');

            //  The program's own text has to arrive. It is the whole point.
            contains(output, 'Hello, World!', "the program's output");

            //  And no stop report: `[1] stop at hello.ax:2  main` followed by
            //  the instruction is what the adapter turned into a DAP event, or
            //  deliberately did not. Left in the console it reads as a session
            //  that is still stopped.
            ok(!/\[\d+\] (stop at|breakpoint)\b/.test(output), `the debugger's own stop report leaked: ${JSON.stringify(output.slice(0, 200))}`);
            ok(!/\bCONST_STR\b/.test(output), `the instruction line leaked: ${JSON.stringify(output.slice(0, 200))}`);

            const stopped = client.messages.filter((m) => m.type === 'event' && m.event === 'stopped');
            equal(stopped.length, 0, 'a launch without stopOnEntry reported a stop before running');

            client.close();
            return 'ran to completion, output intact';
        })
        .catch((error) => {
            client.close();
            throw error;
        });
});

test('asking for stopOnEntry still parks on the first line', () => {
    if (!ACVM) {
        return 'skipped: no acvm';
    }
    const client = openAdapter();
    const program = path.join(REPO, 'examples', 'hello.ax');

    return client
        .request('initialize', { clientID: 'test', adapterID: 'axiom' })
        .then(() => client.request('launch', { program, stopOnEntry: true, optimization: '-O0' }))
        .then(() => client.request('configurationDone', {}))
        .then(() => client.waitFor((message) => message.type === 'event' && message.event === 'stopped', 20000, 'the entry stop'))
        .then((stopped) => {
            equal(stopped.body.reason, 'entry', 'an explicit stopOnEntry did not stop at the entry point');
            client.send('disconnect', {});
            client.close();
            return 'entry stop preserved when asked for';
        })
        .catch((error) => {
            client.close();
            throw error;
        });
});

//  ── run ----------------------------------------------------------------

async function main() {
    const width = Math.max(...cases.map((entry) => entry.name.length));
    let passed = 0;
    let failed = 0;
    let skipped = 0;

    for (const entry of cases) {
        if (entry.skip) {
            skipped += 1;
            console.log(`skip  ${entry.name.padEnd(width)}  ${entry.skip}`);
            continue;
        }
        const started = Date.now();
        try {
            const note = await entry.fn();
            passed += 1;
            const elapsed = `${Date.now() - started}ms`.padStart(6);
            console.log(`ok    ${entry.name.padEnd(width)}  ${elapsed}  ${note === undefined ? '' : note}`);
        } catch (error) {
            failed += 1;
            console.log(`FAIL  ${entry.name.padEnd(width)}  ${error && error.message ? error.message : error}`);
        }
    }

    fs.rmSync(scratch, { recursive: true, force: true });
    console.log('');
    console.log(`${passed} passed, ${failed} failed, ${skipped} skipped${ACVM ? '' : ' (no acvm found)'}`);
    if (failed > 0) {
        process.exitCode = 1;
    }
}

main();
