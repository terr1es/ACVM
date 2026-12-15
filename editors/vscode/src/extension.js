'use strict';

// The VS Code side of the Axiom extension.
//
// Everything that can be tested without an editor lives in `parse.js`, `adb.js`
// and `bytecode.js`; this file is the part that cannot, so it is kept to wiring:
// find `acvm`, run it, put the result somewhere visible, and translate a keypress
// into a debugger command.
//
// ── the debug adapter ────────────────────────────────────────────────────
//
// The Debug Adapter Protocol server is neither here nor in this extension: it
// is `acvm dap`, so the editor and every other front end talk to the same
// adapter. What it can show is bounded by the VM's debug ABI, which exposes
// names, code, positions and frames -- but no way to read a variable. Its
// Variables panel says that instead of showing values, which is a better
// answer than a debugger that pretends to have read something.

const cp = require('child_process');
const crypto = require('crypto');
const fs = require('fs');
const path = require('path');
const vscode = require('vscode');

const { AdbSession } = require('./adb');
const { parseDiagnostics, parseIr, linesWithCode } = require('./parse');
const { render, LEVELS } = require('./bytecode');
const { runCommand, quote } = require('./command');

const AXIOM_FILES = /\.axd?$/i;
const AXIOM_SELECTOR = [{ language: 'axiom' }, { pattern: '**/*.ax' }, { pattern: '**/*.axd' }];

/** @type {vscode.DiagnosticCollection} */
let diagnostics;
/** @type {vscode.OutputChannel} */
let log;
/** @type {vscode.OutputChannel} */
let debugLog;
/** @type {{session: AdbSession, file: string}|null} */
let debugState = null;
/** @type {{panel: vscode.WebviewPanel, file: string, basename: string, level: string, showAll: boolean, module: object|null, error: string|null, cursorLine: number}|null} */
let bytecodeState = null;
/** @type {vscode.StatusBarItem} */
let statusItem;
/** @type {Record<string, vscode.TextEditorDecorationType>} */
const decorations = {};

