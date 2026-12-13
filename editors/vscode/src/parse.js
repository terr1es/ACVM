'use strict';

// Text parsers for the two outputs `acvm` produces that a machine can read.
//
// Nothing here imports `vscode`, and that is deliberate: the tests feed these
// functions the real output of the real compiler instead of fixtures written by
// hand, which is the only way to notice that a format moved.
//
// The formats are not protocols -- there is no version number and no promise --
// so each parser is written against the printing code rather than against a
// sample:
//
//   diagnostics   src/Common/Diagnostic.cpp, `DiagnosticEngine::render`
//   bytecode      src/IR/Disassembler.cpp, `dumpFunction` / `dumpModule`
//
// When one of those changes, the tests in ../test fail, because they read output
// from the compiler the extension is pointed at.

//  `path:line:column: error: message`
//
//  The non-greedy path group is safe because the two numeric fields have to
//  follow: the engine keeps looking for a colon whose suffix is a number.
const DIAGNOSTIC_RE = /^(.+?):(\d+):(\d+): (error|warning|note): (.*)$/;
//  A diagnostic the compiler could not place has no prefix at all.
const BARE_DIAGNOSTIC_RE = /^(error|warning|note): (.*)$/;
//  `3 |     int y = 1 +;` and `  |                ^`
const SOURCE_ECHO_RE = /^\s*\d+ \| /;
const CARET_RE = /^\s*\| /;

const SUMMARY_RE = /^module: (\d+) function\(s\), (\d+) global\(s\)(?: \(\+(\d+) compiler-generated\))?$/;
const GLOBAL_RE = /^ {2}(\S+) offset=(\d+) size=(\d+)$/;
const FUNCTION_RE = /^function (.+) \(args=(\d+), frame=(\d+)\)$/;
//  The tail is `[\s\S]*` rather than `.*` for the reason spelled out under
//  INSTRUCTION_RE: a string constant can hold a carriage return, and `.` will
//  not cross one.
const CONSTANT_RE = /^ {4}\[(\d+)\] ([\s\S]*)$/;
const SYNTHETIC_BANNER_RE = /^compiler-generated code/;

//  `    0000  b_arith.ax:2    CONST_INT    [0] = 0`
//
//  The position field is `std::setw(16)`, which is a *minimum*: a long
//  `container.ax:546` fills it exactly and the mnemonic follows with no space at
//  all (`container.ax:546LOAD_LOCAL`). Splitting on whitespace loses those lines,
//  which is the bug this comment exists to prevent.
//
//  The operand tail is `[\s\S]*` and not `.*` because the disassembler prints a
//  string constant's bytes as they are: `CONST_STR    "<CR>"` puts a real
//  carriage return in the middle of the line. JavaScript's `.` refuses to cross
//  `\r`, so the row fails to match and the instruction disappears -- one row in
//  11539 of examples/shapes.ax, which is exactly the kind of loss that goes
//  unnoticed without a count to compare against.
const INSTRUCTION_RE = /^ {4}(\d+) {2}(?:(\S+?):(\d+)|-)\s*([A-Z][A-Z_0-9]*)\s*([\s\S]*)$/;

/**
 * Parse the diagnostics `acvm check` writes to stderr.
 *
 * Each diagnostic is a header, any number of indented continuation lines, then
 * the offending source line with a caret row under it. The echo and the caret
 * carry the location for a human; the header carries it for us, so the echo is
 * dropped rather than folded into the message a second time.
 *
 * @param {string} text
 * @returns {{file: string, line: number, column: number, severity: string, message: string}[]}
 */
function parseDiagnostics(text) {
    const out = [];
    let current = null;

    for (const raw of text.split(/\r?\n/)) {
        const line = raw.replace(/\s+$/, '');

        const located = DIAGNOSTIC_RE.exec(line);
        if (located) {
            current = {
                file: located[1],
                line: Number(located[2]),
                column: Number(located[3]),
                severity: located[4],
                message: located[5],
            };
            out.push(current);
            continue;
        }

        const bare = BARE_DIAGNOSTIC_RE.exec(line);
        if (bare) {
            current = { file: '', line: 0, column: 0, severity: bare[1], message: bare[2] };
            out.push(current);
            continue;
        }

        if (!current) {
            continue;
        }

        // The echo and the caret belong to the location we already have. Ending
        // the diagnostic here keeps a trailing "too many errors" line or the next
        // section's text out of the message.
        if (SOURCE_ECHO_RE.test(line) || CARET_RE.test(line)) {
            current = null;
            continue;
        }

        if (/^\s+\S/.test(line)) {
            current.message += ' ' + line.trim();
            continue;
        }

        current = null;
    }

    return out;
}

