'use strict';

// A Debug Adapter Protocol server for Axiom.
//
// This is what makes <kbd>F5</kbd> work. The editor's Run and Debug view speaks
// DAP and nothing else: without a `debuggers` contribution and an adapter that
// answers `initialize`, pressing F5 says "no debugger extension for Axiom" no
// matter how many commands the extension registers.
//
// It drives the same `acvm run --adb` REPL that `adb.js` drives, so the protocol
// knowledge lives in one place and this file is a translation layer: DAP on
// stdin/stdout, one side; line commands and text on the other.
//
// ── what this adapter cannot do ──────────────────────────────────────────
//
// Variables. `include/acvm/VM/DebugApi.h` exposes names, code, positions and
// frames through callbacks and nothing else -- there is no call that reads a
// slot. So `scopes` returns one scope whose `variables` are the frame's position
// and a note saying why the values are not there, rather than an empty panel
// that reads as a bug in the editor.
//
// ── breakpoints are verified from the compiler, not from a promise ───────
//
// `adb` accepts a breakpoint on any line and reports it as set, then never
// fires: line 166 of examples/quicksort.ax is `int before = countInversions(...)`,
// a declaration with no instructions of its own. DAP has a field for exactly
// this -- `verified` -- so the adapter compiles the program (`acvm ir` at the
// session's optimisation level) and answers truthfully, which is what turns the
// gutter dot hollow and greys the breakpoint out.
//
// Run standalone for a manual session: `node src/dap.js` and speak DAP.

const path = require('path');
const { spawnSync } = require('child_process');

const { AdbSession } = require('./adb');
const { parseIr, linesWithCode } = require('./parse');

const THREAD_ID = 1;
const FRAME_RE = /^\s*#(\d+) (\S+)\((-?\d+)\)\s+at (.+)$/;

//===--- transport ---------------------------------------------------------===//

/**
 * Split a DAP byte stream into messages.
 *
 * `Content-Length` counts bytes, not characters, so the header is read against
 * the raw buffer. Doing it on a decoded string works until an operand or a file
 * name contains a non-ASCII character and the boundary lands in the middle of
 * one.
 */
function readMessages(stream, onMessage) {
    let buffer = Buffer.alloc(0);

    stream.on('data', (chunk) => {
        buffer = Buffer.concat([buffer, chunk]);

        for (;;) {
            const header = buffer.indexOf('\r\n\r\n');
            if (header === -1) {
                return;
            }

            const lengthField = /Content-Length:\s*(\d+)/i.exec(buffer.slice(0, header).toString('latin1'));
            if (!lengthField) {
                buffer = buffer.slice(header + 4);
                continue;
            }

            const length = Number(lengthField[1]);
            const start = header + 4;
            if (buffer.length < start + length) {
                return; //  the rest of the body has not arrived yet
            }

            const body = buffer.slice(start, start + length).toString('utf8');
            buffer = buffer.slice(start + length);

            let message;
            try {
                message = JSON.parse(body);
            } catch (error) {
                continue; //  a malformed message is not worth killing the session over
            }
            onMessage(message);
        }
    });
}

function createWriter(stream) {
    return (message) => {
        const json = JSON.stringify(message);
        stream.write(`Content-Length: ${Buffer.byteLength(json, 'utf8')}\r\n\r\n${json}`);
    };
}

//===--- parsing -----------------------------------------------------------===//

/**
 * Read `adb`'s backtrace.
 *
 *   == backtrace ==
 *     #0 quicksort(0)  at quicksort.ax:77
 *     #1 main(83)  at quicksort.ax:170
 *
 * The parenthesised number is the instruction pointer inside that frame, which
 * is the only thing available for a frame in generated code: those have no
 * source position, and `adb` prints `at ?` for them.
 */
function parseBacktrace(text) {
    const frames = [];
    for (const line of String(text).split(/\r?\n/)) {
        const match = FRAME_RE.exec(line);
        if (!match) {
            continue;
        }
        const where = match[4].trim();
        const withLine = /^(.*):(\d+)$/.exec(where);
        frames.push({
            index: Number(match[1]),
            function: match[2],
            offset: Number(match[3]),
            file: withLine ? withLine[1] : where === '?' ? null : where,
            line: withLine ? Number(withLine[2]) : 0,
        });
    }
    return frames;
}