function activate(context) {
    diagnostics = vscode.languages.createDiagnosticCollection('axiom');
    log = vscode.window.createOutputChannel('Axiom');
    debugLog = vscode.window.createOutputChannel('Axiom Debug');

    statusItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 100);
    statusItem.command = 'axiom.debug.continue';

    decorations.stoppedLine = vscode.window.createTextEditorDecorationType({
        isWholeLine: true,
        backgroundColor: new vscode.ThemeColor('editor.stackFrameHighlightBackground'),
    });

    context.subscriptions.push(
        diagnostics,
        log,
        debugLog,
        statusItem,
        decorations.stoppedLine,
        vscode.workspace.onDidSaveTextDocument((document) => {
            if (vscode.workspace.getConfiguration('axiom').get('checkOnSave') && isAxiom(document)) {
                void check(document, { quiet: true });
            }
        }),
        { dispose: stopDebug }
    );

    const register = (id, handler) => context.subscriptions.push(vscode.commands.registerCommand(id, handler));

    register('axiom.run', () => void runInTerminal());
    register('axiom.check', () => void withDocument((document) => check(document, {})));
    register('axiom.build', () => void build());
    register('axiom.showBytecode', () => void showBytecode());
    register('axiom.showTokens', () => void dump('tokens', 'Token stream'));
    register('axiom.showAst', () => void dump('ast', 'Syntax tree'));
    register('axiom.disassemble', () => void disassembleModule());

    register('axiom.debug.start', () => void startOrRestartDebug());
    register('axiom.debug.restart', () => void startOrRestartDebug({ restart: true }));
    register('axiom.debug.continue', () => void debugCommand('c', { resume: true }));
    register('axiom.debug.stepOver', () => void debugCommand('n', { resume: true }));
    register('axiom.debug.stepInto', () => void debugCommand('s', { resume: true }));
    register('axiom.debug.stepOut', () => void debugCommand('finish', { resume: true }));
    register('axiom.debug.until', () => void debugCommand('until', { resume: true }));
    register('axiom.debug.backtrace', () => void debugCommand('bt', {}));
    register('axiom.debug.disassemble', () => void debugCommand('disas', {}));
    register('axiom.debug.stop', () => stopDebug());
    register('axiom.debug.terminal', () => void debugInTerminal());

    //  Pressing F5 in a workspace with no launch.json has to work. Without a
    //  configuration provider the editor stops at a debugger picker and offers
    //  to write .vscode/launch.json; that offer can be declined, and if the
    //  file never appears, F5 afterwards does nothing and says nothing -- the
    //  session is never created, so no adapter is ever asked to start and no
    //  log records a failure. Returning the configuration here makes the launch
    //  independent of whether the file exists.
    context.subscriptions.push(
        vscode.debug.registerDebugConfigurationProvider('axiom', {
            provideDebugConfigurations() {
                return [defaultLaunchConfiguration('${file}')];
            },

            resolveDebugConfiguration(folder, config) {
                const active = vscode.window.activeTextEditor;
                const openable = active && isAxiom(active.document);

                //  With no launch.json the editor hands over an empty object.
                if (!config || (!config.type && !config.request && !config.name)) {
                    if (!openable) {
                        void vscode.window.showWarningMessage(
                            'Open an Axiom file (.ax) first, then press F5.'
                        );
                        return undefined; //  undefined cancels the session
                    }
                    return defaultLaunchConfiguration(active.document.uri.fsPath);
                }

                //  `"program": "${file}"` arrives here unsubstituted: variable
                //  expansion runs after this hook. Resolve the two variables
                //  that name a file, and leave the rest to the editor.
                if (openable && (!config.program || config.program === '${file}')) {
                    config.program = active.document.uri.fsPath;
                }
                if (typeof config.program === 'string' && folder) {
                    //  The expansion joins a Windows path ending in `\` to a
                    //  `/` from the launch.json, which produces a path with both
                    //  separators. `acvm` may well accept it, but the same
                    //  string is compared against DAP source paths later, so it
                    //  is normalised where it enters rather than where it breaks.
                    config.program = path.normalize(
                        config.program
                            .replace(/\$\{workspaceFolder\}/g, folder.uri.fsPath)
                            .replace(/\$\{workspaceRoot\}/g, folder.uri.fsPath)
                    );
                }

                if (!config.program) {
                    void vscode.window.showWarningMessage(
                        'This launch configuration names no program. Set "program" to a .ax file.'
                    );
                    return undefined;
                }

                if (config.stopOnEntry === undefined) {
                    config.stopOnEntry = false;
                }
                if (!config.optimization) {
                    config.optimization = '-O0';
                }
                return config;
            },
        })
    );

    //  The adapter is `acvm dap`: a subcommand of the compiler, in its own
    //  process so that a crash or a hung program cannot take the editor's
    //  extension host with it. `AXIOM_ACVM` names the binary whose `run --adb`
    //  the adapter drives; it is the same one and set here so a session started
    //  from a different lookup agrees with the adapter that launched it.
    context.subscriptions.push(
        vscode.debug.registerDebugAdapterDescriptorFactory('axiom', {
            createDebugAdapterDescriptor() {
                const acvm = resolveAcvm() || acvmExeName();
                return new vscode.DebugAdapterExecutable(acvm, ['dap'], {
                    env: Object.assign({}, process.env, { AXIOM_ACVM: acvm }),
                });
            },
        })
    );

    void vscode.commands.executeCommand('setContext', 'axiom.debugging', false);
}

function deactivate() {
    stopDebug();
}

/**
 * The one launch configuration this extension offers.
 *
 * `program` is a parameter rather than a literal `${file}` because the same
 * shape is used for two different jobs: the snippet the editor writes into a new
 * launch.json (where `${file}` is correct, since the file is opened later), and
 * the configuration F5 gets in a workspace that has no launch.json at all (where
 * the path has to be the document in front of the user, already resolved).
 */
function defaultLaunchConfiguration(program) {
    return {
        type: 'axiom',
        request: 'launch',
        name: 'Axiom: launch program',
        program,
        //  Off: F5 runs the program. A breakpoint still stops it, which is the
        //  stop people actually mean. Set this to true to park on the first
        //  line instead.
        stopOnEntry: false,
        optimization: '-O0',
    };
}

//===--- finding and running acvm -----------------------------------------===//

/** The executable's file name on this platform. */
function acvmExeName() {
    return process.platform === 'win32' ? 'acvm.exe' : 'acvm';
}