/**
 * Parse the listing `acvm ir` prints.
 *
 * Sections inside the output are recognised by shape, not by order, because a
 * function may have constants, or none, and the trailing compiler-generated
 * section is absent when nothing was synthesized.
 *
 * @param {string} text
 * @returns {{summary: object|null, globals: object[], functions: object[]}}
 */
function parseIr(text) {
    const module = { summary: null, globals: [], functions: [] };
    let fn = null;
    let section = null;
    let synthetic = false;

    for (const raw of text.split(/\r?\n/)) {
        if (raw === '') {
            continue;
        }

        if (SYNTHETIC_BANNER_RE.test(raw)) {
            synthetic = true;
            fn = null;
            section = null;
            continue;
        }

        const summary = SUMMARY_RE.exec(raw);
        if (summary) {
            module.summary = {
                functions: Number(summary[1]),
                globals: Number(summary[2]),
                generated: summary[3] === undefined ? 0 : Number(summary[3]),
            };
            continue;
        }

        if (raw === 'globals:') {
            section = 'globals';
            fn = null;
            continue;
        }

        // The function header is checked before the instruction pattern because
        // both can start a section and only one of them is indented.
        const header = FUNCTION_RE.exec(raw);
        if (header) {
            fn = {
                name: header[1],
                args: Number(header[2]),
                frame: Number(header[3]),
                synthetic,
                constants: [],
                code: [],
            };
            module.functions.push(fn);
            section = null;
            continue;
        }

        if (raw === '  constants:') {
            section = 'constants';
            continue;
        }

        if (raw === '  code:') {
            section = 'code';
            continue;
        }

        if (section === 'globals') {
            const global = GLOBAL_RE.exec(raw);
            if (global) {
                module.globals.push({
                    name: global[1],
                    offset: Number(global[2]),
                    size: Number(global[3]),
                });
                continue;
            }
        }

        if (fn && section === 'constants') {
            const constant = CONSTANT_RE.exec(raw);
            if (constant) {
                fn.constants.push({ index: Number(constant[1]), text: constant[2] });
                continue;
            }
        }

        if (fn && section === 'code') {
            const instruction = INSTRUCTION_RE.exec(raw);
            if (instruction) {
                const operands = instruction[5].replace(/\s+$/, '');
                fn.code.push({
                    ip: Number(instruction[1]),
                    file: instruction[2] === undefined ? null : instruction[2],
                    line: instruction[3] === undefined ? 0 : Number(instruction[3]),
                    op: instruction[4],
                    operands,
                    text: operands === '' ? instruction[4] : `${instruction[4]} ${operands}`,
                });
            }
        }
    }

    return module;
}

/**
 * Source lines of `basename` that have at least one instruction behind them.
 *
 * A breakpoint on any other line can never fire, and the debugger has no way to
 * say so: it resolves a line breakpoint lazily, so an impossible one is simply
 * silence. Knowing the answer up front is the difference between "the debugger
 * is broken" and "that line is a declaration".
 *
 * @param {ReturnType<typeof parseIr>} module
 * @param {string} basename
 * @returns {Set<number>}
 */
function linesWithCode(module, basename) {
    const lines = new Set();
    for (const fn of module.functions) {
        for (const instruction of fn.code) {
            if (instruction.file === basename) {
                lines.add(instruction.line);
            }
        }
    }
    return lines;
}

/**
 * Whether a function carries any instruction attributed to `basename`.
 *
 * Used to hide the standard library by default: importing `stdlib/algorithm.ax`
 * puts hundreds of functions in the listing, and none of them is what the reader
 * opened the panel to see.
 *
 * @param {object} fn
 * @param {string} basename
 */
function isFromFile(fn, basename) {
    return fn.code.some((instruction) => instruction.file === basename);
}

module.exports = {
    parseDiagnostics,
    parseIr,
    linesWithCode,
    isFromFile,
};
