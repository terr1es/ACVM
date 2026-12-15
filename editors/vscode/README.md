# Axiom for VS Code

Syntax highlighting, diagnostics, a bytecode panel and a keyboard-driven debugger
for `.ax` and `.axd` files.

## Installing

There is no build step and no dependency — the extension is plain JavaScript on
top of the editor API, and the tests run on Node alone. Installing it is
therefore mostly a matter of getting a folder into the right place, but not
entirely: the editor keeps an index of what it has installed, and a folder it has
never indexed is a folder it will not admit to having. Method 2 does that
properly; method 3 explains what breaks when it is skipped.

### 1. Try it without installing it

```sh
code --extensionDevelopmentPath=<repo>/editors/vscode <repo>/examples/quicksort.ax
```

Or open this directory in the editor and press <kbd>F5</kbd>: a second window
starts with the extension loaded and `examples/quicksort.ax` open. Nothing is
written to the extensions folder, so this is the way to try a change; it is not a
way to have the extension tomorrow.

### 2. Package it as a `.vsix` (the reliable way)

```sh
cd editors/vscode
npx @vscode/vsce package          # writes axiom-lang.axiom-0.1.0.vsix
code --install-extension axiom-lang.axiom-0.1.0.vsix
```

`npx` downloads `vsce` on first use, so this needs a network. It earns that cost
because `--install-extension` writes the editor's extension index, which is what
the editor — and `code --list-extensions` — actually reads.

### 3. Copying the folder, which mostly works

The editor does scan `<user data>/extensions/` at startup, so a directory named
`<publisher>.<name>-<version>` is loaded and the index is rebuilt. But the index
is a cache, not a directory listing: `--list-extensions` reads it, so a folder
copied in while the editor is closed will not show up there until the editor has
started once. If there is also a stale entry for a *different* Axiom extension,
you get that one reported as installed and no complaint about the new folder.

```sh
# VS Code
cp -r editors/vscode ~/.vscode/extensions/axiom-lang.axiom-0.1.0
# forks with their own data folder, e.g. Qoder CN
cp -r editors/vscode ~/.qoder-cn/extensions/axiom-lang.axiom-0.1.0
```

Then start (or reload) the window. Use this when `npx` is not an option; prefer
method 2 otherwise.

### Before any of them: remove the older Axiom extension

An earlier syntax-only extension was published here as `local.axiom-language`,
and both declare the same language id and the same grammar scope. Two extensions
contributing one language is not an error the editor reports — it silently keeps
whichever it scanned last, so the likely outcome is that the old, stale grammar
wins and the new commands work while the highlighting does not.

Moving the folder away is not enough, because the index still lists it; the
extension has to be uninstalled so the entry goes too:

```sh
code --uninstall-extension local.axiom-language
```

That works even after the folder is gone — it is the index that is being
corrected.

### About `engines`

`package.json` asks for `^1.43.0`, which is deliberately old. The extension uses
no API newer than `webview.cspSource` (1.38) and no syntax newer than ES2017, and
several editors built on VS Code report a base version far below the release they
are really derived from. An editor whose reported version is below the declared
floor refuses to load the extension at all, so a low floor costs nothing here and
avoids that failure.

## Checking that `acvm` is found

The quickest way is to run *Axiom: Check File*: if the binary is missing it says
so and offers to open the setting. The search order is the `axiom.acvmPath`
setting, then `PATH`, then `build*/bin/acvm` and `out*/bin/acvm` under the
workspace folder — the last step is what makes working on the compiler itself
work without configuring anything.

## Keys

<kbd>F5</kbd> and <kbd>F10</kbd>–<kbd>Shift</kbd>+<kbd>F11</kbd> are the editor's
own debug keys and now work through the DAP adapter — nothing to learn if you
have debugged anything else in VS Code. The rest apply while the active editor
holds an Axiom file, and the stepping keys below take over only during one of the
extension's own in-editor sessions, so they never shadow the adapter.

| Key | Command | What it does |
| --- | --- | --- |
| <kbd>F5</kbd> | Start / continue | The DAP adapter: runs the program, then stops at breakpoints |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>D</kbd> | In-editor session | Starts one at `axiom.debugOptimization`, no `launch.json` needed |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>C</kbd> | Continue (session) | Runs to the next breakpoint |
| <kbd>F10</kbd> | Next instruction | `n` — during an in-editor session only; one VM instruction |
| <kbd>F11</kbd> | Step | `s` — one VM instruction, descending into a call |
| <kbd>Shift</kbd>+<kbd>F11</kbd> | Finish | `finish` — runs until this frame returns |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>U</kbd> | Next source line | `until` |
| <kbd>Shift</kbd>+<kbd>F5</kbd> | Stop (session) | Ends it and kills the program |
| <kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>F5</kbd> | Restart (session) | |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>B</kbd> | Show bytecode | Opens the panel described below |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>K</kbd> | Check file | Publishes diagnostics without saving |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>R</kbd> | Run file | Runs it in a terminal, at `-O2 --jit-c1` |

