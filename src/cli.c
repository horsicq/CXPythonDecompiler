/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* cxpythondecompiler: the console frontend. Decompiled source to stdout by
 * default, .py files with -o, listings with --list/--disasm/--info. The
 * library's fallback marking is kept in the source and reported per unit on
 * stderr; only units the library proves complete count as proven. */
#include "core.h"
#include "elements.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#else
#include <sys/stat.h>
#endif

#define EXIT_PROVEN 0
#define EXIT_PARTIAL 1
#define EXIT_USAGE 2
#define EXIT_INPUT 3

typedef struct cli_options {
    const char **inputs;
    size_t input_count;
    const char *output;
    const char *disasm_name, *info_name, *lines_name;
    uint32_t magic;
    int list, disasm, info, json, line_comments, quiet;
    int table; /* --table: Markdown tables for --list, --info, --symbols, --lines */
    int symbols, lines, addr2line, line2addr;
    uint64_t *queries; /* --addr2line offsets / --line2addr lines */
    size_t query_count;
    /* elements: listing, info, IL, validation and edits (applied in order) */
    int elements, il, xxbyte_listing, validate;
    const char *element_info;
    struct cli_edit {
        int op;
        const char *key, *value;
    } *edits;
    size_t edit_count;
} cli_options;

enum { EDIT_RENAME = 1, EDIT_RENAME_CHECK, EDIT_SET_TYPE, EDIT_SET_RETURN, EDIT_SET_DEFAULT, EDIT_ADD_PARAM, EDIT_ADD_KWPARAM, EDIT_REMOVE_PARAM };

typedef struct cli_state {
    cli_options *options;
    cxpd_text json;
    size_t json_inputs;
    size_t total_units, printed_units;
    int exit_code;
    int stdout_failed;
    size_t named_found;
    size_t tables; /* --table: headings printed (blank line between tables) */
} cli_state;

static void help(FILE *stream)
{
    fprintf(stream,
            "CXPythonDecompiler %s - Python bytecode decompiler (no input code is executed)\n\n"
            "Usage: cxpythondecompiler [OPTIONS] INPUT...\n\n"
            "INPUT is a .pyc file, a folder of .pyc files (searched recursively), a Python\n"
            "archive (ZIP/egg/wheel, PYZ or PyInstaller CArchive), or with --magic a bare\n"
            "marshal code blob.\n\n"
            "Options:\n"
            "  (default)          decompiled source of every unit to standard output\n"
            "  -o, --output DIR   write .py files to DIR (folders/archives keep relative paths)\n"
            "  --list             units and code objects: qualname, first line, bytecode offset/size\n"
            "  --disasm[=NAME]    dis-style listing of every code object, or of the one whose\n"
            "                     qualname (or name) is NAME; \"--disasm NAME\" works when NAME\n"
            "                     is not an existing path\n"
            "  --info[=NAME]      magic, Python version, header fields, code-object count;\n"
            "                     with NAME the fields of that code object\n"
            "  --symbols          xxsymbols symbols of each .pyc unit: one per code object with its\n"
            "                     bytecode file-offset range, size, qualname and file:first line\n"
            "  --lines[=NAME]     xxsymbols line rows (bytecode offset range -> line:column) of\n"
            "                     every code object, or of the one named NAME\n"
            "  --addr2line OFFSET...  line, column and code object of bytecode file offsets\n"
            "                     (decimal or 0x hex) in one .pyc unit\n"
            "  --line2addr LINE...    bytecode offset ranges of source lines in one .pyc unit\n"
            "  --json             JSON for --list, --info, --symbols and --lines\n"
            "  --table            Markdown tables for --list, --info, --symbols and --lines: a\n"
            "                     heading line, a header row, a |---|---:| row, one row per item\n"
            "                     ('|' escaped as \\|) and a 'Rows: N' line\n"
            "  --plain            space-aligned columns for those listings (the default)\n"
            "  --magic N          bare marshal input with CPython magic N (e.g. 3571 for 3.13)\n"
            "  --line-comments    add the decompiler's original line metadata comments to the\n"
            "                     source (formerly --lines)\n"
            "  -q, --quiet        no per-unit status lines on standard error\n"
            "\nElements (every name of the decompiled source has a stable GUID; KEY is a GUID\n"
            "or a path such as outer.inner.x as --elements shows it; one unit only for edits):\n"
            "  --elements         every element: GUID, kind, path, references, line (--json)\n"
            "  --element-info KEY kind, scope, flags, type, references of one element (--json)\n"
            "  --il               the xxdecompiler intermediate language of each unit\n"
            "  --xxbyte           xxbyte's own listing of each .pyc (xxbyte_disasm_file)\n"
            "  --validate         self-check of each unit's element model (exit 1 on problems)\n"
            "  --rename KEY NEW   rename an element and all its references (checked, verified)\n"
            "  --rename-check KEY NEW   only report whether the rename is possible\n"
            "  --set-type KEY TYPE      annotation of a parameter or variable, return type of a\n"
            "                     function (\"\" removes it)\n"
            "  --set-return KEY TYPE    return annotation of a function\n"
            "  --set-default KEY VALUE  default of a parameter (\"\" removes it)\n"
            "  --add-param FUNC SPEC    add a parameter; SPEC is name[:type][=default]\n"
            "  --add-kwparam FUNC SPEC  add a keyword-only parameter\n"
            "  --remove-param KEY       remove an unused parameter\n"
            "  After edits the edited source is printed (or written with -o).\n"
            "  --help, --version\n\n"
            "Code objects the decompiler cannot prove are kept as marked fallbacks (comments\n"
            "starting with \"# INCOMPLETE\" / \"# FALLBACK\"); they are never shown as recovered\n"
            "source.\n\n"
            "Symbols and line rows come from the xxsymbols .pyc provider; addresses are file\n"
            "offsets of bytecode in the .pyc. Archive members and bare marshal blobs have none.\n\n"
            "Exit codes: 0 every unit proven, 1 partial (fallbacks, failed units, units or\n"
            "            queries without symbols or lines),\n"
            "            2 usage error, 3 input error (unreadable input, NAME not found).\n",
            CXPYTHONDECOMPILER_VERSION);
}

static int path_exists(const char *path)
{
#ifdef _WIN32
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *wide;
    int exists;
    if (count <= 0) return 0;
    wide = (wchar_t *)malloc((size_t)count * sizeof(wchar_t));
    if (!wide) return 0;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count);
    exists = GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
    free(wide);
    return exists;
#else
    struct stat st;
    return stat(path, &st) == 0;
#endif
}

static int parse_number(const char *text, uint32_t *value)
{
    char *end = NULL;
    unsigned long number;
    if (!text || !*text) return 0;
    number = strtoul(text, &end, 0);
    if (!end || *end || number > 0xFFFFu || !number) return 0;
    *value = (uint32_t)number;
    return 1;
}

/* A --addr2line offset (decimal or 0x hex) or a --line2addr line (1..). */
static int parse_query(const char *text, int line, uint64_t *value)
{
    char *end = NULL;
    unsigned long long number;
    if (!text || !*text || *text == '-' || *text == '+') return 0;
    number = strtoull(text, &end, 0);
    if (!end || *end) return 0;
    if (line && (!number || number > 0xFFFFFFFFull)) return 0;
    *value = (uint64_t)number;
    return 1;
}