/**
 * Locate `acvm`: the setting first, then `PATH`, then a build tree under a
 * workspace folder.
 *
 * The build-tree step is not a guess about the user's layout so much as a
 * convenience for working on the compiler itself, where the binary always
 * lives in a `build`- or `out`-prefixed tree's `bin` directory and is never
 * installed anywhere.
 */
function resolveAcvm() {
    const configured = vscode.workspace.getConfiguration('axiom').get('acvmPath');
    if (configured) {
        return fs.existsSync(configured) ? configured : null;
    }

    const name = acvmExeName();
    const separator = process.platform === 'win32' ? ';' : ':';
    for (const directory of (process.env.PATH || '').split(separator)) {
        if (!directory) {
            continue;
        }
        const candidate = path.join(directory, name);
        if (fs.existsSync(candidate)) {
            return candidate;
        }
    }

    for (const folder of vscode.workspace.workspaceFolders || []) {
        const root = folder.uri.fsPath;
        let entries;
        try {
            entries = fs.readdirSync(root, { withFileTypes: true });
        } catch {
            continue;
        }
        for (const entry of entries) {
            if (!entry.isDirectory() || !/^(build|out)/.test(entry.name)) {
                continue;
            }
            for (const sub of ['bin', path.join('reloc_prefix', 'bin')]) {
                const candidate = path.join(root, entry.name, sub, name);
                if (fs.existsSync(candidate)) {
                    return candidate;
                }
            }
        }
    }

    return null;
}

function requireAcvm() {
    const acvm = resolveAcvm();
    if (acvm === null) {
        void vscode.window
            .showErrorMessage(
                'acvm was not found. Set "axiom.acvmPath", or put acvm on PATH.',
                'Open settings'
            )
            .then((choice) => {
                if (choice === 'Open settings') {
                    void vscode.commands.executeCommand(
                        'workbench.action.openSettings',
                        'axiom.acvmPath'
                    );
                }
            });
        return null;
    }
    return acvm;
}

/** Run acvm and collect everything it printed. */
function runAcvm(args, cwd) {
    const acvm = requireAcvm();
    if (acvm === null) {
        return Promise.resolve(null);
    }

    return new Promise((resolve) => {
        cp.execFile(
            acvm,
            args,
            { cwd, maxBuffer: 64 * 1024 * 1024, windowsHide: true },
            (error, stdout, stderr) => {
                resolve({
                    acvm,
                    code: error && typeof error.code === 'number' ? error.code : error ? 1 : 0,
                    stdout: String(stdout),
                    stderr: String(stderr),
                });
            }
        );
    });
}

function workspaceCwd(document) {
    const folder = vscode.workspace.getWorkspaceFolder(document.uri);
    return folder ? folder.uri.fsPath : path.dirname(document.uri.fsPath);
}

function isAxiom(document) {
    return AXIOM_FILES.test(document.uri.fsPath);
}

async function withDocument(action) {
    const editor = vscode.window.activeTextEditor;
    if (!editor || !isAxiom(editor.document)) {
        void vscode.window.showWarningMessage('Open an Axiom file (.ax) first.');
        return;
    }
    await action(editor.document);
}

function programArguments() {
    const args = vscode.workspace.getConfiguration('axiom').get('programArgs') || [];
    return args.length > 0 ? ['--', ...args] : [];
}

//===--- diagnostics ------------------------------------------------------===//

/**
 * Run `acvm check` and publish what it said.
 *
 * The compiler reports at most a few dozen errors and then stops, so there is no
 * debouncing to do and no reason to run this on every keystroke: a save is the
 * moment the file is worth compiling.
 */
