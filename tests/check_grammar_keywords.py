#!/usr/bin/env python3
"""Fail when the TextMate grammar does not know every word the compiler accepts.

Why this exists: a syntax definition is a derived artifact. When the lexer gains a
keyword, nothing about the grammar breaks -- it just stops highlighting it, silently.
That had already happened twice before anyone noticed: `union` and `module` were both
accepted by the compiler and unhighlighted in the grammar, and `module` was added the
same evening and was stale within the hour.

A grammar is also easy to check mechanically, which is exactly why leaving it unchecked
was a poor trade: the check is a set comparison.

Three tables are compared, because they drift independently and only the first was
covered when this file was written:

  * the lexer's keyword table    (src/Lex/Lexer.cpp)
  * the builtin function table   (src/Sema/Builtin.cpp)  -- eleven were missing
  * the built-in type names      (src/Lex/Lexer.cpp)     -- `bit3` was never styled

The word tables are read out of the compiler rather than copied, because a copy is the
thing that drifts. Coverage is tested the way an editor tests it: the word is offered to
each rule's regex on its own, so `alloc0?` covering `alloc` counts and a rule that
happens to mention the letters in some other context does not.

The `scopeName` check is separate and equally load-bearing: it must equal the `tm_scope`
in the language definition that will be submitted to github/linguist. That pairing is the
only link between the language and its grammar -- if they disagree the language is
registered with no highlighting at all, which looks worse than being unregistered.

Usage:

    python tests/check_grammar_keywords.py
    python tests/check_grammar_keywords.py --grammar path --lexer path --builtins path

A non-zero exit code means the grammar is behind the language.
"""

import argparse
import json
import os
import re
import sys

# Keywords the lexer spells differently from the grammar's `match` text on purpose.
# Nothing here yet; the list exists so an exception has an obvious home and does not
# get expressed as a looser comparison.
ALIASES = {}

# Spellings of the *forms* the lexer accepts by pattern rather than by table: a width or
# precision suffix glued to a type keyword (spec §2.3), and a literal suffix on a number.
# These are examples, not a vocabulary -- `int8`, `int127` and `int999` are one form --
# so the list cannot be read out of the source and is kept short enough to audit.
TYPE_SPELLINGS = ["int8", "int127", "float16", "float32", "double16.4", "bit3", "bit2u20"]
LITERAL_SPELLINGS = ["100i8", "200u8", "1.5f32", "1.5d", "0xFF_FF", "0b1010_1010"]


def lexer_keywords(path):
    """Every keyword string in the lexer's keyword table, in source order."""
    source = open(path, encoding="utf-8").read()
    return re.findall(r'\{"([a-z_]+)",\s*TokenKind::Kw', source)


def lexer_type_names(path):
    """The built-in type names, read from `kTypeNames` in the lexer."""
    source = open(path, encoding="utf-8").read()
    try:
        block = source.split("kTypeNames[] = {", 1)[1].split("};", 1)[0]
    except IndexError:
        return []
    return re.findall(r'"([a-z]+)"', block)


def builtin_names(path):
    """Every builtin name in the compiler's builtin table, in source order."""
    source = open(path, encoding="utf-8").read()
    return re.findall(r'\{"(\w+)",\s*Builtin::', source)


def grammar_patterns(path):
    """All `match` regular expressions in the grammar, concatenated."""
    data = json.load(open(path, encoding="utf-8"))
    matches = []

    def walk(node):
        if isinstance(node, dict):
            for key, value in node.items():
                if key == "match" and isinstance(value, str):
                    matches.append(value)
                else:
                    walk(value)
        elif isinstance(node, list):
            for item in node:
                walk(item)

    walk(data)
    return data, matches


def highlighted(word, patterns):
    """Would this word, standing alone, be given a scope by any rule?

    This is the question the editor asks, and it is the right one for a word that
    appears on its own -- every builtin does. Asking it of the regex rather than of the
    pattern text is what makes `alloc0?` count as covering `alloc`: a substring search
    for `alloc` inside `\\b(?:alloc0?|free)\\b` succeeds for the wrong reason, and a
    word-split of the same text produces `alloc0` and fails for the wrong reason.
    """
    for pattern in patterns:
        try:
            if re.search(pattern, word):
                return True
        except re.error:
            # A pattern the real engine accepts and Python does not would otherwise
            # abort the check with a traceback; treat it as not covering the word.
            continue
    return False