/* 0 run, 1 done (help/version), -1 usage error */
static int parse(int argc, char **argv, cli_options *options)
{
    int i, positional = 0;
    memset(options, 0, sizeof(*options));
    options->inputs = (const char **)calloc((size_t)(argc > 0 ? argc : 1), sizeof(char *));
    options->queries = (uint64_t *)calloc((size_t)(argc > 0 ? argc : 1), sizeof(uint64_t));
    options->edits = (struct cli_edit *)calloc((size_t)(argc > 0 ? argc : 1), sizeof(struct cli_edit));
    if (!options->inputs || !options->queries || !options->edits) {
        fputs("cxpythondecompiler: out of memory\n", stderr);
        return -1;
    }
    for (i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (positional || arg[0] != '-' || !arg[1]) {
            options->inputs[options->input_count++] = arg;
            continue;
        }
        if (!strcmp(arg, "--")) positional = 1;
        else if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
            help(stdout);
            return 1;
        } else if (!strcmp(arg, "--version")) {
            printf("cxpythondecompiler %s\n", CXPYTHONDECOMPILER_VERSION);
            return 1;
        } else if (!strcmp(arg, "-o") || !strcmp(arg, "--output")) {
            if (++i >= argc) goto missing;
            options->output = argv[i];
        } else if (!strncmp(arg, "--output=", 9)) options->output = arg + 9;
        else if (!strcmp(arg, "--list")) options->list = 1;
        else if (!strcmp(arg, "--json")) options->json = 1;
        else if (!strcmp(arg, "--table") || !strcmp(arg, "--markdown")) options->table = 1;
        else if (!strcmp(arg, "--plain")) options->table = 0;
        else if (!strcmp(arg, "--line-comments")) options->line_comments = 1;
        else if (!strcmp(arg, "--symbols")) options->symbols = 1;
        else if (!strcmp(arg, "--lines")) options->lines = 1;
        else if (!strncmp(arg, "--lines=", 8)) {
            options->lines = 1;
            options->lines_name = arg + 8;
            if (!*options->lines_name) {
                fputs("cxpythondecompiler: --lines= needs a code object name\n", stderr);
                return -1;
            }
        } else if (!strcmp(arg, "--addr2line") || !strcmp(arg, "--line2addr")) {
            int lines = arg[2] == 'l';
            uint64_t value;
            if (lines) options->line2addr = 1;
            else options->addr2line = 1;
            while (i + 1 < argc && parse_query(argv[i + 1], lines, &value)) {
                options->queries[options->query_count++] = value;
                ++i;
            }
            if (!options->query_count) {
                fprintf(stderr, "cxpythondecompiler: %s needs %s\n", arg, lines ? "line numbers 1.." : "bytecode file offsets (decimal or 0x hex)");
                return -1;
            }
        }
        else if (!strcmp(arg, "-q") || !strcmp(arg, "--quiet")) options->quiet = 1;
        else if (!strcmp(arg, "--disasm")) {
            options->disasm = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-' && !path_exists(argv[i + 1])) options->disasm_name = argv[++i];
        } else if (!strncmp(arg, "--disasm=", 9)) {
            options->disasm = 1;
            options->disasm_name = arg + 9;
        } else if (!strcmp(arg, "--info")) options->info = 1;
        else if (!strncmp(arg, "--info=", 7)) {
            options->info = 1;
            options->info_name = arg + 7;
        } else if (!strcmp(arg, "--magic") || !strncmp(arg, "--magic=", 8)) {
            const char *value = arg[7] == '=' ? arg + 8 : (++i < argc ? argv[i] : NULL);
            if (!value) goto missing;
            if (!parse_number(value, &options->magic)) {
                fprintf(stderr, "cxpythondecompiler: --magic needs a CPython magic number 1..65535, not '%s'\n", value);
                return -1;
            }
        } else if (!strcmp(arg, "--elements")) options->elements = 1;
        else if (!strcmp(arg, "--il")) options->il = 1;
        else if (!strcmp(arg, "--xxbyte")) options->xxbyte_listing = 1;
        else if (!strcmp(arg, "--validate")) options->validate = 1;
        else if (!strcmp(arg, "--element-info")) {
            if (++i >= argc) goto missing;
            options->element_info = argv[i];
        } else if (!strcmp(arg, "--remove-param")) {
            if (++i >= argc) goto missing;
            options->edits[options->edit_count].op = EDIT_REMOVE_PARAM;
            options->edits[options->edit_count++].key = argv[i];
        } else if (!strcmp(arg, "--rename") || !strcmp(arg, "--rename-check") || !strcmp(arg, "--set-type") || !strcmp(arg, "--set-return") ||
                   !strcmp(arg, "--set-default") || !strcmp(arg, "--add-param") || !strcmp(arg, "--add-kwparam")) {
            struct cli_edit *edit = &options->edits[options->edit_count];
            if (i + 2 >= argc) goto missing;
            edit->op = !strcmp(arg, "--rename") ? EDIT_RENAME : !strcmp(arg, "--rename-check") ? EDIT_RENAME_CHECK : !strcmp(arg, "--set-type") ? EDIT_SET_TYPE
                       : !strcmp(arg, "--set-return") ? EDIT_SET_RETURN : !strcmp(arg, "--set-default") ? EDIT_SET_DEFAULT : !strcmp(arg, "--add-param") ? EDIT_ADD_PARAM
                                                                                                                   : EDIT_ADD_KWPARAM;
            edit->key = argv[++i];
            edit->value = argv[++i];
            ++options->edit_count;
        } else {
            fprintf(stderr, "cxpythondecompiler: unknown option %s (see --help)\n", arg);
            return -1;
        }
        continue;
    missing:
        fprintf(stderr, "cxpythondecompiler: %s needs a value\n", arg);
        return -1;
    }
    if (!options->input_count) {
        fputs("cxpythondecompiler: no input (see --help)\n", stderr);
        return -1;
    }
    if (options->json && !options->list && !options->info && !options->symbols && !options->lines && !options->elements && !options->element_info) {
        fputs("cxpythondecompiler: --json applies to --list, --info, --symbols, --lines, --elements and --element-info\n", stderr);
        return -1;
    }
    if (options->list + options->info + options->disasm + options->symbols + options->lines + options->addr2line + options->line2addr + options->elements +
            options->il + options->xxbyte_listing + options->validate + (options->element_info != NULL) + (options->edit_count != 0) >
        1) {
        fputs("cxpythondecompiler: choose one of --list, --info, --disasm, --symbols, --lines, --addr2line, --line2addr, --elements, --element-info, --il,\n"
              "  --xxbyte, --validate and the edit options\n",
              stderr);
        return -1;
    }
    if ((options->edit_count || options->element_info) && options->input_count != 1) {
        fputs("cxpythondecompiler: --element-info and edits take one input\n", stderr);
        return -1;
    }
    if (options->table && options->json) {
        fputs("cxpythondecompiler: choose one of --table and --json\n", stderr);
        return -1;
    }
    if (options->table && !options->list && !options->info && !options->symbols && !options->lines) {
        fputs("cxpythondecompiler: --table applies to --list, --info, --symbols and --lines\n", stderr);
        return -1;
    }
    if (options->lines && options->output) {
        fputs("cxpythondecompiler: --lines lists line rows; for line comments in written sources use --line-comments\n", stderr);
        return -1;
    }
    if ((options->addr2line || options->line2addr) && options->input_count != 1) {
        fputs("cxpythondecompiler: --addr2line and --line2addr take one .pyc input\n", stderr);
        return -1;
    }
    if (options->magic && options->input_count != 1) {
        fputs("cxpythondecompiler: --magic takes exactly one bare marshal input\n", stderr);
        return -1;
    }
    return 0;
}

static void worse(cli_state *state, int code)
{
    if (code == EXIT_INPUT || (code == EXIT_PARTIAL && state->exit_code == EXIT_PROVEN)) state->exit_code = code;
}

static void write_stdout(cli_state *state, const char *data, size_t size)
{
    if (size && fwrite(data, 1, size, stdout) != size) state->stdout_failed = 1;
}

static void print_text(cli_state *state, cxpd_text *text)
{
    if (text->failed) {
        fputs("cxpythondecompiler: out of memory\n", stderr);
        worse(state, EXIT_PARTIAL);
    }
    write_stdout(state, text->data ? text->data : "", text->size);
}

/* ---------------------------------------------------- Markdown tables */