async function check(document, options) {
    if (!isAxiom(document)) {
        return;
    }

    const level = vscode.workspace.getConfiguration('axiom').get('optimization');
    const cwd = workspaceCwd(document);

    //  The whole program is checked even when the file is not the entry point:
    //  diagnostics are reported against every file the compilation read, and
    //  filtering them to `document` would hide the reason this file fails.
    const result = await runAcvm(['check', document.uri.fsPath, level], cwd);
    if (result === null) {
        return;
    }

    const parsed = parseDiagnostics(result.stderr);
    const byFile = new Map();

    for (const item of parsed) {
        if (!item.file) {
            continue;
        }
        const key = path.resolve(cwd, item.file);
        if (!byFile.has(key)) {
            byFile.set(key, []);
        }
        const line = Math.max(item.line - 1, 0);
        const column = Math.max(item.column - 1, 0);
        const range = new vscode.Range(line, column, line, column + 1);
        const diagnostic = new vscode.Diagnostic(
            range,
            item.message,
            severityOf(item.severity)
        );
        diagnostic.source = 'acvm';
        diagnostic.code = item.severity;
        byFile.get(key).push(diagnostic);
    }

    diagnostics.clear();
    for (const [file, items] of byFile) {
        diagnostics.set(vscode.Uri.file(file), items);
    }

    const errors = parsed.filter((item) => item.severity === 'error').length;
    const warnings = parsed.filter((item) => item.severity === 'warning').length;

    if (!options.quiet) {
        if (errors === 0 && warnings === 0) {
            log.clear();
            log.appendLine(`${path.basename(document.uri.fsPath)}: ok at ${level}`);
            log.show(true);
        } else {
            log.clear();
            log.appendLine(result.stderr.trimEnd());
            log.show(true);
        }
    }

    return { errors, warnings };
}

function severityOf(name) {
    switch (name) {
        case 'error':
            return vscode.DiagnosticSeverity.Error;
        case 'warning':
            return vscode.DiagnosticSeverity.Warning;
        default:
            return vscode.DiagnosticSeverity.Information;
    }
}

//===--- running ----------------------------------------------------------===//

function terminalNamed(name) {
    return vscode.window.terminals.find(
        (terminal) => terminal.name === name && terminal.exitStatus === undefined
    );
}

async function runInTerminal() {
    await withDocument(async (document) => {
        const acvm = requireAcvm();
        if (acvm === null) {
            return;
        }
        const settings = vscode.workspace.getConfiguration('axiom');
        //  -O2 unless the user says otherwise, and machine code unless they turn
        //  it off: `Run File` means "run it the way it ships".
        const level = settings.get('optimization', '-O2');
        const jit = settings.get('jit', true) !== false;
        const terminal =
            terminalNamed('Axiom Run') ||
            vscode.window.createTerminal({ name: 'Axiom Run', cwd: workspaceCwd(document) });
        terminal.show(true);
        terminal.sendText(
            runCommand(acvm, document.uri.fsPath, level, jit, settings.get('programArgs') || []),
            true
        );
    });
}

async function build() {
    await withDocument(async (document) => {
        const acvm = requireAcvm();
        if (acvm === null) {
            return;
        }
        const cwd = workspaceCwd(document);
        const level = vscode.workspace.getConfiguration('axiom').get('optimization');
        const output = path.join(cwd, 'dist', `${path.basename(document.uri.fsPath, path.extname(document.uri.fsPath))}.acvm`);
        fs.mkdirSync(path.dirname(output), { recursive: true });

        const terminal =
            terminalNamed('Axiom Build') ||
            vscode.window.createTerminal({ name: 'Axiom Build', cwd });
        terminal.show(true);
        terminal.sendText(
            [acvm, 'build', document.uri.fsPath, level, '-o', output].map(quote).join(' '),
            true
        );
    });
}

/** Text dumps (tokens, AST, a module disassembly) go to the output channel. */
async function dump(subcommand, title) {
    await withDocument(async (document) => {
        const result = await runAcvm(
            [subcommand, document.uri.fsPath],
            workspaceCwd(document)
        );
        if (result === null) {
            return;
        }
        log.clear();
        log.appendLine(`--- ${title}: ${path.basename(document.uri.fsPath)} ---`);
        if (result.stdout) {
            log.append(result.stdout);
        }
        if (result.stderr) {
            log.append(result.stderr);
        }
        log.show(true);
    });
}

async function disassembleModule() {
    const editor = vscode.window.activeTextEditor;
    const candidate =
        editor && /\.acvm$/i.test(editor.document.uri.fsPath)
            ? editor.document
            : await vscode.window.showOpenDialog({
                  canSelectMany: false,
                  filters: { 'Axiom module': ['acvm'], 'Bytecode payload': ['axb'] },
                  title: 'Disassemble a compiled module',
              }).then((picked) => (picked && picked[0] ? { uri: picked[0] } : null));

    if (!candidate) {
        return;
    }

    const result = await runAcvm(
        ['disasm', candidate.uri.fsPath],
        path.dirname(candidate.uri.fsPath)
    );
    if (result === null) {
        return;
    }
    log.clear();
    log.appendLine(`--- disassembly: ${path.basename(candidate.uri.fsPath)} ---`);
    log.append(result.stdout || result.stderr);
    log.show(true);
}

