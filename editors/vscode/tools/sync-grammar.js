#!/usr/bin/env node
// Copies the one grammar into the extension, or checks that the copy is current.
//
// The grammar lives at editors/textmate/axiom.tmLanguage.json because it is not a
// VS Code artifact -- it is the TextMate grammar, and VS Code is one of the hosts
// that reads it. A packaged extension cannot reach outside its own directory, so
// packaging needs a copy, and a copy is exactly the thing that drifts. Hence this
// script and `--check`, which the test runner calls.
//
//   node tools/sync-grammar.js            rewrite the copy
//   node tools/sync-grammar.js --check    fail when the copy is stale
'use strict';

const fs = require('fs');
const path = require('path');

const here = __dirname;
const source = path.resolve(here, '..', '..', 'textmate', 'axiom.tmLanguage.json');
const target = path.resolve(here, '..', 'syntaxes', 'axiom.tmLanguage.json');

const check = process.argv.includes('--check');

if (!fs.existsSync(source)) {
    console.error(`grammar not found: ${source}`);
    process.exit(2);
}

const wanted = fs.readFileSync(source, 'utf8');
const current = fs.existsSync(target) ? fs.readFileSync(target, 'utf8') : null;

if (check) {
    if (current === wanted) {
        console.log(`syntaxes/axiom.tmLanguage.json matches ${path.relative(path.resolve(here, '..', '..', '..'), source)}`);
        process.exit(0);
    }
    console.error(
        'syntaxes/axiom.tmLanguage.json is not what editors/textmate/axiom.tmLanguage.json says.\n' +
        'Run: node tools/sync-grammar.js'
    );
    process.exit(1);
}

fs.mkdirSync(path.dirname(target), { recursive: true });
fs.writeFileSync(target, wanted);
console.log(`wrote ${path.relative(process.cwd(), target)} (${wanted.length} bytes)`);
