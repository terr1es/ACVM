# Editor support

Axiom ships one derived artifact for editors: a **TextMate grammar**. It is a plain
[JSON grammar](https://macromates.com/manual/en/language_grammars) with no dependency on
any particular editor, so it can be consumed by any host that reads the format, and it can
be translated to another form by a tool.

```
editors/
  textmate/axiom.tmLanguage.json   the grammar (scope source.axiom, fileTypes ax and axd)
  linguist/axiom.yml               the language definition for GitHub's detection
  samples/selftest.ax              one token class per section, for checking a colour scheme
  samples/decl.axd                 a declaration file, which highlights differently
  vscode/                          an extension built on all of the above
```

## Using it

Point your editor's syntax support at `textmate/axiom.tmLanguage.json` and associate it
with the extensions in its `fileTypes` (`ax` and `axd`). `samples/selftest.ax` covers every
token class in one file, so a colour scheme can be checked by eye in a single view.

That claim is checkable rather than aspirational: tokenizing both samples with
`vscode-textmate` — the engine VS Code itself uses — reaches all 61 scopes the grammar
declares, and neither file produces an `invalid.*` scope except the two lines under
`---- the two deliberate errors ----`, which are there to show that colour.

Some token classes are worth knowing about because they are easy to get wrong:

| construct | scope | why it is not obvious |
|---|---|---|
| `bit3`, `bit2u20` | `storage.type.bit.axiom` | a width suffix, so no keyword table contains it. Bare `bit` is *not* a type — the lexer leaves it as an identifier |
| `Func<int, ptr CliArgs>` | `support.type.func.axiom` | a built-in function type; the `<` `>` are `punctuation.definition.generic`, not comparisons |
| `self` | `variable.language.self.axiom` | not a lexer keyword: the parser writes the receiver's name in when it reads a method's parameter list |
| `2 ** 10` | `keyword.operator.power.axiom` | one token (`TokenKind::StarStar`), so one span rather than two `*` |
| `0..10` | `keyword.operator.range.axiom` | a float rule without `(?!\.)` eats `0.` first and the range operator never appears |

## The VS Code extension

`vscode/` is an extension that consumes the grammar above and adds what a grammar
cannot: diagnostics from `acvm check`, a panel over `acvm ir`, and a keyboard-driven
session against `acvm run --adb`. It has no dependency to install and its own README
covers the keys, the settings and the reason it is not a Debug Adapter.
`vscode/test/run.js` runs the parsers against the real compiler's output.

The one thing that spans both halves is the grammar. VS Code cannot be pointed at a
grammar outside the extension folder, so `vscode/syntaxes/axiom.tmLanguage.json` is a
**copy** of `textmate/axiom.tmLanguage.json`, and a copy is exactly the kind of file that
silently stops matching its source:

```sh
cd editors/vscode
npm run sync-grammar              # rewrite the copy
npm run sync-grammar -- --check   # exit 1 when the copy is stale
```

`npm test` includes the `--check`, so a grammar change that is not propagated fails
there rather than showing up as a stale colour scheme.

## `.axd` files

Declaration files use the same grammar, because they are the same language. They carry two
extra requirements, neither of which is syntax: the file must begin with
`library "name";`, and module resolution prefers `name.axd` over `name.ax`.

The grammar's `fileTypes` lists both extensions, so a host that reads the grammar can
associate `.axd` without being told. That is a local editor decision and not a claim on
the extension: `.axd` belongs to ASP.NET in the wider world, which is why
`linguist/axiom.yml` submits `.ax` alone for now and explains the collision.

## On GitHub

`.gitattributes` maps `.ax` and `.axd` to the language `Axiom`, so the repository page's
language bar reports it instead of classifying the files as "Other".

That mapping does not, on its own, produce colours in GitHub's code view. The highlighter
uses whatever grammar GitHub has associated with the language, and a language absent from
its database has none. `linguist/axiom.yml` is the definition to submit to
[github/linguist](https://github.com/github-linguist/linguist) to close that gap; its
comments explain each field and what to expect before and after the merge.

The one field that must stay in step is `tm_scope`, which has to equal the grammar's
`scopeName`. The check below enforces that pair, because a mismatch registers the language
with no highlighting at all — which looks worse than not being registered.

## Keeping it honest

The grammar is a *derived* artifact: when the compiler gains a keyword, nothing about the
grammar breaks. It simply stops highlighting that word, silently. That had already
happened twice — `union` and `module` were both accepted by the compiler and unhighlighted
here, and `module` was stale within an hour of being added.

`tests/check_grammar_keywords.py` closes that gap. It reads three tables out of the
compiler and requires every entry to be covered by some rule of the grammar:

```
python tests/check_grammar_keywords.py
```

| table | read from | what it caught when it was added |
|---|---|---|
| keywords | the lexer's keyword table | nothing — this half already existed |
| builtins | `src/Sema/Builtin.cpp` | eleven, including `tryAlloc`, `parallelFor`, `argCount`, `log_e` and `sortInts` |
| type names + suffix forms | `kTypeNames` and the width grammar in `Lexer.cpp` | `bit3`/`bit2u20`, which had never been styled |

It runs as part of `ctest`, so a word added to the compiler without a matching grammar
rule fails the build's test step rather than going unnoticed.

The tables are read from the compiler rather than kept as a copy here, because a copy is
the thing that drifts. Coverage is tested the way an editor tests it — the word is offered
to each rule's regex on its own — for anything that stands alone. Keywords whose rule
also consumes the name they introduce (`function`, `struct`, `union`, `enum`, `variant`,
`private`, `event`, `process`, `unsigned`) cannot answer a standalone probe, so for those
the question is the weaker one: is the word named anywhere in a rule at all.

### Two failures in the other direction

A derived artifact can be wrong without being *behind*: it can colour legal code as an
error. Two rules did, and both were found by tokenizing every `.ax` file in the tree
rather than by reading the grammar:

- `invalid.illegal.raw-escape.axiom` called every backslash inside `r"..."` invalid. A raw
  string has no escape sequences at all, so `r"a\nb"` is four characters of content and
  nothing in it is an error. The rule marked this directory's own sample as broken.
- `invalid.illegal.numeric-suffix.axiom` was meant to catch `100i8x`. It also matched
  `1664525u32`, because `\d+` could hand a digit back to the trailing `[A-Za-z0-9_]+` —
  146 false errors across the tree, on ordinary suffixed literals. It now mirrors
  `boundaryAfterSuffix`: hex and binary admit only `i`/`u` suffixes (`f` and `d` are hex
  digits), and the junk must begin with a letter or underscore.

The reverse check — a word the grammar highlights that the compiler no longer has — is
not automated, because a grammar may legitimately name a library function as well as a
builtin. When this was last audited it found one: `stringToHeapBuffer`, highlighted as a
memory builtin and present nowhere in the tree.