/* Length of a valid UTF-8 sequence at p (0 when invalid). */
static size_t md_utf8_length(const unsigned char *p)
{
    if (p[0] < 0x80) return 1;
    if (p[0] >= 0xC2 && p[0] <= 0xDF) return (p[1] & 0xC0) == 0x80 ? 2 : 0;
    if (p[0] >= 0xE0 && p[0] <= 0xEF) {
        if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80) return 0;
        if ((p[0] == 0xE0 && p[1] < 0xA0) || (p[0] == 0xED && p[1] > 0x9F)) return 0;
        return 3;
    }
    if (p[0] >= 0xF0 && p[0] <= 0xF4) {
        if ((p[1] & 0xC0) != 0x80 || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) return 0;
        if ((p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] > 0x8F)) return 0;
        return 4;
    }
    return 0;
}

/* One cell: '|' as "\|", '\' as "\\", \n \r \t, other control characters
 * and bytes that are not UTF-8 as \xNN (the xxformatviewer escaping). */
static void md_cell(cxpd_text *out, const char *text)
{
    const unsigned char *p = (const unsigned char *)(text ? text : ""), *run = p;
    cxpd_text_puts(out, " ");
    while (*p) {
        unsigned char c = *p;
        size_t length = md_utf8_length(p);
        if (length && c != '|' && c != '\\' && c >= 0x20 && c != 0x7F) {
            p += length;
            continue;
        }
        cxpd_text_append(out, (const char *)run, (size_t)(p - run));
        if (c == '|') cxpd_text_puts(out, "\\|");
        else if (c == '\\') cxpd_text_puts(out, "\\\\");
        else if (c == '\n') cxpd_text_puts(out, "\\n");
        else if (c == '\r') cxpd_text_puts(out, "\\r");
        else if (c == '\t') cxpd_text_puts(out, "\\t");
        else cxpd_text_printf(out, "\\x%02X", (unsigned)c);
        run = ++p;
    }
    cxpd_text_append(out, (const char *)run, (size_t)(p - run));
    cxpd_text_puts(out, " |");
}

/* The header row and the separator row; align holds 'r' for right-aligned
 * (numeric) columns, 'l' for the others, one letter a column. */
static void md_header(cxpd_text *out, const char *const *titles, const char *align)
{
    size_t i, count = strlen(align);
    cxpd_text_puts(out, "|");
    for (i = 0; i < count; ++i) md_cell(out, titles[i]);
    cxpd_text_puts(out, "\n|");
    for (i = 0; i < count; ++i) cxpd_text_puts(out, align[i] == 'r' ? "---:|" : "---|");
    cxpd_text_puts(out, "\n");
}

static void md_row(cxpd_text *out, const char *const *cells, size_t count)
{
    size_t i;
    cxpd_text_puts(out, "|");
    for (i = 0; i < count; ++i) md_cell(out, cells[i]);
    cxpd_text_puts(out, "\n");
}

static void md_rows(cxpd_text *out, size_t rows)
{
    if (!rows) cxpd_text_puts(out, "No rows.\n");
    cxpd_text_printf(out, "Rows: %zu\n", rows);
}

/* A blank line between two tables of one run. */
static void md_separate(cli_state *state, cxpd_text *out)
{
    if (state->tables++) cxpd_text_puts(out, "\n");
}

/* "key\tvalue" lines (cxpd_describe) as a Field / Value table. */
static void md_fields(cxpd_text *out, const char *text)
{
    static const char *const titles[] = {"Field", "Value"};
    const char *p = text ? text : "";
    size_t rows = 0;
    md_header(out, titles, "ll");
    while (*p) {
        const char *end = strchr(p, '\n'), *tab;
        size_t length = end ? (size_t)(end - p) : strlen(p);
        char *line = (char *)malloc(length + 1);
        const char *cells[2];
        if (!line) {
            out->failed = 1;
            break;
        }
        memcpy(line, p, length);
        line[length] = 0;
        tab = strchr(line, '\t');
        cells[0] = line;
        cells[1] = "";
        if (tab) {
            *(char *)tab = 0;
            cells[1] = tab + 1;
        }
        while (*cells[0] == ' ') ++cells[0];
        if (length) {
            md_row(out, cells, 2);
            ++rows;
        }
        free(line);
        p = end ? end + 1 : p + length;
    }
    md_rows(out, rows);
}

static int load_unit(cli_state *state, cxpd_input *input, size_t unit)
{
    char error[512];
    if (cxpd_unit_load(input, unit, error, sizeof(error)) != CXPD_OK) {
        fprintf(stderr, "failed: %s: %s\n", cxpd_unit_name(input, unit), error);
        worse(state, EXIT_PARTIAL);
        return 0;
    }
    if (error[0] && !state->options->quiet) fprintf(stderr, "warning: %s\n", error);
    return 1;
}

static void json_number_or_null(cxpd_text *json, const char *key, uint32_t value)
{
    cxpd_text_printf(json, ",\"%s\":", key);
    if (value == CXPD_UNKNOWN) cxpd_text_puts(json, "null");
    else cxpd_text_printf(json, "%u", (unsigned)value);
}

static void list_unit(cli_state *state, cxpd_input *input, size_t unit, size_t ordinal)
{
    cli_options *options = state->options;
    char release[16];
    size_t i, count;
    int loaded = load_unit(state, input, unit);
    count = loaded ? cxpd_code_count(input, unit) : 0;
    cxpd_release_text(cxpd_unit_release(input, unit), release, sizeof(release));
    if (options->json) {
        cxpd_text *json = &state->json;
        if (ordinal) cxpd_text_puts(json, ",");
        cxpd_text_puts(json, "{\"name\":");
        cxpd_text_json(json, cxpd_unit_name(input, unit));
        cxpd_text_puts(json, ",\"python\":");
        cxpd_text_json(json, release);
        cxpd_text_printf(json, ",\"magic\":%u,\"error\":", (unsigned)cxpd_unit_magic(input, unit));
        if (loaded) cxpd_text_puts(json, "null");
        else cxpd_text_json(json, cxpd_unit_error(input, unit));
        cxpd_text_puts(json, ",\"code_objects\":[");
        for (i = 0; i < count; ++i) {
            const cxpd_code *code = cxpd_code_at(input, unit, i);
            if (i) cxpd_text_puts(json, ",");
            cxpd_text_printf(json, "{\"index\":%zu,\"qualname\":", code->index);
            cxpd_text_json(json, code->qualname);
            cxpd_text_puts(json, ",\"name\":");
            cxpd_text_json(json, code->name);
            if (code->parent == CXPD_NO_PARENT) cxpd_text_puts(json, ",\"parent\":null");
            else cxpd_text_printf(json, ",\"parent\":%zu", code->parent);
            cxpd_text_printf(json, ",\"depth\":%zu", code->depth);
            if (code->first_line < 0) cxpd_text_puts(json, ",\"first_line\":null");
            else cxpd_text_printf(json, ",\"first_line\":%d", (int)code->first_line);
            json_number_or_null(json, "object_offset", code->object_offset);
            json_number_or_null(json, "code_offset", code->code_offset);
            json_number_or_null(json, "code_size", code->code_size);
            cxpd_text_puts(json, "}");
        }
        cxpd_text_puts(json, "]}");
        return;
    }
    if (options->table) {
        static const char *const titles[] = {"#", "Qualname", "Name", "Parent", "Depth", "First line", "Object offset", "Code offset", "Code size"};
        cxpd_text text;
        cxpd_text_init(&text);
        md_separate(state, &text);
        if (!loaded) cxpd_text_printf(&text, "### %s (not loaded)\nError: %s\n", cxpd_unit_name(input, unit), cxpd_unit_error(input, unit));
        else {
            cxpd_text_printf(&text, "### %s (Python %s", cxpd_unit_name(input, unit), release);
            if (cxpd_unit_magic(input, unit)) cxpd_text_printf(&text, ", magic %u", (unsigned)cxpd_unit_magic(input, unit));
            cxpd_text_printf(&text, ", %zu code objects)\n", count);
            md_header(&text, titles, "rllrrrrrr");
            for (i = 0; i < count; ++i) {
                const cxpd_code *code = cxpd_code_at(input, unit, i);
                char index[24], parent[24] = "", depth[24], line[24] = "", object[24] = "", offset[24] = "", size[24] = "";
                const char *cells[9];
                snprintf(index, sizeof(index), "%zu", code->index);
                if (code->parent != CXPD_NO_PARENT) snprintf(parent, sizeof(parent), "%zu", code->parent);
                snprintf(depth, sizeof(depth), "%zu", code->depth);
                if (code->first_line >= 0) snprintf(line, sizeof(line), "%d", (int)code->first_line);
                if (code->object_offset != CXPD_UNKNOWN) snprintf(object, sizeof(object), "0x%X", (unsigned)code->object_offset);
                if (code->code_offset != CXPD_UNKNOWN) snprintf(offset, sizeof(offset), "0x%X", (unsigned)code->code_offset);
                if (code->code_size != CXPD_UNKNOWN) snprintf(size, sizeof(size), "%u", (unsigned)code->code_size);
                cells[0] = index;
                cells[1] = code->qualname;
                cells[2] = code->name;
                cells[3] = parent;
                cells[4] = depth;
                cells[5] = line;
                cells[6] = object;
                cells[7] = offset;
                cells[8] = size;
                md_row(&text, cells, 9);
            }
            md_rows(&text, count);
        }
        print_text(state, &text);
        cxpd_text_free(&text);
        return;
    }
    {
        cxpd_text text;
        cxpd_text_init(&text);
        if (!loaded) cxpd_text_printf(&text, "%s: not loaded: %s\n", cxpd_unit_name(input, unit), cxpd_unit_error(input, unit));
        else if (cxpd_unit_magic(input, unit))
            cxpd_text_printf(&text, "%s: Python %s, magic %u, %zu code objects\n", cxpd_unit_name(input, unit), release, (unsigned)cxpd_unit_magic(input, unit), count);
        else cxpd_text_printf(&text, "%s: Python %s, %zu code objects\n", cxpd_unit_name(input, unit), release, count);
        for (i = 0; i < count; ++i) {
            const cxpd_code *code = cxpd_code_at(input, unit, i);
            char line[32], offset[32], size[32];
            size_t indent = code->depth * 2;
            if (code->first_line >= 0) snprintf(line, sizeof(line), "%d", (int)code->first_line);
            else snprintf(line, sizeof(line), "-");
            if (code->code_offset != CXPD_UNKNOWN) snprintf(offset, sizeof(offset), "0x%X", (unsigned)code->code_offset);
            else snprintf(offset, sizeof(offset), "-");
            if (code->code_size != CXPD_UNKNOWN) snprintf(size, sizeof(size), "%u", (unsigned)code->code_size);
            else snprintf(size, sizeof(size), "-");
            cxpd_text_printf(&text, "  #%-4zu %*s%-*s line %-6s offset %-8s size %s\n", code->index, (int)indent, "", (int)(indent < 40 ? 40 - indent : 1),
                             code->qualname, line, offset, size);
        }
        print_text(state, &text);
        cxpd_text_free(&text);
    }
}