//===--- bytecode panel ---------------------------------------------------===//

function nonce() {
    return crypto.randomBytes(16).toString('base64');
}

async function showBytecode() {
    const editor = vscode.window.activeTextEditor;
    if (!editor || !isAxiom(editor.document)) {
        void vscode.window.showWarningMessage('Open an Axiom file (.ax) first.');
        return;
    }

    const file = editor.document.uri.fsPath;
    const basename = path.basename(file);
    const level = vscode.workspace.getConfiguration('axiom').get('optimization');
    const cursorLine = editor.selection.active.line + 1;

    if (bytecodeState && bytecodeState.file === file) {
        bytecodeState.level = level;
        bytecodeState.cursorLine = cursorLine;
        bytecodeState.panel.reveal(vscode.ViewColumn.Beside, true);
        await refreshBytecode();
        return;
    }

    if (bytecodeState) {
        bytecodeState.panel.dispose();
    }

    const panel = vscode.window.createWebviewPanel(
        'axiom.bytecode',
        `Bytecode: ${basename}`,
        { viewColumn: vscode.ViewColumn.Beside, preserveFocus: true },
        { enableScripts: true, localResourceRoots: [] }
    );

    bytecodeState = {
        panel,
        file,
        basename,
        level,
        showAll: vscode.workspace.getConfiguration('axiom').get('showLibraryCode'),
        module: null,
        error: null,
        cursorLine,
    };

    panel.onDidDispose(() => {
        bytecodeState = null;
    });

    panel.webview.onDidReceiveMessage((message) => {
        if (!bytecodeState) {
            return;
        }
        if (message.type === 'reveal') {
            revealLine(message.line);
        } else if (message.type === 'level' && LEVELS.includes(message.level)) {
            bytecodeState.level = message.level;
            void refreshBytecode();
        } else if (message.type === 'showAll') {
            bytecodeState.showAll = Boolean(message.showAll);
            void refreshBytecode({ rerun: false });
        }
    });

    await refreshBytecode();
}

/**
 * Regenerate the panel.
 *
 * `rerun: false` re-renders from the module already parsed, which is all a filter
 * toggle needs; changing the level has to ask the compiler again, because the
 * level is an input to compilation rather than a way of displaying it.
 */
async function refreshBytecode(options) {
    const state = bytecodeState;
    if (!state) {
        return;
    }
    const rerun = !options || options.rerun !== false;

    if (rerun || state.module === null) {
        const result = await runAcvm(['ir', state.file, state.level], path.dirname(state.file));
        if (bytecodeState !== state) {
            return;
        }
        if (result === null) {
            return;
        }
        if (result.code !== 0) {
            state.module = null;
            state.error = (result.stderr || result.stdout).trim() || 'acvm ir failed';
        } else {
            state.module = parseIr(result.stdout);
            state.error = null;
        }
    }

    const html = render({
        basename: state.basename,
        filePath: state.file,
        level: state.level,
        showAll: state.showAll,
        cursorLine: state.cursorLine,
        module: state.module || { summary: null, globals: [], functions: [] },
        nonce: nonce(),
        cspSource: state.panel.webview.cspSource,
        error: state.error,
    });

    state.panel.webview.html = html;
    if (state.error) {
        state.panel.title = `Bytecode: ${state.basename} (failed)`;
    }
}

function revealLine(line) {
    const editor = vscode.window.visibleTextEditors.find(
        (candidate) => bytecodeState && candidate.document.uri.fsPath === bytecodeState.file
    );
    if (!editor) {
        return;
    }
    const position = new vscode.Position(Math.max(line - 1, 0), 0);
    editor.selection = new vscode.Selection(position, position);
    editor.revealRange(
        new vscode.Range(position, position),
        vscode.TextEditorRevealType.InCenterIfOutsideViewport
    );
}

//===--- debugging --------------------------------------------------------===//

/**
 * Breakpoint specs for the debugger.
 *
 * The debugger matches a file by its base name (`pathTail` and `sameFileName` in
 * adb.c), so a base name is what goes on the command line. An absolute path would
 * also work and is longer: adb keeps a spec in a 128-byte buffer and reports
 * "file name is too long" rather than truncating.
 */