<kbd>F10</kbd> during an in-editor session deserves a note, because it does not
behave like <kbd>F10</kbd> in a compiled-language debugger: one source line
compiles to many instructions, so pressing it repeatedly can leave the editor on
the same line while the program moves. That is the instruction granularity of the
VM, not a stuck key. To advance by *line*, use <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>U</kbd>
— `adb`'s `until` runs to the next source line.

Everything is also in the palette under the `Axiom:` category, and the four
frequent ones are on the editor title bar.

## Running

*Run File* types a command into a terminal:

```
acvm run <file> -O2 --jit-c1
```

`-O2` is the default level and `--jit-c1` asks for machine code, so what runs is
compiled, not interpreted. It is not a small difference: on
`examples/quicksort.ax` at `-O2` the interpreted instruction count goes from
410620 to 0, and `acvm` prints `jit: 6 compiled, 0 refused`. The output is
byte-identical to the interpreter's.

`--jit-c1` and `--jit` are the same tier — `main.cpp` puts both spellings in one
branch — and the named one is used because it says which tier it is. A command
that reads `--jit` cannot be compared with a `--jit-c2` run without looking up
what the short form means.

Debugging never uses it, and does not have to be told: `acvm` turns the JIT off
under `--adb` on its own, with `note: --jit is off while --adb is attached
(compiled code has no breakpoints)`. Compiled code has no bytecode positions, so
a breakpoint in it has nothing to match — that is the reason, and it applies to
every debugger here.

## The bytecode panel

<kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>B</kbd> compiles the file the editor is in and
shows `acvm ir` in a webview: one collapsible section per function, the mnemonic
and operands in a table, and a source line on each row that jumps back to the
editor.

Two details are worth knowing because they are not obvious from looking at it:

- Only the function that contains the cursor line starts open. A program of any
  size compiles to a couple of hundred functions, most of them from the standard
  library, and opening all of them is a wall of text with the part you asked for
  buried in it.
- Library and compiler-generated functions are hidden by default and the count in
  the header says how many of the module's functions are shown. Tick the box to
  see everything; the "compiler-generated" tag marks the initialiser that
  `acvm` synthesises for globals, which has no source lines at all.

The level picker re-runs `acvm ir` at another optimisation level. Watching a
`wrapping` block or a bounds check disappear between `-O0` and `-O3` is the
reason the picker exists.

## Debugging

Press <kbd>F5</kbd> with a `.ax` file open. You do not need a `launch.json`: the
extension registers a debug configuration provider, so the editor runs the file in
front of you with `-O0`, stops at your breakpoints, and the Run and Debug view
shows a call stack. If no `.ax` file is open, F5 says so and starts nothing — an
adapter launched without a program would only fail one layer deeper.

**It runs. It does not park on the first line.** `stopOnEntry` defaults to false,
and the reason is worth stating: with it on, every F5 left a yellow arrow on line
2 and an empty console, which is indistinguishable from a program that hung. Turn
it on in a launch configuration when you want to watch the first statement.

The console shows the program's output and nothing else. `adb` also prints a stop
report — `[1] stop at hello.ax:2  main` and the instruction underneath — which the
adapter has already turned into a DAP `stopped` event, so it is dropped before it
reaches you; a second copy in the console reads as a session that is still
stopped. Dropping it is exact, not a text match: `adb` marks which line is the
instruction by position.

That provider is the difference between a working F5 and a dead one. Without it
the editor stops at a debugger picker, offers to write `.vscode/launch.json`, and
waits; if that file never gets created — the offer declined, the write failed, the
window closed — pressing F5 afterwards does nothing at all. Nothing is logged,
because no session is ever created: the adapter is never asked to start, so there
is no error from it either. A test drives the provider through the four shapes
<kbd>F5</kbd> can arrive in, including the empty one.

There are two debuggers here and it is worth knowing which is which.

**The DAP adapter** (`acvm dap`) is what <kbd>F5</kbd>, the Run button and the
Debug view use. It is a real Debug Adapter Protocol server, part of the compiler
binary rather than this extension, and it runs in its own process — `acvm dap` —
so the editor talks to it over stdio like any other debugger. It gives you the
gutter breakpoints, the stack, step over/into/out, and `stopped` reasons.

