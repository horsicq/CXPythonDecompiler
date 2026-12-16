/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* CXPythonDecompiler model shared by the console, terminal and native
 * frontends. No UI code: open an input (a .pyc file, a bare marshal blob, a
 * directory of .pyc files or a Python archive), list its units and their
 * code objects, decompile a unit, disassemble a code object and describe its
 * fields. No input code is ever executed. */
#ifndef CXPYTHONDECOMPILER_CORE_H
#define CXPYTHONDECOMPILER_CORE_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CXPYTHONDECOMPILER_VERSION
#define CXPYTHONDECOMPILER_VERSION "0.1.0"
#endif

typedef enum cxpd_status {
    CXPD_OK = 0,
    CXPD_INPUT_ERROR,  /* missing, unreadable or unrecognized input */
    CXPD_NO_MEMORY,
    CXPD_LIMIT,        /* a size or count cap was reached */
    CXPD_INVALID       /* bad argument */
} cxpd_status;

typedef enum cxpd_input_kind {
    CXPD_INPUT_PYC = 0,  /* one .pyc file */
    CXPD_INPUT_MARSHAL,  /* one bare marshal code blob (explicit magic) */
    CXPD_INPUT_DIRECTORY,/* .pyc files below a folder */
    CXPD_INPUT_ARCHIVE   /* ZIP/egg/wheel, PYZ or PyInstaller CArchive */
} cxpd_input_kind;

/* Decompile outcome of a unit, from the library's own marking. */
typedef enum cxpd_outcome {
    CXPD_OUTCOME_PENDING = 0, /* not decompiled yet */
    CXPD_OUTCOME_PROVEN,      /* complete, every code object structured */
    CXPD_OUTCOME_FALLBACK,    /* source returned, some objects marked fallback/failed */
    CXPD_OUTCOME_FAILED       /* no source */
} cxpd_outcome;

/* Growable UTF-8 text with checked allocations. */
typedef struct cxpd_text {
    char *data;
    size_t size, capacity;
    int failed; /* an allocation failed; data holds what fit */
} cxpd_text;
void cxpd_text_init(cxpd_text *text);
void cxpd_text_free(cxpd_text *text);
int cxpd_text_append(cxpd_text *text, const char *bytes, size_t size);
int cxpd_text_puts(cxpd_text *text, const char *string);
int cxpd_text_printf(cxpd_text *text, const char *format, ...);
int cxpd_text_vprintf(cxpd_text *text, const char *format, va_list args);
/* JSON string literal (quotes, escapes, invalid UTF-8 as \u00NN). */
int cxpd_text_json(cxpd_text *text, const char *string);

#define CXPD_NO_PARENT ((size_t)-1)
#define CXPD_UNKNOWN 0xFFFFFFFFu

typedef struct cxpd_code {
    size_t index;   /* walk order, as dis prints them; 0 is the module */
    size_t parent;  /* CXPD_NO_PARENT for the module */
    size_t depth;
    char *name;     /* co_name */
    char *qualname; /* co_qualname, or rebuilt as CPython does before 3.11 */
    int32_t first_line;
    uint32_t flags;          /* co_flags, CXPD_UNKNOWN when not read */
    uint32_t object_offset;  /* code object in the unit's bytes, CXPD_UNKNOWN for archive members */
    uint32_t code_offset;    /* co_code in the unit's bytes, CXPD_UNKNOWN for archive members */
    uint32_t code_size;      /* co_code size, CXPD_UNKNOWN when not known */
    int outcome;             /* xxdecompiler_code_outcome after decompile, -1 before */
    char reason[256];        /* library reason for a fallback/failure */
} cxpd_code;

typedef struct cxpd_header {
    int valid;              /* a .pyc header was parsed */
    uint16_t magic;
    uint32_t release;       /* major << 8 | minor, 0 when unknown */
    uint32_t header_size;
    uint32_t flags;         /* PEP 552 */
    uint32_t mtime;
    uint32_t source_size;
    uint64_t source_hash;
    int hash_based, check_source;
} cxpd_header;

typedef struct cxpd_input cxpd_input;

/* Opens path. magic (the low 16-bit CPython magic, e.g. 3571) selects bare
 * marshal input for a file; 0 detects a .pyc, a directory or an archive. */