static void info_unit(cli_state *state, cxpd_input *input, size_t unit, size_t ordinal)
{
    cli_options *options = state->options;
    size_t code = SIZE_MAX;
    int loaded = load_unit(state, input, unit);
    if (options->info_name) {
        code = loaded ? cxpd_find_code(input, unit, options->info_name) : SIZE_MAX;
        if (code != SIZE_MAX) ++state->named_found;
        if (code == SIZE_MAX) {
            return;
        }
    }
    if (options->json) {
        cxpd_text *json = &state->json;
        const cxpd_header *header = cxpd_unit_header(input, unit);
        char release[16];
        cxpd_release_text(cxpd_unit_release(input, unit), release, sizeof(release));
        if (ordinal) cxpd_text_puts(json, ",");
        cxpd_text_puts(json, "{\"name\":");
        cxpd_text_json(json, cxpd_unit_name(input, unit));
        cxpd_text_printf(json, ",\"size\":%" PRIu64 ",\"magic\":%u,\"python\":", cxpd_unit_size(input, unit), (unsigned)cxpd_unit_magic(input, unit));
        cxpd_text_json(json, release);
        if (header && header->valid) {
            cxpd_text_printf(json, ",\"header\":{\"size\":%u,\"flags\":%u,\"hash_based\":%s,\"check_source\":%s", (unsigned)header->header_size,
                             (unsigned)header->flags, header->hash_based ? "true" : "false", header->check_source ? "true" : "false");
            if (header->hash_based) cxpd_text_printf(json, ",\"source_hash\":\"%016" PRIx64 "\"", header->source_hash);
            else cxpd_text_printf(json, ",\"mtime\":%u", (unsigned)header->mtime);
            if (!header->hash_based && header->header_size >= 12) cxpd_text_printf(json, ",\"source_size\":%u", (unsigned)header->source_size);
            cxpd_text_puts(json, "}");
        } else cxpd_text_puts(json, ",\"header\":null");
        cxpd_text_printf(json, ",\"code_objects\":%zu,\"error\":", loaded ? cxpd_code_count(input, unit) : 0);
        if (loaded) cxpd_text_puts(json, "null");
        else cxpd_text_json(json, cxpd_unit_error(input, unit));
        if (code != SIZE_MAX) {
            /* the selected code object's fields, as ordered key/value pairs */
            cxpd_text fields;
            const char *p;
            int first = 1;
            cxpd_text_init(&fields);
            cxpd_describe(input, unit, code, &fields);
            cxpd_text_puts(json, ",\"code_object\":[");
            for (p = fields.data; p && *p;) {
                const char *end = strchr(p, '\n'), *tab;
                size_t length = end ? (size_t)(end - p) : strlen(p);
                char *row = (char *)malloc(length + 1);
                if (!row) break;
                memcpy(row, p, length);
                row[length] = 0;
                tab = strchr(row, '\t');
                if (tab) {
                    char *key = row, *value = (char *)tab + 1;
                    *(char *)tab = 0;
                    while (*key == ' ') ++key;
                    cxpd_text_puts(json, first ? "[" : ",[");
                    cxpd_text_json(json, key);
                    cxpd_text_puts(json, ",");
                    cxpd_text_json(json, value);
                    cxpd_text_puts(json, "]");
                    first = 0;
                }
                free(row);
                p = end ? end + 1 : p + length;
            }
            cxpd_text_puts(json, "]");
            cxpd_text_free(&fields);
        }
        cxpd_text_puts(json, "}");
        return;
    }
    if (options->table) {
        cxpd_text text, fields;
        cxpd_text_init(&text);
        cxpd_text_init(&fields);
        md_separate(state, &text);
        cxpd_describe(input, unit, SIZE_MAX, &fields);
        cxpd_text_printf(&text, "### %s (info)\n", cxpd_unit_name(input, unit));
        md_fields(&text, fields.data);
        if (code != SIZE_MAX) {
            cxpd_text_free(&fields);
            cxpd_text_init(&fields);
            cxpd_describe(input, unit, code, &fields);
            md_separate(state, &text);
            cxpd_text_printf(&text, "### %s: %s (code object)\n", cxpd_unit_name(input, unit), cxpd_code_at(input, unit, code)->qualname);
            md_fields(&text, fields.data);
        }
        if (fields.failed) text.failed = 1;
        print_text(state, &text);
        cxpd_text_free(&fields);
        cxpd_text_free(&text);
        return;
    }
    {
        cxpd_text text;
        cxpd_text_init(&text);
        cxpd_describe(input, unit, SIZE_MAX, &text);
        if (code != SIZE_MAX) {
            cxpd_text_puts(&text, "\n");
            cxpd_describe(input, unit, code, &text);
        }
        cxpd_text_puts(&text, "\n");
        print_text(state, &text);
        cxpd_text_free(&text);
    }
}

