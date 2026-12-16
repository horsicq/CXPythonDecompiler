# CXPythonDecompiler

Python bytecode decompiler with three frontends over one core:

| Program | What it is |
|---|---|
| `cxpythondecompiler` | console: source, `.py` files, listings, JSON |
| `cxpythondecompiler-gui` | native viewer (Win32; GTK/AppKit where xxwidgets has them) |
| `cxpythondecompiler-tui` | the same viewer in a terminal |

No input code is ever executed. Decompiling is done by xxdecompiler, which
proves each code object or keeps it as a marked fallback; CXPythonDecompiler
never presents a fallback as recovered source. Symbols and line tables of a
`.pyc` come from xxsymbols' CPython `.pyc` provider (`XXSYM_SOURCE_PYC`):
one FUNCTION symbol per code object (its qualname), addresses are file
offsets of the bytecode, lines from `co_positions`/`co_lines`.

## Inputs

- a `.pyc` file (CPython 3.10-3.13 are tested; the library knows 2.7, 3.6-3.14);
- a folder of `.pyc` files, searched recursively (up to 4096 files);
- a Python archive: ZIP / egg / wheel, PYZ, PyInstaller CArchive;
- a bare marshal code blob with `--magic N` (N = CPython magic number,
  e.g. 3439 for 3.10, 3495 for 3.11, 3531 for 3.12, 3571 for 3.13).

## Console

```
cxpythondecompiler [OPTIONS] INPUT...
  (default)          decompiled source of every unit to standard output
  -o, --output DIR   write .py files to DIR (folders/archives keep relative paths)
  --list             units and code objects: qualname, first line, bytecode offset/size
  --disasm[=NAME]    dis-style listing of every code object, or of NAME
  --info[=NAME]      magic, Python version, header fields, code-object count;
                     with NAME the fields of that code object
  --symbols          xxsymbols symbol table: address range, size, qualname,
                     file:first line
  --lines[=NAME]     xxsymbols line rows of every code object (or of NAME):
                     address range -> line:column[-end line:end column]
  --addr2line OFFSET...  file offset -> code object+delta, file:line:column
  --line2addr LINE...    original source line -> address ranges
                     (both for one input with one unit; OFFSET decimal or 0x..)
  --json             JSON for --list, --info, --symbols and --lines
  --magic N          bare marshal input
  --line-comments    add original line metadata comments to the source
                     (this was --lines before the xxsymbols options)
  -q, --quiet        no per-unit status lines on standard error
  --help, --version
```

Every decompiled unit gets one status line on standard error: `proven:`,
`fallback:` (some code objects are kept as `# FALLBACK` blocks under a
`# INCOMPLETE Python module` banner) or `failed:`.

Exit codes: 0 every unit proven, 1 partial (fallbacks or failed units; for
the symbol modes: a unit without symbols, an OFFSET or LINE not found),
2 usage error, 3 input error (unreadable input, the `--disasm`/`--info`/
`--lines` NAME is in no unit, `--addr2line`/`--line2addr` on several units).

Symbols exist for `.pyc` units only. Archive members (the library exposes no
member bytes) and bare marshal blobs (xxsymbols reads `.pyc` files) say
`NOT_AVAILABLE`; a damaged `.pyc` reports xxsymbols' own status
(`BAD_FORMAT`, `UNSUPPORTED`, `LIMIT`) instead of an empty table. When two
code objects share one bytecode object (a marshal reference), xxsymbols keeps
one symbol for that address (the first); `--list` still shows both, and the
second one's disassembly keeps xxbyte's line table.