def mentioned(word, patterns):
    """Is this word named anywhere in a rule's regex, context or not?

    Some keywords never stand alone. `function`, `struct`, `union`, `enum`, `variant`,
    `private`, `event`, `process` and `unsigned` are all matched by a rule that also
    consumes the name or type they introduce, so a standalone probe says no for a word
    the grammar handles correctly. Splitting each regex into its identifier-like tokens
    answers the weaker question those rules can answer.

    The boundary markers have to go before the split: `\\blibrary\\b` is one token after
    a naive split, because the `b` of `\\b` sits flush against `library` and fuses into
    `blibrary`.
    """
    vocabulary = set()
    for pattern in patterns:
        vocabulary.update(
            token for token in re.split(r"[^A-Za-z0-9_]+", pattern.replace("\\b", " ")) if token
        )
    return word in vocabulary



def check_scope(grammar_path, language_path):
    """The grammar's scopeName must equal the language definition's tm_scope.

    Returns a list of problems. An absent language definition is not a failure: the
    grammar is useful on its own, and the definition is what a submission to
    github/linguist is built from.
    """
    if not os.path.exists(language_path):
        return []

    data = json.load(open(grammar_path, encoding="utf-8"))
    scope = data.get("scopeName")

    # Deliberately not a YAML parser: the only field needed is a single scalar, and adding
    # a dependency for it would make this check refuse to run where PyYAML is absent.
    text = open(language_path, encoding="utf-8").read()
    match = re.search(r"^[ \t]*tm_scope:[ \t]*(\S+)[ \t]*$", text, re.MULTILINE)
    if match is None:
        return [f"{os.path.basename(language_path)}: no tm_scope entry"]

    declared = match.group(1).strip("'\"")
    if declared != scope:
        return [
            f"tm_scope is '{declared}' but the grammar's scopeName is '{scope}'",
            "these must match, or the language is registered with no highlighting",
        ]
    return []


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(here)

    parser = argparse.ArgumentParser()
    parser.add_argument("--lexer", default=os.path.join(root, "src", "Lex", "Lexer.cpp"))
    parser.add_argument(
        "--grammar", default=os.path.join(root, "editors", "textmate", "axiom.tmLanguage.json")
    )
    parser.add_argument(
        "--builtins", default=os.path.join(root, "src", "Sema", "Builtin.cpp")
    )
    args = parser.parse_args()

    for path in (args.lexer, args.grammar, args.builtins):
        if not os.path.exists(path):
            print(f"not found: {path}", file=sys.stderr)
            return 2

    keywords = lexer_keywords(args.lexer)
    builtins = builtin_names(args.builtins)
    type_names = lexer_type_names(args.lexer)
    if not keywords or not builtins or not type_names:
        # A pattern change in either source file would make this silently pass on an
        # empty list, which is worse than failing.
        print("found an empty table -- has its shape changed?", file=sys.stderr)
        return 2

    data, matches = grammar_patterns(args.grammar)

    groups = [
        (
            "keyword",
            keywords,
            "the lexer's keyword table",
            "Add each to a rule in the grammar's `repository`. Group them by role:\n"
            "  declarations -> #typedecl / #keywords\n"
            "  control flow -> #keywords (keyword.control)\n"
            "  literals     -> #constants (constant.language)",
            mentioned,
        ),
        (
            "builtin",
            builtins,
            "src/Sema/Builtin.cpp",
            "Add each to a rule in #builtins, which is split by role: memory, I/O,\n"
            "strings, maths, the native sorts, assert.",
            highlighted,
        ),
        (
            "type name",
            type_names,
            "the lexer's kTypeNames",
            "Add each to #types (storage.type.axiom).",
            highlighted,
        ),
        (
            "type spelling",
            TYPE_SPELLINGS,
            "the width/precision suffix form in Lexer.cpp",
            "Add each to #types -- a width suffix is a type name, not an identifier.",
            highlighted,
        ),
        (
            "literal spelling",
            LITERAL_SPELLINGS,
            "the literal suffix and base forms in Lexer.cpp",
            "Add each to #numbers.",
            highlighted,
        ),
    ]

    failures = 0
    for label, words, source, advice, test in groups:
        missing = [
            word for word in words if not test(ALIASES.get(word, word), matches)
        ]
        if not missing:
            continue
        failures += len(missing)
        print(
            f"grammar is behind the language: {len(missing)} {label}(s) from {source}"
            " not highlighted"
        )
        for word in missing:
            print(f"  {word}")
        print(f"\n{advice}\n")

    if failures:
        return 1

    scope_problems = check_scope(
        args.grammar, os.path.join(root, "editors", "linguist", "axiom.yml")
    )
    if scope_problems:
        print("the language definition and the grammar disagree:", file=sys.stderr)
        for problem in scope_problems:
            print(f"  {problem}", file=sys.stderr)
        return 1

    print(
        f"{os.path.relpath(args.grammar, root)}: {len(keywords)} keywords, "
        f"{len(builtins)} builtins, {len(type_names)} type names and "
        f"{len(TYPE_SPELLINGS) + len(LITERAL_SPELLINGS)} suffix spellings are all "
        f"highlighted ({len(matches)} match rules, scope {data.get('scopeName')})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