static void disasm_unit(cli_state *state, cxpd_input *input, size_t unit)
{
    cli_options *options = state->options;
    cxpd_text text;
    size_t code = SIZE_MAX;
    if (!load_unit(state, input, unit)) return;
    if (options->disasm_name) {
        code = cxpd_find_code(input, unit, options->disasm_name);
        if (code != SIZE_MAX) ++state->named_found;
        if (code == SIZE_MAX) {
            return;
        }
    }
    cxpd_text_init(&text);
    if (state->total_units > 1) cxpd_text_printf(&text, "# ==== %s ====\n", cxpd_unit_name(input, unit));
    if (cxpd_disassemble(input, unit, code, &text) != CXPD_OK) worse(state, EXIT_PARTIAL);
    ++state->printed_units;
    print_text(state, &text);
    cxpd_text_free(&text);
}

/* ------------------------------------------------------ xxsymbols queries */

/* Loads the unit's symbols; a unit without them is reported (stderr unless
 * quiet) and makes the run partial. */
static int symbols_ready(cli_state *state, cxpd_input *input, size_t unit)
{
    char error[512];
    cxpd_sym_status status;
    if (!load_unit(state, input, unit)) return 0;
    status = cxpd_symbols_load(input, unit, error, sizeof(error));
    if (status == CXPD_SYM_OK) return 1;
    if (!state->options->quiet || !state->options->json) fprintf(stderr, "no symbols: %s: %s: %s\n", cxpd_unit_name(input, unit), cxpd_sym_status_name(status), error);
    worse(state, EXIT_PARTIAL);
    return 0;
}

static void json_unit_head(cxpd_text *json, cxpd_input *input, size_t unit, size_t ordinal, int ready)
{
    char release[16];
    if (ordinal) cxpd_text_puts(json, ",");
    cxpd_text_puts(json, "{\"name\":");
    cxpd_text_json(json, cxpd_unit_name(input, unit));
    cxpd_text_puts(json, ",\"python\":");
    cxpd_text_json(json, cxpd_release_text(cxpd_unit_release(input, unit), release, sizeof(release)));
    cxpd_text_puts(json, ",\"symbols_status\":");
    cxpd_text_json(json, ready ? "OK" : cxpd_unit_loaded(input, unit) ? cxpd_sym_status_name(cxpd_symbols_load(input, unit, NULL, 0)) : "NOT_AVAILABLE");
    cxpd_text_puts(json, ",\"error\":");
    if (ready) cxpd_text_puts(json, "null");
    else cxpd_text_json(json, cxpd_unit_loaded(input, unit) ? cxpd_symbols_error(input, unit) : cxpd_unit_error(input, unit));
}

static void symbols_unit(cli_state *state, cxpd_input *input, size_t unit, size_t ordinal)
{
    int ready = symbols_ready(state, input, unit);
    size_t i, count = ready ? cxpd_symbol_count(input, unit) : 0;
    if (state->options->json) {
        cxpd_text *json = &state->json;
        json_unit_head(json, input, unit, ordinal, ready);
        cxpd_text_puts(json, ",\"symbols\":[");
        for (i = 0; i < count; ++i) {
            const cxpd_symbol *s = cxpd_symbol_at(input, unit, i);
            if (i) cxpd_text_puts(json, ",");
            cxpd_text_printf(json, "{\"index\":%zu,\"qualname\":", i);
            cxpd_text_json(json, s->qualname);
            cxpd_text_puts(json, ",\"name\":");
            cxpd_text_json(json, s->name);
            cxpd_text_printf(json, ",\"address\":%" PRIu64 ",\"end\":%" PRIu64 ",\"size\":%" PRIu64 ",\"file\":", s->address, s->address + s->size, s->size);
            cxpd_text_json(json, s->file);
            if (s->first_line < 0) cxpd_text_puts(json, ",\"first_line\":null");
            else cxpd_text_printf(json, ",\"first_line\":%d", (int)s->first_line);
            cxpd_text_printf(json, ",\"line_rows\":%zu,\"code_index\":", s->line_rows);
            if (s->code == SIZE_MAX) cxpd_text_puts(json, "null}");
            else cxpd_text_printf(json, "%zu}", s->code);
        }
        cxpd_text_puts(json, "]}");
        return;
    }
    if (state->options->table) {
        static const char *const titles[] = {"#", "Address", "End", "Size", "Qualname", "Name", "File", "First line", "Line rows", "Code"};
        cxpd_text text;
        cxpd_text_init(&text);
        md_separate(state, &text);
        if (!ready) {
            cxpd_text_printf(&text, "### %s (no symbols)\nError: no symbols: %s\n", cxpd_unit_name(input, unit),
                             cxpd_unit_loaded(input, unit) ? cxpd_symbols_error(input, unit) : cxpd_unit_error(input, unit));
        } else {
            cxpd_text_printf(&text, "### %s (%zu symbols, xxsymbols)\n", cxpd_unit_name(input, unit), count);
            md_header(&text, titles, "rrrrlllrrr");
            for (i = 0; i < count; ++i) {
                const cxpd_symbol *sym = cxpd_symbol_at(input, unit, i);
                char index[24], address[32], end[32], size[32], line[24] = "", rows[24], code[24] = "";
                const char *cells[10];
                snprintf(index, sizeof(index), "%zu", i);
                snprintf(address, sizeof(address), "0x%08" PRIX64, sym->address);
                snprintf(end, sizeof(end), "0x%08" PRIX64, sym->address + sym->size);
                snprintf(size, sizeof(size), "%" PRIu64, sym->size);
                if (sym->first_line >= 0) snprintf(line, sizeof(line), "%d", (int)sym->first_line);
                snprintf(rows, sizeof(rows), "%zu", sym->line_rows);
                if (sym->code != SIZE_MAX) snprintf(code, sizeof(code), "%zu", sym->code);
                cells[0] = index;
                cells[1] = address;
                cells[2] = end;
                cells[3] = size;
                cells[4] = sym->qualname;
                cells[5] = sym->name;
                cells[6] = sym->file;
                cells[7] = line;
                cells[8] = rows;
                cells[9] = code;
                md_row(&text, cells, 10);
            }
            md_rows(&text, count);
        }
        print_text(state, &text);
        cxpd_text_free(&text);
        return;
    }
    {
        cxpd_text text;
        cxpd_text_init(&text);
        if (!ready)
            cxpd_text_printf(&text, "%s: no symbols: %s\n", cxpd_unit_name(input, unit),
                             cxpd_unit_loaded(input, unit) ? cxpd_symbols_error(input, unit) : cxpd_unit_error(input, unit));
        else {
            cxpd_text_printf(&text, "%s: %zu symbols (xxsymbols)\n", cxpd_unit_name(input, unit), count);
            cxpd_text_printf(&text, "  %-23s %6s  %-40s %s\n", "ADDRESS", "SIZE", "QUALNAME", "FILE:FIRST LINE");
        }
        for (i = 0; i < count; ++i) {
            const cxpd_symbol *s = cxpd_symbol_at(input, unit, i);
            char range[64], line[16];
            snprintf(range, sizeof(range), "0x%08" PRIX64 "-0x%08" PRIX64, s->address, s->address + s->size);
            if (s->first_line >= 0) snprintf(line, sizeof(line), "%d", (int)s->first_line);
            else snprintf(line, sizeof(line), "?");
            cxpd_text_printf(&text, "  %-23s %6" PRIu64 "  %-40s %s:%s\n", range, s->size, s->qualname, s->file[0] ? s->file : "?", line);
        }
        print_text(state, &text);
        cxpd_text_free(&text);
    }
}

static void line_text(cxpd_text *text, const cxpd_line *row)
{
    cxpd_text_printf(text, "%u", (unsigned)row->line);
    if (row->column) cxpd_text_printf(text, ":%u", (unsigned)row->column);
    if (row->line_end && (row->line_end != row->line || row->column_end)) {
        cxpd_text_printf(text, "-%u", (unsigned)row->line_end);
        if (row->column_end) cxpd_text_printf(text, ":%u", (unsigned)row->column_end);
    }
}