/** The executable name, and the usual places a build of this repo puts it. */
function defaultAcvm() {
    return process.platform === 'win32' ? 'acvm.exe' : 'acvm';
}

//===--- the adapter -------------------------------------------------------===//

class Adapter {
    /**
     * @param {(message: object) => void} write
     * @param {{acvm?: string, cwd?: string}} [options]
     */
    constructor(write, options) {
        this.write = write;
        this.acvm = (options && options.acvm) || process.env.AXIOM_ACVM || defaultAcvm();
        this.cwd = (options && options.cwd) || process.cwd();

        this.seq = 1;
        this.session = null;
        this.config = null;
        this.started = false;
        this.disposed = false;

        /** @type {Map<string, {id: number, line: number, verified: boolean, message?: string}[]>} */
        this.breakpoints = new Map();
        this.nextBreakpointId = 1;

        /** Lines of the program file that own at least one instruction, or null. */
        this.codeLines = null;
        this.codeLinesLevel = null;

        this.lastStop = null;
        this.frames = null;
    }

    //  ── outgoing ────────────────────────────────────────────────────────

    event(name, body) {
        this.write({ seq: this.seq++, type: 'event', event: name, body: body || {} });
    }

    respond(request, body) {
        this.write({ seq: this.seq++, type: 'response', request_seq: request.seq, success: true, command: request.command, body });
    }

    fail(request, message) {
        this.write({ seq: this.seq++, type: 'response', request_seq: request.seq, success: false, command: request.command, message });
    }

    output(text, category) {
        if (text === '' || text === undefined) {
            return;
        }
        //  The REPL writes its prompt without a newline, so it arrives glued to
        //  whatever came before it. In a terminal that is the point; in the Debug
        //  Console it is noise on every chunk, so it is dropped here and the
        //  remaining text -- the stop header and the instruction -- is kept.
        const cleaned = String(text).replace(/\(adb\) ?/g, '');
        this.event('output', { category: category || 'stdout', output: cleaned });
    }

    //  ── dispatch ────────────────────────────────────────────────────────

    handle(request) {
        if (request.type !== 'request') {
            return;
        }

        const handler = this[`on${request.command[0].toUpperCase()}${request.command.slice(1)}`];
        if (!handler) {
            //  `supportsX: false` is answered with a plain success, the way every
            //  adapter does: an error would light up the UI for a request the
            //  client was told not to make.
            this.respond(request, {});
            return;
        }

        Promise.resolve(handler.call(this, request)).catch((error) => {
            this.fail(request, error && error.message ? error.message : String(error));
        });
    }

    onInitialize(request) {
        this.respond(request, {
            supportsConfigurationDoneRequest: true,
            supportsFunctionBreakpoints: false,
            supportsConditionalBreakpoints: false,
            supportsHitConditionalBreakpoints: false,
            supportsEvaluateForHovers: false,
            supportsSetVariable: false,
            supportsTerminateRequest: true,
            supportsRestartRequest: false,
            supportsStepBack: false,
            exceptionBreakpointFilters: [],
            completionTriggerCharacters: [],
        });
    }

    onLaunch(request) {
        this.config = Object.assign({}, request.arguments);
        if (!this.config.program) {
            this.fail(request, 'launch: "program" is required');
            return;
        }
        this.respond(request);
        //  The editor sends setBreakpoints and configurationDone only after this
        //  event, which is why the session cannot be started here: the
        //  breakpoints would not exist yet.
        this.event('initialized');
    }

    onAttach(request) {
        this.fail(request, 'attach is not supported: a program is started, not joined');
    }

