'use strict';

// The bytecode panel.
//
// `acvm ir` prints a flat listing, which is the right shape for a terminal and the
// wrong shape for a reader: the source position sits in the middle of the line, so
// the one thing you want to do with it -- go to that line -- cannot be done. This
// turns the same listing into rows whose position is a link, and keeps the address
// and the mnemonic in fixed columns so a diff between two levels is readable.
//
// No `vscode` import: the HTML is a pure function of the file name, the parsed
// module and two toggles, which is what makes it testable.

const { isFromFile } = require('./parse');

/** HTML-escape. Everything that comes from source text goes through this. */
function escapeHtml(text) {
    return String(text)
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;');
}

const LEVELS = ['-O0', '-O1', '-O2', '-O3', '-O4'];

//  The disassembler prints a string constant's bytes literally, so an operand
//  can contain a carriage return: `CONST_STR    "<CR>"`. Rendered as HTML that
//  is a space, which reads as an empty string and is simply wrong. Control
//  characters are shown as escapes here, the way a compiler prints them.
function visible(text) {
    return escapeHtml(text).replace(
        /[\u0000-\u001f\u007f]/g,
        (ch) => '\\x' + ch.charCodeAt(0).toString(16).padStart(2, '0')
    );
}

/**
 * @param {object} state
 * @param {string} state.basename       the file the panel was opened on
 * @param {string} state.filePath       its full path, for the title
 * @param {string} state.level          one of LEVELS
 * @param {boolean} state.showAll       include library and generated functions
 * @param {number} state.cursorLine     1-based line the editor was on
 * @param {object} state.module         the result of parseIr
 * @param {string} state.nonce          CSP nonce for the one inline script
 * @param {string} state.cspSource      webview.cspSource
 * @param {string} state.error          a compiler error to show instead of a listing
 */
function render(state) {
    const { basename, level, showAll, cursorLine, module, nonce, cspSource, error } = state;

    const options = LEVELS.map(
        (value) =>
            `<option value="${value}"${value === level ? ' selected' : ''}>${value}</option>`
    ).join('');

    const body = error
        ? `<p class="error">${escapeHtml(error)}</p>`
        : renderFunctions(module, basename, showAll, cursorLine);

    const counts = error
        ? ''
        : `<span class="count">${shownFunctionCount(module, basename, showAll)} of ${
              module.functions.length
          } function(s)</span>`;

    return `<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta http-equiv="Content-Security-Policy"
      content="default-src 'none'; style-src 'nonce-${nonce}'; script-src 'nonce-${nonce}';">
<title>Axiom Bytecode</title>
<style nonce="${nonce}">
  body {
    font-family: var(--vscode-font-family);
    font-size: var(--vscode-font-size);
    color: var(--vscode-editor-foreground);
    background: var(--vscode-editor-background);
    padding: 0 12px 24px 12px;
  }
  header {
    position: sticky;
    top: 0;
    z-index: 1;
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 12px;
    padding: 10px 0;
    background: var(--vscode-editor-background);
    border-bottom: 1px solid var(--vscode-editorGroup-border);
  }
  header .file { font-family: var(--vscode-editor-font-family); font-weight: 600; }
  header label { color: var(--vscode-descriptionForeground); display: inline-flex; align-items: center; gap: 5px; }
  header select, header button {
    color: var(--vscode-dropdown-foreground);
    background: var(--vscode-dropdown-background);
    border: 1px solid var(--vscode-dropdown-border, var(--vscode-editorGroup-border));
    border-radius: 2px;
    padding: 2px 4px;
    font-family: inherit;
    font-size: inherit;
  }
  header button { background: var(--vscode-button-secondaryBackground, var(--vscode-dropdown-background));
                  color: var(--vscode-button-secondaryForeground, var(--vscode-dropdown-foreground)); cursor: pointer; }
  .count { color: var(--vscode-descriptionForeground); margin-left: auto; }
  details { border-bottom: 1px solid var(--vscode-editorGroup-border); }
  summary {
    cursor: pointer;
    padding: 6px 2px;
    font-family: var(--vscode-editor-font-family);
    list-style-position: outside;
  }
  summary::marker { color: var(--vscode-descriptionForeground); }
  summary .sig { color: var(--vscode-symbolIcon-functionForeground, var(--vscode-editor-foreground)); }
  summary .meta { color: var(--vscode-descriptionForeground); font-size: 0.92em; }
  summary .generated { color: var(--vscode-descriptionForeground); font-style: italic; }
  table { border-collapse: collapse; width: 100%; font-family: var(--vscode-editor-font-family);
          font-size: var(--vscode-editor-font-size); margin-bottom: 6px; }
  td { padding: 0 8px; vertical-align: top; white-space: pre; }
  tr:hover td { background: var(--vscode-list-hoverBackground); }
  tr.current td { background: var(--vscode-editor-findMatchHighlightBackground); }
  td.addr { color: var(--vscode-descriptionForeground); text-align: right; width: 1%; user-select: text; }
  td.src { width: 1%; }
  td.src button {
    font: inherit; color: var(--vscode-textLink-foreground); background: none;
    border: none; padding: 0; cursor: pointer; text-decoration: none;
  }
  td.src button:hover { text-decoration: underline; }
  td.op { color: var(--vscode-symbolIcon-keywordForeground, var(--vscode-editor-foreground)); }
  td.ops { color: var(--vscode-editor-foreground); opacity: 0.86; }
  td.none { color: var(--vscode-descriptionForeground); }
  .error { color: var(--vscode-errorForeground); white-space: pre-wrap;
           font-family: var(--vscode-editor-font-family); }
</style>
</head>
<body>
<header>
  <span class="file">${escapeHtml(basename)}</span>
  <label>Level <select id="level">${options}</select></label>
  <label><input type="checkbox" id="all"${showAll ? ' checked' : ''}> include library and generated code</label>
  ${counts}
</header>
${body}
<script nonce="${nonce}">
  const vscode = acquireVsCodeApi();
  document.getElementById('level').addEventListener('change', (e) =>
    vscode.postMessage({ type: 'level', level: e.target.value }));
  document.getElementById('all').addEventListener('change', (e) =>
    vscode.postMessage({ type: 'showAll', showAll: e.target.checked }));
  for (const row of document.querySelectorAll('tr[data-line]')) {
    row.addEventListener('click', () =>
      vscode.postMessage({ type: 'reveal', line: Number(row.dataset.line) }));
  }
</script>
</body>
</html>`;
}

