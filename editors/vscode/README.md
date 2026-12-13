# Axiom for VS Code

Syntax highlighting, diagnostics, a bytecode panel and a keyboard-driven debugger
for `.ax` and `.axd` files.

## Installing

There is no build step and no dependency — the extension is plain JavaScript on
top of the editor API, and the tests run on Node alone. That makes installation a
copy rather than a package, and there are three ways to do it.

### 1. Try it without installing it

```sh
code --extensionDevelopmentPath=<repo>/editors/vscode <repo>/examples/quicksort.ax
```

Or open this directory in the editor and press <kbd>F5</kbd>: a second window
starts with the extension loaded and `examples/quicksort.ax` open. Nothing is
written to the extensions folder, so this is the way to try a change; it is not a
way to have the extension tomorrow.

### 2. Install it by copying the folder

The editor scans `<user data>/extensions/` at startup and loads whatever is
there, so an extension is just a directory named `publisher.name-version`:

```sh
# VS Code
cp -r editors/vscode ~/.vscode/extensions/axiom-lang.axiom-0.1.0
# forks that keep their own data folder, e.g. Qoder CN
cp -r editors/vscode ~/.qoder-cn/extensions/axiom-lang.axiom-0.1.0
```

Then reload the window (*Developer: Reload Window*). Copying an update over an
existing folder is enough; there is nothing to register. The name has to follow
`<publisher>.<name>-<version>` or the editor will not associate the folder with
the extension and it will show up as an orphan.

### 3. Package it as a `.vsix`

Better for handing it to someone else, and the only way to `--install-extension`:

```sh
npx @vscode/vsce package          # writes axiom-lang.axiom-0.1.0.vsix
code --install-extension axiom-lang.axiom-0.1.0.vsix
```

`npx` downloads `vsce` on first use, so this needs a network; the two methods
above do not.

### Before any of them: remove the older Axiom extension

An earlier syntax-only extension was published here as `local.axiom-language`,
and both declare the same language id and the same grammar scope. Two extensions
contributing one language is not an error the editor reports — it silently keeps
whichever it scanned last, so the likely outcome is that the old, stale grammar
wins and the new commands work while the highlighting does not.

Uninstall it first (*Extensions* panel → Axiom → Uninstall), or move its folder
out of the way:

```sh
mv ~/.qoder-cn/extensions/local.axiom-language-0.3.1 ~/axiom-language-0.3.1.bak
```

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

All of them apply only while the active editor holds an Axiom file.

| Key | Command | What it does |
| --- | --- | --- |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>D</kbd> | Start debugging | Starts a session at `axiom.debugOptimization`, honouring the breakpoints in the gutter |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>C</kbd> | Continue | Runs to the next breakpoint |
| <kbd>F10</kbd> | Next instruction | `n` — one instruction, stepping over a call |
| <kbd>F11</kbd> | Step | `s` — one instruction, descending into a call |
| <kbd>Shift</kbd>+<kbd>F11</kbd> | Finish | `finish` — runs until this frame returns |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>U</kbd> | Next source line | `until` |
| <kbd>Shift</kbd>+<kbd>F5</kbd> | Stop | Ends the session and kills the program |
| <kbd>Ctrl</kbd>+<kbd>Shift</kbd>+<kbd>F5</kbd> | Restart | |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>B</kbd> | Show bytecode | Opens the panel described below |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>K</kbd> | Check file | Publishes diagnostics without saving |
| <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>R</kbd> | Run file | Runs it in a terminal, at `axiom.optimization` |

<kbd>F10</kbd> deserves a note, because it does not behave like <kbd>F10</kbd> in a
compiled-language debugger: one source line compiles to many instructions, so
pressing it repeatedly can leave the editor on the same line while the program
moves. That is the instruction granularity of the VM, not a stuck key. To advance
by *line*, use <kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>U</kbd> — `adb`'s `until`
runs to the next source line and is the key that matches the usual expectation.
Instruction-level stepping is what makes the bytecode panel worth having next to
the debugger, which is why it keeps a key of its own.

Everything is also in the palette under the `Axiom:` category, and the four
frequent ones are on the editor title bar.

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

## Debugging, and why there is no launch configuration

The debugger drives `acvm run --adb` — the REPL — and translates keypresses into
line commands. The editor follows the line the program stops on, a status bar
item shows the function, and a whole-line highlight marks the stop.

It is not a Debug Adapter Protocol implementation, and that is a fact about
`acvm` rather than a shortcut. `include/acvm/VM/DebugApi.h` exposes names, code,
positions and frames through a set of callbacks; it has no way to read a
variable. A DAP adapter built on that ABI would show an empty Variables panel,
which is a worse experience than a debugger that simply says where it stopped.
So variables are not available here, and no amount of extension work would
change that without a change to the ABI.

*Axiom: Debug in Terminal* is the escape hatch for the same reason: the REPL has
`capture`, `functions` and `disas`, and a terminal shows all of it with a real
scrollback. The editor session speaks the same protocol and uses a subset of it.

Two things about breakpoints are worth stating because they look like bugs:

- A breakpoint on a line that owns no instructions can never fire. Declarations,
  closing braces and comments are such lines, and so is anything an optimiser
  removed. Starting a session checks the compiled module and warns, by line,
  which breakpoints are in that state instead of leaving you to guess why the
  program ran past them.
- At `-O2` and above, the optimiser merges and reorders instructions, so a
  breakpoint may stop somewhere nearby rather than exactly where you put it.
  That is why `axiom.debugOptimization` defaults to `-O0`.

## Settings

| Setting | Default | Meaning |
| --- | --- | --- |
| `axiom.acvmPath` | `""` | The binary. Empty means: `PATH`, then a build tree |
| `axiom.optimization` | `-O2` | Level for run, check and the bytecode panel |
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

Twenty checks, no dependencies, about a second. What makes them worth having is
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