    onSetBreakpoints(request) {
        const source = request.arguments.source || {};
        const file = source.path;
        if (!file) {
            this.fail(request, 'setBreakpoints: no source path');
            return;
        }

        this.loadCodeLines();

        const wanted = request.arguments.breakpoints || request.arguments.lines || [];
        const list = wanted.map((entry) => {
            const line = typeof entry === 'number' ? entry : entry.line;
            return this.makeBreakpoint(file, line);
        });

        this.breakpoints.set(file, list);
        this.respond(request, { breakpoints: list.map((b) => ({ id: b.id, verified: b.verified, line: b.line, message: b.message })) });

        //  Breakpoints added after the program started are set through the REPL;
        //  the ones that existed at launch came in on the command line.
        if (this.started) {
            this.syncBreakpointsLive();
        }
    }

    onSetExceptionBreakpoints(request) {
        this.respond(request, { breakpoints: [] });
    }

    onConfigurationDone(request) {
        this.respond(request);
        void this.startSession();
    }

    onThreads(request) {
        this.respond(request, { threads: [{ id: THREAD_ID, name: 'program' }] });
    }

    onStackTrace(request) {
        this.framesFor(request.arguments.startFrame || 0, request.arguments.levels || 0)
            .then((frames) => {
                this.respond(request, { stackFrames: frames, totalFrames: frames.length });
            })
            .catch((error) => this.fail(request, error.message));
    }

    onScopes(request) {
        this.respond(request, {
            scopes: [
                {
                    name: 'Axiom',
                    //  A frame id of 0 is not a frame; every real frame gets a
                    //  reference so the panel can show its position and the note.
                    variablesReference: Math.max(1, request.arguments.frameId),
                    expensive: false,
                },
            ],
        });
    }

    onVariables(request) {
        const frame = this.frameAt(request.arguments.variablesReference);
        const variables = [];

        if (frame) {
            variables.push({
                name: 'position',
                value: frame.file ? `${frame.file}:${frame.line}` : `<no source> ${frame.function}+${frame.offset}`,
                type: 'location',
                variablesReference: 0,
            });
            variables.push({
                name: 'function',
                value: `${frame.function} (ip ${frame.offset})`,
                type: 'frame',
                variablesReference: 0,
            });
        }

        //  Said once, where a variable would be, because an empty panel reads as
        //  a broken adapter rather than as a limit of the VM.
        variables.push({
            name: 'note',
            value: 'acvm exposes no variable values: DebugApi.h has names, code, positions and frames, and no slot reader',
            type: 'string',
            variablesReference: 0,
        });

        this.respond(request, { variables });
    }

    onContinue(request) {
        this.resume('c', 'breakpoint', request);
    }

    onNext(request) {
        this.resume('n', 'step', request);
    }

    onStepIn(request) {
        this.resume('s', 'step', request);
    }

    onStepOut(request) {
        this.resume('finish', 'step', request);
    }

    onPause(request) {
        this.fail(request, 'pause is not supported: the debugger stops at safe points, and a running program cannot be interrupted here');
    }

    onEvaluate(request) {
        //  There is nothing to evaluate against -- no variables, so no expression
        //  can refer to anything. Saying so is better than an empty result.
        this.fail(request, 'evaluate is not supported: the VM cannot read a variable, so there is nothing for an expression to refer to');
    }

    onDisconnect(request) {
        this.respond(request);
        this.shutdown();
    }

    onTerminate(request) {
        this.respond(request);
        this.shutdown();
    }

    //  ── the session ─────────────────────────────────────────────────────

    makeBreakpoint(file, line) {
        const breakpoint = { id: this.nextBreakpointId++, line, verified: true };
        if (this.codeLines !== null && !this.codeLines.has(line)) {
            breakpoint.verified = false;
            breakpoint.message =
                `no bytecode is attributed to this line at ${this.codeLinesLevel}: a declaration, a brace or a comment has no instructions, ` +
                'and a breakpoint there can never fire';
        }
        return breakpoint;
    }