cxpd_status cxpd_open(const char *path, uint32_t magic, cxpd_input **out, char *error, size_t error_size);
void cxpd_close(cxpd_input *input);
cxpd_input_kind cxpd_kind(const cxpd_input *input);
const char *cxpd_kind_name(cxpd_input_kind kind);
const char *cxpd_path(const cxpd_input *input);
size_t cxpd_unit_count(const cxpd_input *input);
/* Archive-relative or directory-relative unit name; the file name for one file. */
const char *cxpd_unit_name(const cxpd_input *input, size_t unit);
/* Bytes of the unit when they are read (files); 0 for archive members. */
uint64_t cxpd_unit_size(const cxpd_input *input, size_t unit);

/* Reads and parses the unit (code objects, header). Idempotent. Archive
 * members have no byte access through the library: their code objects come
 * from the library's disassembly listing (see README, library gaps). */
cxpd_status cxpd_unit_load(cxpd_input *input, size_t unit, char *error, size_t error_size);
int cxpd_unit_loaded(const cxpd_input *input, size_t unit);
/* Load error text of a unit that failed to load, "" otherwise. */
const char *cxpd_unit_error(const cxpd_input *input, size_t unit);
const cxpd_header *cxpd_unit_header(const cxpd_input *input, size_t unit);
/* Python release of the unit (major << 8 | minor), 0 when unknown. */
uint32_t cxpd_unit_release(const cxpd_input *input, size_t unit);
uint32_t cxpd_unit_magic(const cxpd_input *input, size_t unit);
int cxpd_unit_has_bytes(const cxpd_input *input, size_t unit);
size_t cxpd_code_count(const cxpd_input *input, size_t unit);
const cxpd_code *cxpd_code_at(const cxpd_input *input, size_t unit, size_t code);
/* First code object whose qualname (or, failing that, name) equals text;
 * SIZE_MAX when none. */
size_t cxpd_find_code(const cxpd_input *input, size_t unit, const char *text);

/* Decompiles the unit once (structured source, library fallbacks kept as
 * the library marks them). lines adds the library's line metadata comments
 * (only before the first decompile of the unit). */
cxpd_status cxpd_unit_decompile(cxpd_input *input, size_t unit, int lines);
cxpd_outcome cxpd_unit_outcome(const cxpd_input *input, size_t unit);
const char *cxpd_outcome_name(cxpd_outcome outcome);
/* Source bytes (NUL-terminated), NULL without source. */
const char *cxpd_unit_source(const cxpd_input *input, size_t unit, size_t *size);
/* Library diagnostic of a failed unit, "" otherwise. */
const char *cxpd_unit_diagnostic(const cxpd_input *input, size_t unit);
void cxpd_unit_counts(const cxpd_input *input, size_t unit, size_t *structured, size_t *fallback, size_t *failed);
/* Drops the decompiled source of a unit (the next decompile repeats it). */
void cxpd_unit_forget(cxpd_input *input, size_t unit);

/* dis-style listing of one code object (code SIZE_MAX: every code object
 * of the unit, each under a "Disassembly of ..." heading). Archive members
 * show the library's own disassembly listing. */
cxpd_status cxpd_disassemble(cxpd_input *input, size_t unit, size_t code, cxpd_text *out);
/* Header and code-object fields as "field\tvalue" lines (code SIZE_MAX:
 * unit/header fields only). */
cxpd_status cxpd_describe(cxpd_input *input, size_t unit, size_t code, cxpd_text *out);
/* Zero-based line of the source where the code object's definition starts,
 * -1 when it cannot be found (module: 0). The unit must be decompiled. */
long cxpd_source_line(const cxpd_input *input, size_t unit, size_t code);
/* Zero-based line of the decompiled source for an original source line of
 * a code object, -1 when unknown. An approximation: xxdecompiler gives no
 * line map of its output, so the line is placed by its distance from the
 * nearest definition (the object's or one nested in it) whose original first
 * line is known, inside the object's definition block. */
long cxpd_source_line_of_original(const cxpd_input *input, size_t unit, size_t code, uint32_t line);

/* Writes the decompiled source of unit to <directory>/<relative>.py, keeping
 * directory/archive relative paths (unsafe names are refused, unusual bytes
 * percent-encoded). written receives the relative path written. */
cxpd_status cxpd_write_source(cxpd_input *input, size_t unit, const char *directory, char *written, size_t written_size,
                              char *error, size_t error_size);
/* Forgets the paths written so far (collision checks start again). */
void cxpd_write_reset(cxpd_input *input);
/* Writes text to path (creating parent folders). */
cxpd_status cxpd_write_file(const char *path, const char *data, size_t size);