`--info` adds `Symbols N (xxsymbols .pyc provider)` (or the status) to a unit
and `Symbol`, `Symbol range`, `Symbol size`, `Symbol file`, `Symbol line rows`
to a code object. The line numbers in `--disasm` come from xxsymbols' rows
(bare marshal: xxbyte's position table); the output is unchanged.

NAME is a qualified name as `--list` prints it (`outer.<locals>.inner`) or a
plain name. Before 3.11 CPython stores no qualified name; it is rebuilt from
the nesting the way the compiler forms it (`parent.<locals>.name` in
functions and lambdas, `parent.name` in classes and comprehensions, as
xxsymbols and CPython's `compiler_set_qualname` do). `--disasm NAME` takes the next
argument as NAME when it does not start with `-` and is not an existing path;
`--disasm=NAME` is always unambiguous.

The disassembly follows `dis`: line numbers, offsets, argument values, jump
targets, `L1:` labels from 3.13 (`>>` markers before), and the exception
table from 3.11. Archive members are listed with the library's own listing
(see Library gaps).

## Viewer (GUI and TUI)

```
cxpythondecompiler-gui [--magic N] [INPUT]
cxpythondecompiler-tui [--magic N] [INPUT]
```

Left: a tree of units and their nested code objects (filled lazily). Right:
`Source`, `Disassembly`, `Info` and `Symbols` views switched by the tab buttons
(Alt+1/2/3/4).
Source is a read-only xxwidgets code view (`XXWIDGETS_CODEVIEW`) with the
Python highlighter and line numbers, in the GUI and the TUI. Selecting a code
object scrolls the source to its `def`/`class` line, marks the definition's
lines (decorators and the indented body) with a line marker and its first line
with the current marker (lambdas and comprehensions: the enclosing
definition); selecting the module clears those markers and goes to line 1.
`# INCOMPLETE` headers and `# FALLBACK` blocks stay in the text and get their
own marker colors (red header, orange block). Disassembly is a plain code view
(no highlighter, line numbers, monospace); Info is a field/value table.
Symbols is the unit's xxsymbols table (Address, Size, Name, File, First line);
selecting a row selects its code object in the tree and in the Source and
Disassembly views (a unit without symbols shows one row with the reason).
Moving the caret in Disassembly looks the instruction's file offset up with
xxsymbols (addr -> line) and marks the matching line of Source with the
current marker; the status line shows `offset -> file:line:column (object)
-> Source line N`. The Source line is placed from the original line by its
distance to the nearest definition (the object's own or one nested in it)
inside the object's block: xxdecompiler gives no line map of its output, so
this is approximate for code the decompiler reflows.
Selecting a code object also shows its disassembly and fields (argcount, flags, constants, names,
varnames/locals-plus with kinds, line table rows, exception table, and its
xxsymbols symbol record: address range, size, file, line-row count). The status
line shows the Python version and the unit's status: proven, fallback (with
counts and the selected object's reason) or failed. Fallback and failed nodes
are colored.

Open: path box + Open/Folder buttons, File menu, drag and drop (GUI), command
line. Actions: Save source as (Ctrl+S), Save all to a folder (Ctrl+Shift+S),
Copy (Ctrl+Shift+C: the code view's selection, or the whole view when nothing
is selected; Ctrl+C inside the view copies the selection) / Copy line (Ctrl+L:
the caret line), Find in the current view (Ctrl+F, F3: the code view's find,
case-insensitive, from the selection on, wrapping), Reload (F5), About (F1),
Quit (Ctrl+Q).

Units are read and decompiled only when selected or expanded, so big folders
and archives open at once; Save all keeps the window responsive between units.

`--smoke-test INPUT` (with optional `--smoke-find TEXT`, `--smoke-output DIR`)
opens the input in a hidden window, builds every view for the first units'
code objects, checks the Source code view (the Python highlighter, `def`/`class`
styles via `xxwidgets_codeview_style_at`, the markers of a selected code object,
the code view's find, module selection clearing the markers; one
`smoke-codeview:` line), the Symbols view (row count, a row selecting its
code object in the tree) and the Disassembly -> Source linkage (one
`smoke-symbols:` line) and exits; the tests use it.

## Build

For a Git checkout, run `git submodule update --init` before configuring.
The ownCloud source tree uses the adjacent `_mylibs` directory.

```
cmake --preset windows-msvc-x64
cmake --build --preset windows-msvc-x64
ctest --preset windows-msvc-x64
```

or the thin build folder `F:\ownCloud_build\CXPythonDecompiler` (`build.bat test`).
Options: `CXPYTHONDECOMPILER_BUILD_CONSOLE`, `_TUI`, `_GUI` (all ON). Library
locations are cache paths (`XXDECOMPILER_SOURCE_DIR`, `XXDECOMPILER_XXBYTE_SOURCE_DIR`,
`XXDECOMPILER_XXFCLIB_SOURCE_DIR`, `XXWIDGETS_SOURCE_DIR`, `XXSYMBOLS_SOURCE_DIR`).
xxsymbols is added only when no `xxsymbols::xxsymbols` target exists, with
its tests, install and frontends off, `XXSYMBOLS_WITH_PYTHON` ON and
`XXSYMBOLS_WITH_NET` OFF, over the project's own xxfclib and xxbyte targets.

## Tests

`ctest` runs:

- `cxpythondecompiler.core` - core API on the real compiled fixtures of
  xxdecompiler (`tests/python/fixtures/compiled/py310..py313`): open, list,
  qualnames, decompile (proven and fallback), disassembly, info, folder,
  bare marshal, errors, output collisions; xxsymbols symbols of every fixture
  `.pyc` cross-checked with xxbyte's code-object walk (count after dedupe,
  qualnames, names, offsets, sizes, first lines, function at address) and
  addr -> line/column against xxbyte's position table on every entry;
  closure rows, line -> addresses, the disassembly line map, the original ->
  Source line placement, a cut `.pyc` (`BAD_FORMAT`);
- `cxpythondecompiler.help`, `.version`, `.usage`, `.tui.version`;
- `cxpythondecompiler.cli` (`private_tests/cli.py`) - every console option on every
  release, `-o` over each whole release folder, a ZIP built at test time from
  fixture files, a marshal blob cut from a fixture; `--symbols`,
  `--json --symbols`, `--lines`, `--addr2line`, `--line2addr` and their
  errors, and an independent oracle: the running CPython's `co_positions()`
  for the fixtures of its own release against `--lines --json`;
- `cxpythondecompiler.gui` (`private_tests/gui.py`) - `--smoke-test` on each release
  (with the Source code view, Symbols view and Disassembly -> Source linkage
  checks), fallback units (fallback markers), a folder with Save all, a ZIP;
  `private_tests/gui.py GUI FIXTURES WORK --all` also smoke-tests every fixture `.pyc`.

The terminal viewer has no automated test on Windows: it needs a real
console, and the sibling projects (CXStrings) drive their TUI only through a
POSIX pseudo-terminal.

## Library gaps (worked around here)

- xxdecompiler has no accessor for an archive member's bytes, so xxbyte
  cannot walk members: for archive units the code-object tree, first lines and
  bytecode sizes come from the library's own disassembly listing, and the
  header, offsets, constants/names and line/exception tables are not shown.
- Archive members report magic 0 for ZIP members.
- xxdecompiler with only the CPython backend does not compile:
  `xxdecompiler_mode.c` names every family's default decode mode. The build
  adds the other xxbyte decoders (decoders only, no other backends).
- xxsymbols' query module links every native provider (PDB, DWARF, ELF,
  Mach-O, PE unwind), so a `.pyc`-only consumer over xxdecompiler's focused
  xxfclib profile has to add about 30 xxfclib reader sources
  (`CXPYTHONDECOMPILER_XXSYMBOLS_XXFC_SOURCES`, injected through the
  `XXFC_EMUL_WIDGET_SOURCES` hook).
- `xxsym_free` lives in `src/pdb/xxsym_pdb.c` next to the ripper helper that
  calls `xx_format_get_file_type_device` (xxfclib's whole content detector).
  The query API never reaches it with the `.pyc` source mask, so the project
  links a stub (`src/cxpythondecompiler_xxsymbols_shim.c`, added only when the
  xxfclib target lacks the detector) instead of the detector and every
  format it pulls in.
- xxsymbols keeps one symbol per address, so a code object sharing another's
  bytecode (marshal reference) has no symbol or line rows of its own.
- xxdecompiler has no map from its output lines to bytecode, so the
  Disassembly -> Source marker is placed by distance from known definitions.
- xxwidgets has no tab control: tabs are buttons.
- xxwidgets has no worker/progress for long jobs inside a window; units are
  processed lazily and Save all polls the event loop between units.

## License

MIT, see [LICENSE](LICENSE).