function breakpointSpecs() {
    const specs = [];
    for (const breakpoint of vscode.debug.breakpoints) {
        if (!('location' in breakpoint) || !breakpoint.location) {
            continue;
        }
        const uri = breakpoint.location.uri;
        if (uri.scheme !== 'file' || !AXIOM_FILES.test(uri.fsPath)) {
            continue;
        }
        specs.push(`${path.basename(uri.fsPath)}:${breakpoint.location.range.start.line + 1}`);
    }
    return specs;
}

/**
 * Breakpoints that sit on a line with no bytecode behind them.
 *
 * A line breakpoint is resolved lazily by the debugger and never reports that it
 * cannot fire, so an impossible one looks exactly like a breakpoint the program
 * never reaches. Asking the listing is the only way to tell the two apart, and it
 * is worth one extra `acvm ir` before a session.
 */
async function unverifiedBreakpoints(module, level) {
    const byFile = new Map();
    for (const breakpoint of vscode.debug.breakpoints) {
        if (!('location' in breakpoint) || !breakpoint.location) {
            continue;
        }
        const uri = breakpoint.location.uri;
        if (uri.scheme !== 'file' || !AXIOM_FILES.test(uri.fsPath)) {
            continue;
        }
        const basename = path.basename(uri.fsPath);
        if (!byFile.has(basename)) {
            byFile.set(basename, []);
        }
        byFile.get(basename).push(breakpoint.location.range.start.line + 1);
    }

    const dead = [];
    for (const [basename, lines] of byFile) {
        const code = linesWithCode(module, basename);
        for (const line of lines) {
            if (!code.has(line)) {
                dead.push(`${basename}:${line}`);
            }
        }
    }
    return dead;
}

async function startOrRestartDebug(options) {
    await withDocument(async (document) => {
        const acvm = requireAcvm();
        if (acvm === null) {
            return;
        }

        stopDebug();

        const level = vscode.workspace.getConfiguration('axiom').get('debugOptimization');
        const cwd = workspaceCwd(document);

        //  One compilation of the listing answers both questions: which
        //  breakpoints can never fire, and what the program looks like where it
        //  is about to run.
        let listing = null;
        const listingResult = await runAcvm(['ir', document.uri.fsPath, level], cwd);
        if (listingResult && listingResult.code === 0) {
            listing = parseIr(listingResult.stdout);
        }

        if (listing) {
            const dead = await unverifiedBreakpoints(listing, level);
            if (dead.length > 0) {
                void vscode.window
                    .showWarningMessage(
                        `${dead.length} breakpoint(s) sit on a line with no bytecode at ${level} and can never fire: ${dead.join(', ')}`,
                        'Show bytecode'
                    )
                    .then((choice) => {
                        if (choice === 'Show bytecode') {
                            void showBytecode();
                        }
                    });
            }
        }

        const specs = breakpointSpecs();
        const session = new AdbSession({ acvm, cwd });
        debugState = { session, file: document.uri.fsPath };

        debugLog.clear();
        debugLog.appendLine(`--- ${path.basename(document.uri.fsPath)} at ${level} ---`);
        if (specs.length > 0) {
            debugLog.appendLine(`breakpoints: ${specs.join(', ')}`);
        }
        debugLog.show(true);

        session.on('output', (text) => debugLog.append(text));
        session.on('stop', (stop) => onStop(stop));
        session.on('prompt', () => setStatus('stopped'));
        session.on('exit', ({ code }) => {
            debugLog.appendLine(`\n-- program exited with code ${code} --`);
            debugState = null;
            setStatus('off');
            clearStoppedLine();
            void vscode.commands.executeCommand('setContext', 'axiom.debugging', false);
            statusItem.hide();
        });
        session.on('spawn-error', (error) => {
            void vscode.window.showErrorMessage(`Could not start acvm: ${error.message}`);
        });

        void vscode.commands.executeCommand('setContext', 'axiom.debugging', true);

        const entry = await session.start(
            document.uri.fsPath,
            specs,
            (vscode.workspace.getConfiguration('axiom').get('programArgs') || []),
            level
        );

        if (entry.exitCode !== null) {
            debugState = null;
            void vscode.commands.executeCommand('setContext', 'axiom.debugging', false);
            statusItem.hide();
            if (entry.exitCode !== 0) {
                await check(document, { quiet: false });
                void vscode.window.showErrorMessage(
                    `The program did not start (acvm exited with ${entry.exitCode}). See the Axiom output and the Problems panel.`
                );
            }
            return;
        }

        if (entry.stop) {
            onStop(entry.stop);
        }
    });
}