function shownFunctionCount(module, basename, showAll) {
    return showAll ? module.functions.length : module.functions.filter((fn) => isFromFile(fn, basename)).length;
}

function renderFunctions(module, basename, showAll, cursorLine) {
    const shown = showAll ? module.functions : module.functions.filter((fn) => isFromFile(fn, basename));
    if (shown.length === 0) {
        return '<p class="none">No function carries instructions from this file. ' +
            'Tick the box above to see the whole module.</p>';
    }

    // Open the function that contains the line the editor was on, and no other.
    // Opening all of them turns a 200-function module into a wall.
    let opened = false;

    return shown
        .map((fn) => {
            const contains = fn.code.some(
                (instruction) => instruction.file === basename && instruction.line === cursorLine
            );
            const open = contains && !opened;
            if (open) {
                opened = true;
            }
            const signature = `${escapeHtml(fn.name)}<span class="meta"> (args=${fn.args}, frame=${fn.frame}, ${fn.code.length} instruction(s))</span>`;
            const generated = fn.synthetic
                ? ' <span class="generated">compiler-generated</span>'
                : '';

            const rows = fn.code
                .map((instruction) => {
                    const current = instruction.file === basename && instruction.line === cursorLine;
                    const source =
                        instruction.file === null
                            ? '<td class="src none">-</td>'
                            : `<td class="src"><button title="${escapeHtml(
                                  instruction.file
                              )}">${instruction.line}</button></td>`;
                    const lineAttr =
                        instruction.file === basename ? ` data-line="${instruction.line}"` : '';
                    return `<tr${lineAttr}${current ? ' class="current"' : ''}><td class="addr">${String(
                        instruction.ip
                    ).padStart(4, '0')}</td>${source}<td class="op">${escapeHtml(
                        instruction.op
                    )}</td><td class="ops">${visible(instruction.operands)}</td></tr>`;
                })
                .join('');

            return `<details${open ? ' open' : ''}><summary><span class="sig">${signature}</span>${generated}</summary>` +
                (rows === '' ? '<p class="none">no instructions</p>' : `<table>${rows}</table>`) +
                `</details>`;
        })
        .join('\n');
}

module.exports = { render, escapeHtml, visible, LEVELS };