/* ------------------------------------------------------------ symbols
 * Symbols and line tables of a .pyc unit come from the xxsymbols query API
 * (its CPython .pyc provider): one symbol per code object (qualname, the
 * bytecode's file offset and size), line rows from co_positions/co_lines.
 * Addresses are file offsets of bytecode in the unit's bytes, the same as
 * cxpd_code.code_offset. Units without .pyc bytes (archive members, bare
 * marshal blobs) have no symbols. */
typedef enum cxpd_sym_status {
    CXPD_SYM_OK = 0,
    CXPD_SYM_NOT_AVAILABLE, /* no .pyc bytes for this unit (archive member, bare marshal) */
    CXPD_SYM_NOT_FOUND,     /* xxsymbols: no answer (address, line or name not covered) */
    CXPD_SYM_BAD_FORMAT,    /* xxsymbols: recognized .pyc whose marshal data does not parse */
    CXPD_SYM_UNSUPPORTED,   /* xxsymbols: unsupported code-object layout */
    CXPD_SYM_LIMIT,         /* xxsymbols: record or input limit reached */
    CXPD_SYM_NO_MEMORY,
    CXPD_SYM_ERROR          /* any other xxsymbols status (named in the error text) */
} cxpd_sym_status;
const char *cxpd_sym_status_name(cxpd_sym_status status);

typedef struct cxpd_symbol {
    const char *qualname; /* co_qualname (3.11+) or the compiler's qualified name */
    const char *name;     /* co_name */
    const char *file;     /* co_filename of its line rows ("" when unknown) */
    uint64_t address;     /* file offset of co_code in the unit */
    uint64_t size;        /* len(co_code) */
    int32_t first_line;   /* co_firstlineno of the code object, -1 when unknown */
    size_t line_rows;     /* xxsymbols line rows inside [address, address + size) */
    size_t code;          /* the cxpd_code with the same bytecode offset, SIZE_MAX none */
} cxpd_symbol;

typedef struct cxpd_line {
    uint64_t start, end;  /* file offsets, half-open */
    uint32_t line, line_end, column, column_end; /* 1-based; 0 unknown (columns before 3.11) */
    int statement;        /* the row starts a new line of its code object */
    const char *file;     /* borrowed from the unit's symbols */
    size_t symbol;        /* symbol covering start, SIZE_MAX none */
} cxpd_line;

/* Opens the unit's bytes as an xxsymbols module once (loads the unit). The
 * error text names the xxsymbols status. */
cxpd_sym_status cxpd_symbols_load(cxpd_input *input, size_t unit, char *error, size_t error_size);
/* Load error of the unit's symbols, "" when loaded or not tried. */
const char *cxpd_symbols_error(const cxpd_input *input, size_t unit);
size_t cxpd_symbol_count(const cxpd_input *input, size_t unit);
const cxpd_symbol *cxpd_symbol_at(const cxpd_input *input, size_t unit, size_t symbol);
/* Symbol of a code object (same bytecode offset), SIZE_MAX none. */
size_t cxpd_symbol_for_code(const cxpd_input *input, size_t unit, size_t code);
/* Function (code object) containing a file offset. */
cxpd_sym_status cxpd_symbol_at_address(cxpd_input *input, size_t unit, uint64_t address, size_t *symbol);
/* Line row containing a file offset (NOT_FOUND: an instruction without a line). */
cxpd_sym_status cxpd_addr_to_line(cxpd_input *input, size_t unit, uint64_t address, cxpd_line *line);
/* Line rows of one symbol (SIZE_MAX: of the unit) in walk order; free with free(). */
cxpd_sym_status cxpd_symbol_lines(cxpd_input *input, size_t unit, size_t symbol, cxpd_line **lines, size_t *count);
/* Rows of a source line of the unit's module file; free with free(). */
cxpd_sym_status cxpd_line_to_addrs(cxpd_input *input, size_t unit, uint32_t line, cxpd_line **lines, size_t *count);

/* cxpd_disassemble plus, for every line it appended, the file offset of the
 * instruction on that line (UINT64_MAX for headings, labels and tables);
 * free *addresses with free(). Archive members get no addresses. */
cxpd_status cxpd_disassemble_map(cxpd_input *input, size_t unit, size_t code, cxpd_text *out, uint64_t **addresses, size_t *lines);

/* Python release text "3.13" or "?" for release 0. buffer >= 16. */
const char *cxpd_release_text(uint32_t release, char *buffer, size_t size);

#ifdef __cplusplus
}
#endif
#endif