static void lines_unit(cli_state *state, cxpd_input *input, size_t unit, size_t ordinal)
{
    cli_options *options = state->options;
    int ready = symbols_ready(state, input, unit);
    size_t i, k, count = ready ? cxpd_symbol_count(input, unit) : 0, only = SIZE_MAX, shown = 0;
    cxpd_text text, *out = options->json ? &state->json : &text;
    if (ready && options->lines_name) {
        size_t code = cxpd_find_code(input, unit, options->lines_name);
        only = code == SIZE_MAX ? SIZE_MAX : cxpd_symbol_for_code(input, unit, code);
        if (only == SIZE_MAX) return;
        ++state->named_found;
    } else if (!ready && options->lines_name) return;
    cxpd_text_init(&text);
    if (options->json) {
        json_unit_head(out, input, unit, ordinal ? state->printed_units : 0, ready);
        cxpd_text_puts(out, ",\"code_objects\":[");
    } else if (options->table) {
        if (!ready) {
            md_separate(state, out);
            cxpd_text_printf(out, "### %s (no line rows)\nError: %s\n", cxpd_unit_name(input, unit),
                             cxpd_unit_loaded(input, unit) ? cxpd_symbols_error(input, unit) : cxpd_unit_error(input, unit));
        }
    } else if (!ready)
        cxpd_text_printf(out, "%s: no line rows: %s\n", cxpd_unit_name(input, unit),
                         cxpd_unit_loaded(input, unit) ? cxpd_symbols_error(input, unit) : cxpd_unit_error(input, unit));
    else if (state->total_units > 1) cxpd_text_printf(out, "# ==== %s ====\n", cxpd_unit_name(input, unit));
    ++state->printed_units;
    for (i = 0; i < count; ++i) {
        const cxpd_symbol *s = cxpd_symbol_at(input, unit, i);
        cxpd_line *rows = NULL;
        size_t row_count = 0;
        cxpd_sym_status status;
        if (only != SIZE_MAX && i != only) continue;
        status = cxpd_symbol_lines(input, unit, i, &rows, &row_count);
        if (options->json) {
            if (shown) cxpd_text_puts(out, ",");
            cxpd_text_puts(out, "{\"qualname\":");
            cxpd_text_json(out, s->qualname);
            cxpd_text_printf(out, ",\"address\":%" PRIu64 ",\"end\":%" PRIu64 ",\"file\":", s->address, s->address + s->size);
            cxpd_text_json(out, s->file);
            cxpd_text_puts(out, ",\"status\":");
            cxpd_text_json(out, cxpd_sym_status_name(status));
            cxpd_text_puts(out, ",\"rows\":[");
            for (k = 0; k < row_count; ++k)
                cxpd_text_printf(out, "%s{\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"line\":%u,\"line_end\":%u,\"column\":%u,\"column_end\":%u,\"statement\":%s}",
                                 k ? "," : "", rows[k].start, rows[k].end, (unsigned)rows[k].line, (unsigned)rows[k].line_end, (unsigned)rows[k].column,
                                 (unsigned)rows[k].column_end, rows[k].statement ? "true" : "false");
            cxpd_text_puts(out, "]}");
        } else if (options->table) {
            static const char *const titles[] = {"Start", "End", "Line", "Column", "Line end", "Column end", "Statement"};
            md_separate(state, out);
            cxpd_text_printf(out, "### %s: %s (0x%08" PRIX64 "-0x%08" PRIX64 "; %s; %zu rows%s%s)\n", cxpd_unit_name(input, unit), s->qualname, s->address,
                             s->address + s->size, s->file[0] ? s->file : "?", row_count, status == CXPD_SYM_OK ? "" : "; ",
                             status == CXPD_SYM_OK ? "" : cxpd_sym_status_name(status));
            md_header(out, titles, "rrrrrrl");
            for (k = 0; k < row_count; ++k) {
                char start[32], end[32], line[16], column[16], line_end[16], column_end[16];
                const char *cells[7];
                snprintf(start, sizeof(start), "0x%08" PRIX64, rows[k].start);
                snprintf(end, sizeof(end), "0x%08" PRIX64, rows[k].end);
                snprintf(line, sizeof(line), "%u", (unsigned)rows[k].line);
                snprintf(column, sizeof(column), "%u", (unsigned)rows[k].column);
                snprintf(line_end, sizeof(line_end), "%u", (unsigned)rows[k].line_end);
                snprintf(column_end, sizeof(column_end), "%u", (unsigned)rows[k].column_end);
                cells[0] = start;
                cells[1] = end;
                cells[2] = line;
                cells[3] = column;
                cells[4] = line_end;
                cells[5] = column_end;
                cells[6] = rows[k].statement ? "yes" : "no";
                md_row(out, cells, 7);
            }
            md_rows(out, row_count);
        } else {
            cxpd_text_printf(out, "%s  0x%08" PRIX64 "-0x%08" PRIX64 "  %s: %zu rows%s%s\n", s->qualname, s->address, s->address + s->size,
                             s->file[0] ? s->file : "?", row_count, status == CXPD_SYM_OK ? "" : ", ", status == CXPD_SYM_OK ? "" : cxpd_sym_status_name(status));
            for (k = 0; k < row_count; ++k) {
                cxpd_text_printf(out, "  0x%08" PRIX64 "-0x%08" PRIX64 "  ", rows[k].start, rows[k].end);
                line_text(out, &rows[k]);
                cxpd_text_puts(out, "\n");
            }
        }
        if (status != CXPD_SYM_OK) worse(state, EXIT_PARTIAL);
        ++shown;
        free(rows);
    }
    if (options->json) cxpd_text_puts(out, "]}");
    else {
        print_text(state, &text);
        cxpd_text_free(&text);
    }
}

/* --addr2line / --line2addr on the one unit of the input. */
static void query_unit(cli_state *state, cxpd_input *input, size_t unit)
{
    cli_options *options = state->options;
    cxpd_text text;
    size_t i, k;
    if (state->total_units != 1) return;
    if (!symbols_ready(state, input, unit)) {
        worse(state, EXIT_INPUT);
        return;
    }
    cxpd_text_init(&text);
    for (i = 0; i < options->query_count; ++i) {
        uint64_t query = options->queries[i];
        if (options->addr2line) {
            cxpd_line row;
            size_t symbol = SIZE_MAX;
            cxpd_sym_status found = cxpd_symbol_at_address(input, unit, query, &symbol), status;
            const cxpd_symbol *s = cxpd_symbol_at(input, unit, symbol);
            cxpd_text_printf(&text, "0x%" PRIX64 "  ", query);
            if (found != CXPD_SYM_OK || !s) {
                cxpd_text_printf(&text, "%s: no code object at this offset\n", cxpd_sym_status_name(found));
                worse(state, EXIT_PARTIAL);
                continue;
            }
            cxpd_text_printf(&text, "%s+0x%" PRIX64 "  ", s->qualname, query - s->address);
            status = cxpd_addr_to_line(input, unit, query, &row);
            if (status == CXPD_SYM_OK) {
                cxpd_text_printf(&text, "%s:", row.file[0] ? row.file : "?");
                line_text(&text, &row);
                cxpd_text_printf(&text, "  [0x%" PRIX64 "-0x%" PRIX64 ")\n", row.start, row.end);
            } else if (status == CXPD_SYM_NOT_FOUND) cxpd_text_puts(&text, "no line (an instruction without a line-table row)\n");
            else {
                cxpd_text_printf(&text, "%s\n", cxpd_sym_status_name(status));
                worse(state, EXIT_PARTIAL);
            }
        } else {
            cxpd_line *rows = NULL;
            size_t count = 0;
            cxpd_sym_status status = cxpd_line_to_addrs(input, unit, (uint32_t)query, &rows, &count);
            if (status != CXPD_SYM_OK || !count) {
                cxpd_text_printf(&text, "line %" PRIu64 ": %s: no bytecode for this line\n", query, cxpd_sym_status_name(status == CXPD_SYM_OK ? CXPD_SYM_NOT_FOUND : status));
                worse(state, EXIT_PARTIAL);
                free(rows);
                continue;
            }
            cxpd_text_printf(&text, "line %" PRIu64 ": %zu ranges\n", query, count);
            for (k = 0; k < count; ++k) {
                const cxpd_symbol *s = cxpd_symbol_at(input, unit, rows[k].symbol);
                cxpd_text_printf(&text, "  0x%08" PRIX64 "-0x%08" PRIX64 "  %-40s ", rows[k].start, rows[k].end, s ? s->qualname : "?");
                line_text(&text, &rows[k]);
                cxpd_text_puts(&text, "\n");
            }
            free(rows);
        }
    }
    print_text(state, &text);
    cxpd_text_free(&text);
}

