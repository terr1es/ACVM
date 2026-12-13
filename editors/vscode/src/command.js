'use strict';

//  The command line `Run File` types into the terminal.
//
//  This lives on its own because it is the one part of running a program that
//  can be checked without an editor, a terminal or a compiler: it takes four
//  values and returns a string. Everything else in that path needs `vscode`.
//
//  ── why `--jit-c1` and not `--jit` ───────────────────────────────────────
//
//  They are the same tier: `tools/acvm/main.cpp` puts both spellings in one
//  branch (`arg == "--jit" || arg == "--jit-c1"`, both set jitLevel = 1).
//
//  `--jit-c1` is written out because it is the spelling that names the tier.
//  `--jit` says "compile", which stops being the whole story the moment there
//  are two tiers to choose between: a run that says `--jit` cannot be compared
//  with one that says `--jit-c2` without looking up what the short form means.
//
//  It costs nothing. On examples/quicksort.ax at -O2 the interpreted instruction
//  count goes from 410620 to 0, with `jit: 6 compiled, 0 refused`, and the
//  output is byte-identical to the interpreter's on every example tried.
//
//  ── why the order is fixed ──────────────────────────────────────────────
//
//  `--` ends the compiler's own options; everything after it belongs to the
//  program. A `--jit` that lands behind the separator is not rejected -- it
//  becomes an argument to a program that ignores it, and the run is quietly
//  interpreted. So the flag goes in front of the separator, always.

/** Quote one word for a terminal's shell. */
function quote(word) {
    return /[\s"']/.test(word) ? `"${word}"` : word;
}

/**
 * Build the command line for one run.
 *
 * @param {string} acvm   path to the compiler
 * @param {string} file   absolute path to the .ax program
 * @param {string} level  -O0 .. -O4
 * @param {boolean} jit   ask for machine code
 * @param {string[]} args arguments for the program, after `--`
 * @returns {string}
 */
function runCommand(acvm, file, level, jit, args) {
    const words = [acvm, 'run', file];
    if (level) {
        words.push(level);
    }
    if (jit) {
        words.push('--jit-c1');
    }
    if (args && args.length > 0) {
        words.push('--', ...args);
    }
    return words.map(quote).join(' ');
}

module.exports = { runCommand, quote };