    /**
     * Compile the program once to learn which lines own instructions.
     *
     * The listing is produced at the same optimisation level the session will
     * run at: `acvm ir` defaults to -O2 and the levels do not agree -- 491
     * instructions against 589 for examples/quicksort.ax -- so verifying at the
     * wrong level would grey out breakpoints that work.
     */
    loadCodeLines() {
        if (this.codeLines !== null) {
            return;
        }
        const level = this.level();
        if (this.codeLinesLevel !== null && this.codeLinesLevel !== level) {
            this.codeLines = null; //  the level changed; ask again
        }

        const program = this.program();
        const result = spawnSync(this.acvm, ['ir', program, level], {
            cwd: this.sessionCwd(),
            encoding: 'utf8',
            maxBuffer: 64 * 1024 * 1024,
        });

        if (result.error || result.status !== 0) {
            //  A program that does not compile has no line table; the session
            //  will report the compiler's diagnostics instead, so declare
            //  nothing rather than greying everything out.
            this.codeLines = null;
            this.codeLinesLevel = level;
            return;
        }

        this.codeLines = linesWithCode(parseIr(result.stdout), path.basename(program));
        this.codeLinesLevel = level;
    }

    level() {
        return (this.config && this.config.optimization) || '-O0';
    }

    program() {
        const program = this.config.program;
        if (path.isAbsolute(program)) {
            return program;
        }
        const base = this.config.cwd || this.cwd;
        return path.resolve(base, program);
    }

    sessionCwd() {
        return (this.config && this.config.cwd) || this.cwd;
    }

    async startSession() {
        if (this.session || this.disposed) {
            return;
        }

        const program = this.program();
        this.loadCodeLines();

        const session = new AdbSession({ acvm: this.acvm, cwd: this.sessionCwd(), quietStops: true });
        this.session = session;

        session.on('output', (text) => this.output(text));
        session.on('exit', ({ code }) => {
            this.session = null;
            //  A disconnect kills the child, which is not something to report as
            //  an exit: `shutdown` has already sent `terminated`, and a second
            //  one makes the client log a protocol error.
            if (this.disposed) {
                return;
            }
            this.event('exited', { exitCode: code === undefined ? 0 : code });
            this.event('terminated');
        });

        const specs = [];
        for (const list of this.breakpoints.values()) {
            for (const breakpoint of list) {
                if (breakpoint.verified) {
                    specs.push(`${path.basename(program)}:${breakpoint.line}`);
                }
            }
        }

        this.started = true;
        let entry;
        try {
            entry = await session.start(program, specs, (this.config && this.config.args) || [], this.level());
        } catch (error) {
            this.output(`could not start ${this.acvm}: ${error.message}\n`, 'stderr');
            this.fail({ seq: 0, command: 'launch' }, error.message);
            this.event('terminated');
            return;
        }

        if (!entry.stop) {
            //  The program never reached a prompt: usually a compile error, whose
            //  diagnostics arrived through the stderr handler above.
            this.output(`the program exited with code ${entry.exitCode} before reaching a debugger prompt\n`, 'stderr');
            this.event('terminated');
            return;
        }

        //  Absent means "run". Stopping at the entry point is what a breakpoint
        //  already does on the line the user cares about, and a session that
        //  parks on line 2 before running anything looks, from the outside, like
        //  a program that produced no output.
        const stopOnEntry = this.config.stopOnEntry === true;
        if (stopOnEntry || entry.stop.breakpoint !== null) {
            this.onStop(entry.stop, entry.stop.breakpoint !== null ? 'breakpoint' : 'entry');
            return;
        }

        //  Run to the first breakpoint without stopping at the entry point.
        const result = await session.send('c');
        this.onStop(result.stop, 'breakpoint');
    }

    resume(command, reason, request) {
        if (!this.session) {
            this.fail(request, 'the program is not running');
            return;
        }

        this.event('continued', { threadId: THREAD_ID, allThreadsContinued: true });
        this.frames = null;

        this.session
            .send(command)
            .then((result) => {
                if (request) {
                    this.respond(request);
                }
                this.onStop(result.stop, reason);
            })
            .catch((error) => {
                if (request) {
                    this.fail(request, error.message);
                }
            });
    }