static void report_unit(cli_state *state, cxpd_input *input, size_t unit, const char *written)
{
    size_t structured = 0, fallback = 0, failed = 0;
    cxpd_outcome outcome = cxpd_unit_outcome(input, unit);
    cxpd_unit_counts(input, unit, &structured, &fallback, &failed);
    if (outcome != CXPD_OUTCOME_PROVEN) worse(state, EXIT_PARTIAL);
    if (state->options->quiet && outcome == CXPD_OUTCOME_PROVEN) return;
    if (outcome == CXPD_OUTCOME_FAILED)
        fprintf(stderr, "failed: %s: %s\n", cxpd_unit_name(input, unit), cxpd_unit_diagnostic(input, unit));
    else if (outcome == CXPD_OUTCOME_FALLBACK)
        fprintf(stderr, "fallback: %s: incomplete module; %zu structured, %zu fallback, %zu failed code objects%s%s\n", cxpd_unit_name(input, unit), structured,
                fallback, failed, written && *written ? " -> " : "", written ? written : "");
    else
        fprintf(stderr, "proven: %s: %zu code objects%s%s\n", cxpd_unit_name(input, unit), structured, written && *written ? " -> " : "",
                written ? written : "");
}

static void decompile_unit(cli_state *state, cxpd_input *input, size_t unit)
{
    cli_options *options = state->options;
    (void)cxpd_unit_decompile(input, unit, options->line_comments);
    if (options->output) {
        char written[4096], error[512];
        if (cxpd_unit_outcome(input, unit) != CXPD_OUTCOME_FAILED) {
            if (cxpd_write_source(input, unit, options->output, written, sizeof(written), error, sizeof(error)) != CXPD_OK) {
                fprintf(stderr, "failed: %s\n", error);
                worse(state, EXIT_PARTIAL);
                return;
            }
            report_unit(state, input, unit, written);
        } else report_unit(state, input, unit, NULL);
    } else {
        size_t size = 0;
        const char *source = cxpd_unit_source(input, unit, &size);
        if (source) {
            if (state->total_units > 1) {
                char heading[4200];
                int length = snprintf(heading, sizeof(heading), "%s# ==== %s (%s) ====\n", state->printed_units ? "\n" : "", cxpd_unit_name(input, unit),
                                      cxpd_outcome_name(cxpd_unit_outcome(input, unit)));
                if (length > 0) write_stdout(state, heading, (size_t)length < sizeof(heading) ? (size_t)length : sizeof(heading) - 1);
            }
            write_stdout(state, source, size);
            ++state->printed_units;
        }
        report_unit(state, input, unit, NULL);
    }
    cxpd_unit_forget(input, unit); /* keep memory flat over big folders */
}

/* "name[:type][=default]" at depth 0 */
static void split_spec(const char *spec, char *name, char *type, char *value, size_t size)
{
    size_t i, n = strlen(spec), colon = n, eq = n;
    int depth = 0;
    for (i = 0; i < n; ++i) {
        char c = spec[i];
        if (c == '(' || c == '[' || c == '{') ++depth;
        else if (c == ')' || c == ']' || c == '}') --depth;
        else if (!depth && c == ':' && colon == n && eq == n) colon = i;
        else if (!depth && c == '=' && eq == n) eq = i;
    }
    snprintf(name, size, "%.*s", (int)(colon < eq ? colon : eq), spec);
    if (colon < eq) snprintf(type, size, "%.*s", (int)(eq - colon - 1), spec + colon + 1);
    else type[0] = 0;
    if (eq < n) snprintf(value, size, "%s", spec + eq + 1);
    else value[0] = 0;
    /* trim the name */
    for (i = strlen(name); i > 0 && (name[i - 1] == ' ' || name[i - 1] == '\t'); --i) name[i - 1] = 0;
    while (name[0] == ' ') memmove(name, name + 1, strlen(name));
}

static void print_messages(cxpd_text *messages)
{
    if (messages->size) fwrite(messages->data, 1, messages->size, stderr);
    messages->size = 0;
    if (messages->data) messages->data[0] = 0;
}

static void elements_unit(cli_state *state, cxpd_input *input, size_t unit)
{
    cli_options *options = state->options;
    cxpd_text out, messages;
    char error[512];
    size_t i;
    cxpd_text_init(&out);
    cxpd_text_init(&messages);
    if (options->il) {
        if (state->total_units > 1) cxpd_text_printf(&out, "%s# ==== %s ====\n", state->printed_units++ ? "\n" : "", cxpd_unit_name(input, unit));
        if (cxpd_unit_il(input, unit, &out) != CXPD_OK) worse(state, EXIT_PARTIAL);
        print_text(state, &out);
        cxpd_text_free(&out);
        return;
    }
    if (options->xxbyte_listing) {
        if (state->total_units > 1) cxpd_text_printf(&out, "%s# ==== %s ====\n", state->printed_units++ ? "\n" : "", cxpd_unit_name(input, unit));
        if (cxpd_unit_xxbyte_listing(input, unit, &out) != CXPD_OK) worse(state, EXIT_PARTIAL);
        print_text(state, &out);
        cxpd_text_free(&out);
        return;
    }
    if (cxpd_elem_build(input, unit, error, sizeof(error)) != CXPD_OK) {
        fprintf(stderr, "failed: %s: %s\n", cxpd_unit_name(input, unit), error[0] ? error : "no element model");
        worse(state, EXIT_PARTIAL);
        return;
    }
    if (options->elements) {
        if (options->json) {
            if (state->printed_units++) cxpd_text_puts(&state->json, ",");
            cxpd_text_puts(&state->json, "{\"name\":");
            cxpd_text_json(&state->json, cxpd_unit_name(input, unit));
            cxpd_text_puts(&state->json, ",\"elements\":");
            cxpd_elem_list(input, unit, 1, &state->json);
            cxpd_text_puts(&state->json, "}");
        } else {
            if (state->total_units > 1) cxpd_text_printf(&out, "%s# ==== %s ====\n", state->printed_units++ ? "\n" : "", cxpd_unit_name(input, unit));
            cxpd_elem_list(input, unit, 0, &out);
        }
    } else if (options->validate) {
        size_t problems = cxpd_elem_validate(input, unit, &out);
        cxpd_text_printf(&out, "%s: %zu elements, %zu problem%s\n", cxpd_unit_name(input, unit), cxpd_elem_count(input, unit), problems, problems == 1 ? "" : "s");
        if (problems) worse(state, EXIT_PARTIAL);
    } else if (options->element_info) {
        size_t element = cxpd_elem_find(input, unit, options->element_info);
        if (element != CXPD_NO_ELEMENT) {
            ++state->named_found;
            if (options->json) {
                if (state->printed_units++) cxpd_text_puts(&state->json, ",");
                cxpd_elem_info(input, unit, element, 1, &state->json);
            } else
                cxpd_elem_info(input, unit, element, 0, &out);
        }
    } else if (options->edit_count) {
        int changed = 0, failed = 0;
        for (i = 0; i < options->edit_count && !failed; ++i) {
            const struct cli_edit *edit = &options->edits[i];
            size_t element = cxpd_elem_find(input, unit, edit->key);
            cxpd_status status;
            char name[512], type[512], value[512];
            if (element == CXPD_NO_ELEMENT) {
                fprintf(stderr, "error: no element %s in %s\n", edit->key, cxpd_unit_name(input, unit));
                failed = 1;
                break;
            }
            ++state->named_found;
            switch (edit->op) {
                case EDIT_RENAME: status = cxpd_elem_rename(input, unit, element, edit->value, &messages); break;
                case EDIT_RENAME_CHECK:
                    status = cxpd_elem_rename_check(input, unit, element, edit->value, &messages);
                    if (status == CXPD_OK) fprintf(stderr, "ok: %s can be renamed to %s\n", edit->key, edit->value);
                    break;
                case EDIT_SET_TYPE: status = cxpd_elem_set_type(input, unit, element, edit->value, &messages); break;
                case EDIT_SET_RETURN: status = cxpd_elem_set_return_type(input, unit, element, edit->value, &messages); break;
                case EDIT_SET_DEFAULT: status = cxpd_elem_set_default(input, unit, element, edit->value, &messages); break;
                case EDIT_REMOVE_PARAM: status = cxpd_elem_remove_parameter(input, unit, element, &messages); break;
                default:
                    split_spec(edit->value, name, type, value, sizeof(name));
                    status = cxpd_elem_add_parameter(input, unit, element, name, type[0] ? type : NULL, value[0] ? value : NULL, edit->op == EDIT_ADD_KWPARAM,
                                                     &messages);
                    break;
            }
            print_messages(&messages);
            if (status != CXPD_OK) failed = 1;
            else if (edit->op != EDIT_RENAME_CHECK) changed = 1;
        }
        if (failed) worse(state, EXIT_INPUT);
        if (changed && !failed) {
            int only_checks = 1;
            for (i = 0; i < options->edit_count; ++i)
                if (options->edits[i].op != EDIT_RENAME_CHECK) only_checks = 0;
            if (!only_checks) decompile_unit(state, input, unit);
        }
    }
    print_text(state, &out);
    cxpd_text_free(&out);
    cxpd_text_free(&messages);
}

