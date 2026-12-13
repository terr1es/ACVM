'use strict';

// Drives `acvm run --adb`, the Axiom debugger, as a child process.
//
// ── why a child process and not the Debug Adapter Protocol ────────────────
//
// `adb` is a REPL over stdio: it prints `(adb) ` and then blocks on a line from
// stdin. It is not a DAP server and cannot be made into one from the outside,
// because the VM's debug ABI (include/acvm/VM/DebugApi.h) exposes names, code,
// positions and frames -- and no way to read a variable. A DAP adapter without a
// Variables panel is a debugger that looks complete and is not, which is worse
// than one that says what it is.
//
// So this module speaks the protocol that exists. What it buys over typing into
// a terminal is that the extension knows where the program stopped, which is what
// lets the editor follow the running line, and that a keypress can send a command
// while focus stays in the editor.
//
// No `vscode` import, so the tests run against the real compiler.

const { spawn } = require('child_process');
const { EventEmitter } = require('events');

//  The prompt is written without a newline, so it is the only thing that can
//  occupy an otherwise empty partial line. That is what makes this delimit a
//  response: everything between two prompts belongs to one command.
const PROMPT = '(adb) ';

//  `[3] stop at quicksort.ax:167  main`
//  `[4] breakpoint 0 at quicksort.ax:167  main`
//  `[1] stop at main+0`
//
//  The `stop` and `breakpoint N` spellings are one alternative rather than two
//  patterns because everything after `at` is read the same way; forgetting the
//  bare `stop` is how the entry stop -- the first one a session ever sees -- went
//  missing.
const STOP_HEADER_RE = /^\[(\d+)\] (?:(?:breakpoint (\d+)|stop) )at (.+)$/;
const STOP_POSITION_RE = /^(.+?):(\d+)  (.+)$/;
const STOP_OFFSET_RE = /^(.+)\+(\d+)$/;

/**
 * A running program under the debugger.
 *
 * Events:
 *   output  (text)      program and debugger text, as it arrives
 *   stop    (info)      the program stopped; see `parseStop`
 *   exit    ({code})    the process ended
 *   spawn-error (err)   the executable could not be started
 */
class AdbSession extends EventEmitter {
    /**
     * @param {{acvm: string, cwd: string}} options
     */
    constructor(options) {
        super();
        this.acvm = options.acvm;
        this.cwd = options.cwd;
        //  A debug adapter has already turned each stop into a DAP `stopped`
        //  event, so `[3] breakpoint 0 at foo.ax:12` and the instruction under
        //  it are a second copy of what the editor is drawing in the margin.
        //  Left in, they read as program output -- and, worse, as a stop that
        //  happened when the adapter deliberately did not report one.
        this.quietStops = options.quietStops === true;
        this.child = null;
        this.stopped = null;
        this.exitCode = null;

        this._raw = '';
        this._lines = [];
        this._queue = [];
        this._pending = null;
        this._atPrompt = false;
        this._stop = null;
        this._awaitingInstruction = false;
        this._entry = null;
        this._disposed = false;
    }

    /**
     * Start the program under the debugger.
     *
     * Resolves when the debugger reaches its first stop, which is always the
     * entry point: `adb` stops there on purpose so that breakpoints can be set
     * from a prompt. Rejects only when the process could not be started at all --
     * a compile error is not a rejection, it is a run that ended before reaching
     * a prompt, and `exitCode` says so.
     *
     * @param {string} file     absolute path to the .ax program
     * @param {string[]} breaks breakpoint specs, `file.ax:12` or `name`
     * @param {string[]} extra  program arguments, passed after `--`
     * @param {string} level    -O0 .. -O3
     */
    start(file, breaks, extra, level) {
        const args = ['run', file, '--adb'];
        if (level) {
            args.push(level);
        }
        for (const spec of breaks) {
            args.push('--break', spec);
        }
        if (extra.length > 0) {
            args.push('--', ...extra);
        }

        return new Promise((resolve, reject) => {
            this._entry = { resolve };
            let child;
            try {
                child = spawn(this.acvm, args, { cwd: this.cwd, stdio: ['pipe', 'pipe', 'pipe'] });
            } catch (error) {
                this._entry = null;
                reject(error);
                return;
            }
            this.child = child;

            child.on('error', (error) => {
                if (this._entry) {
                    this._entry = null;
                    reject(error);
                } else {
                    this.emit('spawn-error', error);
                }
            });

            child.stdout.setEncoding('utf8');
            child.stdout.on('data', (chunk) => this._onData(chunk));

            //  stderr carries the compiler's notes and diagnostics. A debug run
            //  of a file that does not compile prints them and exits without ever
            //  showing a prompt.
            child.stderr.setEncoding('utf8');
            child.stderr.on('data', (chunk) => this.emit('output', chunk));

            child.on('close', (code) => {
                this.exitCode = code === null ? -1 : code;
                //  Output is handed over a line at a time, so a program whose
                //  last write had no newline would lose it here. The prompt has
                //  already been taken out of `_raw` by then.
                if (this._raw) {
                    this._emit(this._raw, false, '');
                    this._raw = '';
                }
                if (this._entry) {
                    const entry = this._entry;
                    this._entry = null;
                    entry.resolve({ stop: null, text: this._lines.join('\n'), exitCode: this.exitCode });
                }
                if (this._pending) {
                    const job = this._pending;
                    this._pending = null;
                    job.resolve({ text: this._lines.join('\n'), stop: this._takeStop() });
                }
                this._queue.length = 0;
                this.emit('exit', { code: this.exitCode });
            });
        });
    }