    onStop(stop, reason) {
        if (!stop) {
            this.lastStop = null;
            return;
        }

        this.lastStop = stop;
        this.frames = null;

        const parts = [];
        if (stop.function) {
            parts.push(stop.function);
        }
        if (stop.file) {
            parts.push(`${stop.file}:${stop.line}`);
        }

        this.event('stopped', {
            reason: stop.breakpoint !== null ? 'breakpoint' : reason,
            description: parts.join(' at '),
            threadId: THREAD_ID,
            allThreadsStopped: true,
        });
    }

    /**
     * Frames come from `bt`, which is one command, so this is done lazily and
     * cached until the next stop: the panel asks for it repeatedly while the
     * program sits still.
     */
    async framesFor(startFrame, levels) {
        if (!this.lastStop) {
            return [];
        }

        if (this.frames === null) {
            let parsed = [];
            if (this.session) {
                const result = await this.session.send('bt');
                parsed = parseBacktrace(result.text);
            }
            if (parsed.length === 0) {
                //  A frame with no source position still has to be shown, and the
                //  stop record has everything needed for the innermost one.
                parsed = [
                    {
                        index: 0,
                        function: this.lastStop.function,
                        offset: this.lastStop.offset === null ? 0 : this.lastStop.offset,
                        file: this.lastStop.file,
                        line: this.lastStop.line,
                    },
                ];
            }
            this.frames = parsed;
        }

        const slice = levels > 0 ? this.frames.slice(startFrame, startFrame + levels) : this.frames.slice(startFrame);
        return slice.map((frame) => {
            const source = frame.file
                ? { name: frame.file, path: this.sourcePath(frame.file) }
                : undefined;
            return {
                id: frame.index + 1,
                name: frame.file
                    ? `${frame.function}  (${frame.file}:${frame.line})`
                    : `${frame.function}  (no source, ip ${frame.offset})`,
                line: frame.line > 0 ? frame.line : 1,
                column: 1,
                source,
                instructionPointerReference: `${frame.function}+${frame.offset}`,
            };
        });
    }

    frameAt(frameId) {
        if (!this.frames) {
            return null;
        }
        return this.frames.find((frame) => frame.index + 1 === frameId) || null;
    }

    /** `bt` prints a base name (`pathTail`), so the full path has to be rebuilt. */
    sourcePath(base) {
        const program = this.program();
        if (path.basename(program) === base) {
            return program;
        }
        return path.join(path.dirname(program), base);
    }

    /**
     * Push the current breakpoint set to a running program.
     *
     * `adb` has no "replace" command, so this is delete-all then set each one.
     * The numbers therefore shift, which is why nothing here depends on them.
     */
    syncBreakpointsLive() {
        if (!this.session || !this.lastStop) {
            return; //  mid-run; the next stop will pick them up through the client
        }
        const program = path.basename(this.program());
        void this.session.send('d').then(() => {
            const lines = [];
            for (const list of this.breakpoints.values()) {
                for (const breakpoint of list) {
                    if (breakpoint.verified) {
                        lines.push(`${program}:${breakpoint.line}`);
                    }
                }
            }
            return lines.reduce(
                (chain, spec) => chain.then(() => this.session.send(`b ${spec}`)),
                Promise.resolve()
            );
        });
    }

    shutdown() {
        this.disposed = true;
        if (this.session) {
            const session = this.session;
            this.session = null;
            session.dispose();
        }
        this.event('terminated');
    }
}

//===--- main --------------------------------------------------------------===//

function main() {
    const write = createWriter(process.stdout);
    const adapter = new Adapter(write, { cwd: process.cwd() });

    readMessages(process.stdin, (message) => adapter.handle(message));

    process.stdin.on('end', () => {
        adapter.shutdown();
        process.exit(0);
    });

    //  stdout carries the protocol and nothing else: a stray console.log here
    //  would corrupt the stream, so the usual debugging aid is redirected.
    console.log = (...args) => process.stderr.write(args.join(' ') + '\n');
}

if (require.main === module) {
    main();
}

module.exports = { Adapter, readMessages, createWriter, parseBacktrace };