One manifest detail is easy to lose and impossible to guess: the margin is gated
on `contributes.breakpoints`, not on `contributes.debuggers`. The editor's
`canSetBreakpointsIn` checks `debug.allowBreakpointsEverywhere` — off by default
— and then a list filled by the `breakpoints` extension point. Delete that entry
and <kbd>F5</kbd> still launches, the Debug view still fills in, and clicking the
gutter does nothing at all, with no message anywhere. Both contributions are
required; a test asserts the one nobody remembers.

**The in-editor session** (<kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>D</kbd>) drives the
same `acvm run --adb` REPL from inside the editor process, with a status bar item
and a line highlight. It needs no `launch.json` and no adapter launch, which is
why it exists; the two do the same thing by different routes, so pick one.

### There are no variables, and that is not a missing feature

`include/acvm/VM/DebugApi.h` exposes names, code, positions and frames through a
set of callbacks. There is no call that reads a slot. A Variables panel built on
that ABI cannot be filled, so the adapter returns one scope containing the
frame's position and a note saying why the values are not there — an empty panel
would read as a bug in the editor, and it is not one. Changing that needs a new
call in the ABI, not more extension code.

*Axiom: Debug in Terminal* is the escape hatch: the REPL has `capture`,
`functions`, `disas` and a real scrollback, and a terminal runs all of it.

### Breakpoints on lines that cannot fire

A breakpoint on a line that owns no instructions can never fire. Declarations,
closing braces and comments are such lines — line 166 of `examples/quicksort.ax`
is `int before = countInversions(...)`, and the debugger happily reports the
breakpoint as set.

`adb` accepts it and says nothing. The adapter does not: it compiles the program
(`acvm ir`, at the session's optimisation level, because `-O0` and the default
`-O2` disagree — 589 instructions against 491 for that file) and answers DAP's
`verified` field truthfully. The gutter dot goes hollow, the breakpoint is greyed
out, and hovering it says why. It is the one field in the protocol that exists
for this exact problem.

At `-O2` and above the optimiser also merges and reorders instructions, so a
breakpoint can stop somewhere nearby rather than where you put it. That is why
`optimization` defaults to `-O0` in a launch configuration.

## Settings

| Setting | Default | Meaning |
| --- | --- | --- |
| `axiom.acvmPath` | `""` | The binary. Empty means: `PATH`, then a build tree |
| `axiom.optimization` | `-O2` | Level for run, check and the bytecode panel |
| `axiom.jit` | `true` | Pass `--jit-c1` to a run, so machine code is what executes. Never used while debugging |
| `axiom.debugOptimization` | `-O0` | Level for a session; `-O4` is not offered because it deletes safe points |
| `axiom.checkOnSave` | `true` | Run `acvm check` on save |
| `axiom.programArgs` | `[]` | Arguments passed to the program after `--` |
| `axiom.showLibraryCode` | `false` | Open the bytecode panel with the library visible |

## The grammar is a copy, and that is checked

`syntaxes/axiom.tmLanguage.json` is generated from `editors/textmate/axiom.tmLanguage.json`,
which is the one grammar both editors use. Editing the copy is a mistake that
survives until the next regeneration, so the test suite fails when the two differ:

```sh
npm run sync-grammar            # copy the repository grammar in
npm run sync-grammar -- --check # exit 1 if the copy is stale
```

## Tests

```sh
npm test
```

Twenty-eight checks, no dependencies, about a second. What makes them worth having is
that none of the parsers is fed a hand-written fixture: every one reads the real
output of the real compiler. `test/run.js` runs `acvm check` on a program with two
errors, `acvm ir` on two of the examples, and starts a live `acvm run --adb`
session on `examples/quicksort.ax` to step it. A fixture would keep passing after
the compiler changed what it prints; this does not.

The suite has already paid for itself three times:

- `acvm` prints a string constant's bytes literally, so an operand can contain a
  carriage return, and JavaScript's `.` will not cross one. One instruction row
  in 11,539 was being dropped by `parse.js` and rendered as nothing. Only a count
  against the raw listing could have shown it.
- A `*/` inside a `/** */` comment closed it early, and `node --check` reported
  the resulting syntax error 109 lines later, in code that was correct. The
  suite now looks for that pattern directly, because the compiler's error
  position is useless for it.
- `engines.vscode` said `^1.75.0` while the editor on this machine reports
  1.43.0 — a version chosen by habit, from before the extension had been loaded
  anywhere. The host would have refused to load it with a compatibility message
  that says nothing about the manifest. One check now compares the declared
  floor with the installed editor's version.

The pieces that cannot be tested without an editor are kept in one file,
`src/extension.js`, and are limited to wiring: find `acvm`, run it, put the
result somewhere visible, translate a keypress. `src/parse.js`,
`src/adb.js` and `src/bytecode.js` import nothing from `vscode`, which is what
makes them testable — including the webview, whose `render()` returns the whole
document as a string.