    /**
     * Send one debugger command and resolve with its response.
     *
     * Commands are queued while the program is running, exactly as keystrokes
     * into a terminal are: `adb` reads stdin only when it is stopped, so a command
     * sent mid-run takes effect at the next stop rather than being lost.
     *
     * @param {string} command
     * @returns {Promise<{text: string, stop: object|null}>}
     */
    send(command) {
        return new Promise((resolve) => {
            this._queue.push({ command, resolve });
            this._pump();
        });
    }

    /** Terminate the program. */
    dispose() {
        this._disposed = true;
        this._queue.length = 0;
        if (this.child && this.exitCode === null) {
            this.child.kill();
        }
    }

    /** True while the program exists and is waiting for a command. */
    get isStopped() {
        return this._atPrompt && this.exitCode === null;
    }

    _pump() {
        if (this._disposed || !this._atPrompt || this._pending || this._queue.length === 0) {
            return;
        }
        const job = this._queue.shift();
        this._pending = job;
        this._atPrompt = false;
        this.child.stdin.write(`${job.command}\n`);
    }

    _onData(chunk) {
        this._raw += chunk;

        let newline;
        while ((newline = this._raw.indexOf('\n')) >= 0) {
            const line = this._raw.slice(0, newline).replace(/\r$/, '');
            this._raw = this._raw.slice(newline + 1);
            this._onLine(line);
        }

        //  A partial line equal to the prompt is the debugger waiting for input.
        //  A program that prints the four characters `(adb) ` and nothing else on
        //  a line would be indistinguishable here; the terminal mode has no such
        //  ambiguity, which is why it stays available.
        if (this._raw === PROMPT) {
            this._raw = '';
            this._atPrompt = true;
            this._settle();
        }
    }

    _onLine(line) {
        //  The line after a stop header is the instruction about to run. `adb`
        //  tells us which line that is by position, not by looking at it, which
        //  is why nothing here has to guess from the text.
        if (this._awaitingInstruction && this._stop) {
            this._stop.instruction = line.trim();
            this._awaitingInstruction = false;
            this.stopped = this._stop;
            this.emit('stop', this._stop);
            this._lines.push(line);
            this._emit(line, true);
            return;
        }

        this._lines.push(line);

        const header = STOP_HEADER_RE.exec(line);
        if (header) {
            const parsed = parseStop(line);
            if (parsed) {
                this._stop = parsed;
                this._awaitingInstruction = true;
                this._emit(line, true);
                return;
            }
        }

        this._emit(line, false);
    }

    /**
     * Hand one line to the consumer, unless it belongs to a stop report.
     *
     * `ending` exists for one case: a program whose last write had no newline.
     * That text is flushed when the process closes, and adding a `\n` there
     * would print a line the program never wrote.
     */
    _emit(line, isStopReport, ending) {
        if (isStopReport && this.quietStops) {
            return;
        }
        this.emit('output', line + (ending === undefined ? '\n' : ending));
    }

    _takeStop() {
        const stop = this._stop;
        this._stop = null;
        this._awaitingInstruction = false;
        return stop;
    }

    _settle() {
        const stop = this._takeStop();
        const text = this._lines.join('\n');
        this._lines = [];

        if (this._pending) {
            const job = this._pending;
            this._pending = null;
            job.resolve({ text, stop });
        } else if (this._entry) {
            const entry = this._entry;
            this._entry = null;
            entry.resolve({ stop, text, exitCode: null });
        } else {
            this.emit('prompt', { text, stop });
        }

        this._pump();
    }
}

/**
 * Parse one stop header.
 *
 * @param {string} line
 * @returns {{index: number, breakpoint: number|null, file: string|null, line: number, function: string, offset: number|null, instruction: string}|null}
 */
function parseStop(line) {
    const header = STOP_HEADER_RE.exec(line);
    if (!header) {
        return null;
    }

    const stop = {
        index: Number(header[1]),
        breakpoint: header[2] === undefined ? null : Number(header[2]),
        file: null,
        line: 0,
        function: '',
        offset: null,
        instruction: '',
    };

    const position = STOP_POSITION_RE.exec(header[3]);
    if (position) {
        stop.file = position[1];
        stop.line = Number(position[2]);
        stop.function = position[3];
        return stop;
    }

    const offset = STOP_OFFSET_RE.exec(header[3]);
    if (offset) {
        stop.function = offset[1];
        stop.offset = Number(offset[2]);
        return stop;
    }

    stop.function = header[3];
    return stop;
}

module.exports = { AdbSession, parseStop, PROMPT };
