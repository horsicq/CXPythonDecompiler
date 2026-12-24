# CXPythonDecompiler

Decompiles Python bytecode (`.pyc`) back to source. One core, three programs:

| Program | What it is |
|---|---|
| `cxpythondecompiler` | console |
| `cxpythondecompiler-gui` | desktop viewer |
| `cxpythondecompiler-tui` | the same viewer in a terminal |

Input code is never executed. Every code object is either **proven** (recovered
source) or kept as a clearly marked **fallback**; a fallback is never shown as
recovered source.

## Inputs

- a `.pyc` / `.pyo` file - CPython 2.7 and 3.6-3.14 (3.10-3.13 are tested);
- a folder of `.pyc` files (searched recursively);
- a Python archive: ZIP, egg, wheel, PYZ, PyInstaller executable;
- a bare marshal blob with `--magic N` (e.g. 3571 for Python 3.13).

## Console

```
cxpythondecompiler [OPTIONS] INPUT...
```

| Option | Does |
|---|---|
| *(none)* | print the decompiled source |
| `-o DIR` | write `.py` files to DIR, keeping folder/archive paths |
| `--list` | list the code objects |
| `--disasm[=NAME]` | disassembly (all, or one code object) |
| `--info[=NAME]` | header and code-object details |
| `--symbols` | symbol table: address range, size, name, file:line |
| `--lines[=NAME]` | line table: address range -> line:column |
| `--addr2line OFFSET...` | file offset -> function and source line |
| `--line2addr LINE...` | source line -> address ranges |
| `--line-comments` | add original line numbers as comments to the source |
| `--json` | JSON output for `--list`, `--info`, `--symbols`, `--lines` |
| `--table` | Markdown tables for `--list`, `--info`, `--symbols`, `--lines`: a `###` heading per unit (per code object for `--lines`), a header row, a `\|---\|---:\|` row, one row per item and `Rows: N` |
| `--plain` | the space-aligned listings (the default; scripts parse them) |
| `--magic N` | treat the input as a bare marshal blob |
| `-q` | only report units that are not proven |

NAME is a name as `--list` shows it, e.g. `Shape.area` or `outer.<locals>.inner`.

Examples:

```
cxpythondecompiler module.pyc                 # source to the screen
cxpythondecompiler -o out app.exe             # every module of a PyInstaller app
cxpythondecompiler --disasm=main module.pyc   # disassembly of main()
cxpythondecompiler --addr2line 0x64 module.pyc
```

Each unit gets a status line on stderr: `proven`, `fallback` or `failed`.

| Exit code | Meaning |
|---|---|
| 0 | everything proven |
| 1 | partial: fallbacks, failed units, or a lookup not found |
| 2 | wrong command line |
| 3 | input cannot be read, or NAME not found |

## Viewer

```
cxpythondecompiler-gui [INPUT]
cxpythondecompiler-tui [INPUT]
```

A tree of files and code objects on the left; four tabs on the right:

- **Source** - highlighted Python with line numbers. Selecting a function marks
  its lines; fallback blocks are marked orange.
- **Disassembly** - moving the cursor marks the matching line in Source.
- **Info** - header and code-object fields.
- **Symbols** - click a row to jump to that function.

| Key | Action |
|---|---|
| Alt+1..4 | switch tab |
| Ctrl+F, F3 | find, find next |
| Ctrl+Shift+C | copy selection (or the whole view) |
| Ctrl+L | copy current line |
| Ctrl+S | save source |
| Ctrl+Shift+S | save all to a folder |
| F5 | reload |
| Ctrl+Q | quit |

Files open by drag and drop, the File menu or the path box. Big folders and
archives open at once; each unit is decompiled when you select it.

## Build

```
cmake --preset windows-msvc-x64
cmake --build --preset windows-msvc-x64
ctest --preset windows-msvc-x64
```

or `build.bat test` in `F:\ownCloud_build\CXPythonDecompiler`.
Uses xxdecompiler, xxbyte, xxfclib, xxsymbols and xxwidgets from `../_mylibs`
(in a Git checkout: `git submodule update --init` first).
Options `CXPYTHONDECOMPILER_BUILD_CONSOLE`, `_GUI`, `_TUI` (all ON).

## Tests

`ctest` runs the core, console and GUI tests on real compiled files for Python
3.10-3.13, and checks line tables against CPython's own `co_positions()`.
`private_tests/tables.py` checks every `--table` listing against `--json` (row
counts, cells, exit codes) and runs damaged copies.
`private_tests/gui.py GUI FIXTURES WORK --all` smoke-tests every fixture file.
`private_tests/gui_elements.py GUI FIXTURES WORK [STEP...]` (Windows) uses every
control, menu item, shortcut and dialog of the GUI from outside, in a private
window station, and fails when the GUI has an element that no step uses.
The TUI has no automated test on Windows (it needs a real console).

## Known limits

- Archive members: no symbols, offsets or line tables (the library does not
  expose member bytes).
- Encrypted PyInstaller archives are not supported.
- The Source marker for a disassembly line is approximate where the
  decompiler reorders code.
- Two code objects that share one bytecode object get one symbol.

## License

MIT, see [LICENSE](LICENSE).