function onStop(stop) {
    if (!stop) {
        return;
    }

    const where = stop.file ? `${stop.file}:${stop.line}` : `${stop.function}+${stop.offset}`;
    debugLog.appendLine(`\n== stopped at ${where}  ${stop.function} == ${stop.instruction}`);

    if (stop.file) {
        const editor = vscode.window.visibleTextEditors.find(
            (candidate) => path.basename(candidate.document.uri.fsPath) === stop.file
        );
        if (editor) {
            const position = new vscode.Position(Math.max(stop.line - 1, 0), 0);
            editor.selection = new vscode.Selection(position, position);
            editor.revealRange(
                new vscode.Range(position, position),
                vscode.TextEditorRevealType.InCenterIfOutsideViewport
            );
            editor.setDecorations(decorations.stoppedLine, [
                new vscode.Range(position, position),
            ]);
        }
    }

    statusItem.text = `$(debug-alt) ${stop.function}:${stop.file ? stop.line : stop.offset}`;
    statusItem.tooltip = `${stop.function}  ${stop.instruction}`;
    statusItem.show();
}

function setStatus(state) {
    if (state === 'stopped') {
        if (debugState) {
            statusItem.text = '$(debug-alt) stopped';
        }
    } else if (state === 'running') {
        statusItem.text = '$(debug-continue) running';
        statusItem.show();
    }
}

function clearStoppedLine() {
    for (const editor of vscode.window.visibleTextEditors) {
        editor.setDecorations(decorations.stoppedLine, []);
    }
}

/**
 * Send one command to the debugger.
 *
 * `resume` marks the commands after which the program runs again, which is what
 * the status bar needs in order to stop claiming the program is stopped. A
 * command sent while the program is running is queued by the session, exactly as
 * a keystroke typed into a terminal would be.
 */
async function debugCommand(command, options) {
    if (!debugState) {
        const choice = await vscode.window.showWarningMessage(
            'No Axiom debug session. Start one?',
            'Start'
        );
        if (choice === 'Start') {
            await startOrRestartDebug();
        }
        return;
    }

    const session = debugState.session;
    if (session.exitCode !== null) {
        setStatus('off');
        statusItem.hide();
        return;
    }

    if (options.resume) {
        setStatus('running');
        clearStoppedLine();
    }

    const result = await session.send(command);
    if (result.text.trim() !== '') {
        debugLog.appendLine(result.text);
    }
    if (result.stop) {
        onStop(result.stop);
    }
}

function stopDebug() {
    if (!debugState) {
        clearStoppedLine();
        statusItem.hide();
        return;
    }
    const { session } = debugState;
    debugState = null;
    session.dispose();
    debugLog.appendLine('\n-- stopped by the editor --');
    clearStoppedLine();
    statusItem.hide();
    void vscode.commands.executeCommand('setContext', 'axiom.debugging', false);
}

/**
 * The same session, in a terminal.
 *
 * This is the escape hatch and it is the more capable of the two: the terminal
 * has the whole debugger -- `capture`, `functions`, `disas`, a real scrollback --
 * and the program keeps its own stdin, so a program that reads input still works.
 */
async function debugInTerminal() {
    await withDocument(async (document) => {
        const acvm = requireAcvm();
        if (acvm === null) {
            return;
        }
        const level = vscode.workspace.getConfiguration('axiom').get('debugOptimization');
        const specs = breakpointSpecs();
        const words = [acvm, 'run', document.uri.fsPath, '--adb', level];
        for (const spec of specs) {
            words.push('--break', spec);
        }
        words.push(...programArguments());

        const terminal =
            terminalNamed('Axiom Debug') ||
            vscode.window.createTerminal({ name: 'Axiom Debug', cwd: workspaceCwd(document) });
        terminal.show(false);
        terminal.sendText(words.map(quote).join(' '), true);
    });
}

module.exports = { activate, deactivate };