static int run(cli_options *options)
{
    cli_state state;
    cxpd_input **inputs;
    size_t i, unit;
    memset(&state, 0, sizeof(state));
    state.options = options;
    cxpd_text_init(&state.json);
    inputs = (cxpd_input **)calloc(options->input_count, sizeof(*inputs));
    if (!inputs) return EXIT_INPUT;
    for (i = 0; i < options->input_count; ++i) {
        char error[1024];
        cxpd_status status = cxpd_open(options->inputs[i], options->magic, &inputs[i], error, sizeof(error));
        if (status != CXPD_OK) {
            fprintf(stderr, "cxpythondecompiler: %s\n", error[0] ? error : "cannot open the input");
            worse(&state, status == CXPD_INVALID ? EXIT_USAGE : EXIT_INPUT);
            if (status == CXPD_INVALID) state.exit_code = EXIT_USAGE;
            continue;
        }
        state.total_units += cxpd_unit_count(inputs[i]);
        if (!cxpd_unit_count(inputs[i]) && !options->quiet) fprintf(stderr, "warning: %s: no Python units found\n", options->inputs[i]);
    }
    if (options->json && (options->elements || options->element_info)) cxpd_text_puts(&state.json, "[");
    else if (options->json) cxpd_text_puts(&state.json, "{\"inputs\":[");
    for (i = 0; i < options->input_count; ++i) {
        cxpd_input *input = inputs[i];
        if (!input) continue;
        if (options->json && !(options->elements || options->element_info)) {
            if (state.json_inputs++) cxpd_text_puts(&state.json, ",");
            cxpd_text_puts(&state.json, "{\"path\":");
            cxpd_text_json(&state.json, cxpd_path(input));
            cxpd_text_puts(&state.json, ",\"kind\":");
            cxpd_text_json(&state.json, cxpd_kind_name(cxpd_kind(input)));
            cxpd_text_puts(&state.json, ",\"units\":[");
        }
        for (unit = 0; unit < cxpd_unit_count(input); ++unit) {
            if (options->list) list_unit(&state, input, unit, unit);
            else if (options->info) info_unit(&state, input, unit, unit);
            else if (options->symbols) symbols_unit(&state, input, unit, unit);
            else if (options->lines) lines_unit(&state, input, unit, unit);
            else if (options->addr2line || options->line2addr) query_unit(&state, input, unit);
            else if (options->disasm) disasm_unit(&state, input, unit);
            else if (options->elements || options->element_info || options->il || options->xxbyte_listing || options->validate || options->edit_count)
                elements_unit(&state, input, unit);
            else decompile_unit(&state, input, unit);
        }
        if (options->json && !(options->elements || options->element_info)) cxpd_text_puts(&state.json, "]}");
    }
    if ((options->addr2line || options->line2addr) && state.total_units != 1 && state.total_units) {
        fprintf(stderr, "cxpythondecompiler: --addr2line and --line2addr need one unit; %s has %zu\n", options->inputs[0], state.total_units);
        worse(&state, EXIT_INPUT);
    }
    if ((options->element_info || options->edit_count) && !state.named_found && state.total_units) {
        fprintf(stderr, "cxpythondecompiler: no element %s (use a GUID or a path shown by --elements)\n",
                options->element_info ? options->element_info : options->edits[0].key);
        worse(&state, EXIT_INPUT);
    }
    if ((options->edit_count) && state.total_units != 1 && state.total_units) {
        fprintf(stderr, "cxpythondecompiler: edits need one unit; %s has %zu\n", options->inputs[0], state.total_units);
        worse(&state, EXIT_USAGE);
    }
    if ((options->info_name || options->disasm_name || options->lines_name) && !state.named_found && state.total_units) {
        fprintf(stderr, "cxpythondecompiler: no code object named %s (use the qualname or name shown by --list)\n",
                options->info_name ? options->info_name : options->disasm_name ? options->disasm_name : options->lines_name);
        worse(&state, EXIT_INPUT);
    }
    if (options->json && (options->elements || options->element_info)) {
        cxpd_text_puts(&state.json, "]\n");
        print_text(&state, &state.json);
    } else if (options->json) {
        cxpd_text_puts(&state.json, "]}\n");
        print_text(&state, &state.json);
    }
    if (fflush(stdout) || state.stdout_failed) {
        fputs("cxpythondecompiler: cannot write standard output\n", stderr);
        worse(&state, EXIT_PARTIAL);
    }
    for (i = 0; i < options->input_count; ++i) cxpd_close(inputs[i]);
    free(inputs);
    cxpd_text_free(&state.json);
    return state.exit_code;
}

static int run_arguments(int argc, char **argv)
{
    cli_options options;
    int parsed = parse(argc, argv, &options), code;
    if (parsed) {
        free((void *)options.inputs);
        free(options.queries);
        free(options.edits);
        return parsed > 0 ? EXIT_PROVEN : EXIT_USAGE;
    }
    code = run(&options);
    free((void *)options.inputs);
    free(options.queries);
    free(options.edits);
    return code;
}

#ifdef _WIN32
int main(void)
{
    int count = 0, i, code;
    wchar_t **wide;
    char **argv;
    (void)_setmode(_fileno(stdout), _O_BINARY);
    wide = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide) {
        fputs("cxpythondecompiler: cannot read the command line\n", stderr);
        return EXIT_USAGE;
    }
    argv = (char **)calloc((size_t)count + 1, sizeof(char *));
    if (!argv) {
        LocalFree(wide);
        return EXIT_USAGE;
    }
    for (i = 0; i < count; ++i) {
        int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL, NULL);
        argv[i] = size > 0 ? (char *)malloc((size_t)size) : NULL;
        if (!argv[i] || !WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, argv[i], size, NULL, NULL)) {
            fputs("cxpythondecompiler: cannot convert the command line\n", stderr);
            for (; i >= 0; --i) free(argv[i]);
            free(argv);
            LocalFree(wide);
            return EXIT_USAGE;
        }
    }
    LocalFree(wide);
    code = run_arguments(count, argv);
    for (i = 0; i < count; ++i) free(argv[i]);
    free(argv);
    return code;
}
#else
int main(int argc, char **argv)
{
    return run_arguments(argc, argv);
}
#endif
