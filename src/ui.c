/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* CXPythonDecompiler window, shared by the native GUI (cxpythondecompiler-gui)
 * and the terminal UI (cxpythondecompiler-tui): a lazy tree of units (files,
 * archive members) and their code objects on the left, four views on the
 * right (Source, Disassembly, Info, Symbols) switched by tab buttons, a find
 * box and a status line. Source is a read-only xxwidgets code view with the
 * Python highlighter (the selected code object's lines are marked, fallback
 * blocks get their own marker color); Disassembly is a plain code view whose
 * caret line marks the matching Source line (xxsymbols addr -> line); Info is
 * a field/value table; Symbols is the unit's xxsymbols symbol table (a row
 * selects its code object). Units are read and decompiled only when they are expanded or
 * selected, so big folders and archives open at once; xxwidgets has no worker
 * for this, and decompiling one unit is a bounded library call. */
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

#include "ui.h"
#include "core.h"
#include "elements.h"

#include <xxwidgets/xxwidgets_forms.h>
#include <xxwidgets/xxwidgets_recent_files.h>
#include <xxwidgets/xxwidgets_codeview.h>
#include <xxwidgets/codeview/xxwidgets_code_python.h>

#include <ctype.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#define UI_MIN_WIDTH 90
#define UI_MIN_HEIGHT 24
#define UI_TREE_TEXT 320
#define UI_MAX_ROWS 2000000u

enum {
    ACT_NONE = 0,
    ACT_OPEN_FILE = 1,
    ACT_OPEN_FOLDER,
    ACT_LOAD,
    ACT_RELOAD,
    ACT_SAVE,
    ACT_SAVE_ALL,
    ACT_QUIT,
    ACT_COPY_LINE,
    ACT_COPY_VIEW,
    ACT_FIND,
    ACT_FIND_NEXT,
    ACT_TAB_SOURCE, /* one per tab, in tab order */
    ACT_TAB_IL,
    ACT_TAB_DISASM,
    ACT_TAB_ELEMENTS,
    ACT_TAB_INFO,
    ACT_TAB_SYMBOLS,
    ACT_ABOUT,
    ACT_SELECT,
    ACT_SYMBOL_SELECT,
    ACT_DISASM_CARET,
    ACT_SOURCE_CARET,  /* the Python view's caret moved: highlight the element */
    ACT_ELEMENT_MENU,  /* context menu of the element at the caret */
    ACT_ELEMENT_INFO,
    ACT_RENAME,
    ACT_SET_TYPE,
    ACT_ADD_PARAMETER,
    ACT_GO_DEFINITION,
    ACT_NEXT_REFERENCE,
    ACT_ELEMENT_ROW,   /* Elements table row activated */
    ACT_REVERT,
    ACT_RECENT_DIALOG, /* the Recent files list (Ctrl+R; the terminal's way in) */
    ACT_RECENT_CLEAR,
    ACT_RECENT_FIRST = 1000 /* ACT_RECENT_FIRST + i opens recent file i */
};

enum { TAB_SOURCE = 0, TAB_IL, TAB_DISASM, TAB_ELEMENTS, TAB_INFO, TAB_SYMBOLS, TAB_COUNT };

/* Source and Disassembly are code views, Info and Symbols are tables. */
#define IS_CODE_TAB(tab) ((tab) == TAB_SOURCE || (tab) == TAB_IL || (tab) == TAB_DISASM)
#define SYMBOL_COLUMNS 5
#define ELEMENT_COLUMNS 6
#define TABS_WIDTH 67 /* six tab buttons and their gaps */

/* Line marker colors (light, dark). */
#define MARK_CODE_LIGHT 0xE3EEFFu       /* lines of the selected code object */
#define MARK_CODE_DARK 0x1C2A40u
#define MARK_CURRENT_LIGHT 0xC9DCFFu    /* its first (definition) line */
#define MARK_CURRENT_DARK 0x2A4470u
#define MARK_FALLBACK_LIGHT 0xFFE9D2u   /* # FALLBACK blocks */
#define MARK_FALLBACK_DARK 0x45301Au
#define MARK_INCOMPLETE_LIGHT 0xFFD9D9u /* # INCOMPLETE header */
#define MARK_INCOMPLETE_DARK 0x4A2020u

typedef struct view_rows {
    char *text;         /* owned storage the cells point into */
    const char **cells; /* rows * columns */
    size_t rows, columns;
} view_rows;

typedef struct ui_state {
    xxwidgets_app *app;
    xxwidgets_backend backend;
    xxwidgets_widget *window, *path, *open_file, *open_folder, *load, *tree, *splitter, *status;
    xxwidgets_widget *tabs[TAB_COUNT], *views[TAB_COUNT], *find_label, *find, *find_next, *copy, *save, *save_all;
    cxpd_input *input;
    char *input_path;
    uint32_t magic;
    int tab, running, pending, smoke, left;
    size_t unit, code;                  /* selection, SIZE_MAX none */
    size_t shown_unit[TAB_COUNT], shown_code[TAB_COUNT];
    view_rows rows[TAB_COUNT];          /* Info table rows */
    xxwidgets_code_marker *markers;     /* [0] selected code object, then fallback blocks */
    size_t fallback_count, marker_capacity;
    char *item_text;                    /* tree callback text pages */
    size_t item_capacity;
    char *pending_path;
    uint64_t *dis_addresses;            /* Disassembly view line -> instruction file offset */
    size_t dis_lines;
    size_t linked_line;                 /* Source line marked from the Disassembly caret, 0 none */
    uint32_t linked_original;           /* its original line */
    /* elements of the shown unit: tokens of the Python view, the highlighted
     * element (by GUID, so it survives edits), the context menu anchor */
    xxwidgets_code_token *tokens;
    size_t token_count, token_capacity;
    size_t *row_elements;               /* Elements table row -> element */
    char highlight_guid[CXPD_GUID_SIZE];
    int menu_x, menu_y;
    size_t edits;                       /* edits made in this session (status) */
    xxwidgets_recent_files *recent;     /* most recent first; NULL in smoke tests */
    char recent_path[4096];             /* where it is kept ("" not kept) */
} ui_state;

static void set_status(ui_state *ui, const char *format, ...)
{
    char text[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (ui->status) (void)xxwidgets_widget_set_text(ui->status, text);
}

static char *copy_string(const char *text)
{
    size_t size = strlen(text) + 1;
    char *copy = (char *)malloc(size);
    if (copy) memcpy(copy, text, size);
    return copy;
}

static char *control_text(xxwidgets_widget *widget)
{
    size_t size = 0;
    xxwidgets_status result = xxwidgets_widget_get_text(widget, NULL, 0, &size);
    char *text;
    if (result != XXWIDGETS_OK && result != XXWIDGETS_BUFFER_TOO_SMALL) return NULL;
    text = (char *)malloc(size ? size : 1);
    if (text && xxwidgets_widget_get_text(widget, text, size ? size : 1, NULL) != XXWIDGETS_OK) {
        free(text);
        text = NULL;
    }
    return text;
}

/* ------------------------------------------------------------- tree ids */

static uint64_t node_id(size_t unit, size_t code)
{
    return ((uint64_t)(unit + 1) << 32) | (uint64_t)(code + 1);
}

static void node_of(uint64_t id, size_t *unit, size_t *code)
{
    *unit = (size_t)(id >> 32) - 1;
    *code = (size_t)(id & 0xFFFFFFFFu) - 1;
}

static const xxwidgets_tree_color k_plain = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
static const xxwidgets_tree_color k_fallback = {0xB05A00u, UINT32_MAX, 0xFFB347u, UINT32_MAX};
static const xxwidgets_tree_color k_failed = {0xC00000u, UINT32_MAX, 0xFF6B6Bu, UINT32_MAX};

static xxwidgets_tree_color outcome_color(int outcome)
{
    return outcome == 1 ? k_fallback : outcome == 2 ? k_failed : k_plain;
}

static void code_label(ui_state *ui, size_t unit, size_t code, char *out, size_t size)
{
    const cxpd_code *c = cxpd_code_at(ui->input, unit, code);
    const char *mark = !c || c->outcome <= 0 ? "" : c->outcome == 1 ? "  [fallback]" : "  [failed]";
    if (!c) snprintf(out, size, "?");
    else if (c->first_line >= 0) snprintf(out, size, "%s  (line %d)%s", c->name, (int)c->first_line, mark);
    else snprintf(out, size, "%s%s", c->name, mark);
}

static void unit_label(ui_state *ui, size_t unit, char *out, size_t size)
{
    char release[16];
    cxpd_outcome outcome = cxpd_unit_outcome(ui->input, unit);
    if (cxpd_unit_loaded(ui->input, unit))
        snprintf(out, size, "%s  [%s%s%s]", cxpd_unit_name(ui->input, unit), cxpd_release_text(cxpd_unit_release(ui->input, unit), release, sizeof(release)),
                 outcome == CXPD_OUTCOME_PENDING ? "" : ", ", outcome == CXPD_OUTCOME_PENDING ? "" : cxpd_outcome_name(outcome));
    else if (cxpd_unit_error(ui->input, unit)[0]) snprintf(out, size, "%s  [not readable]", cxpd_unit_name(ui->input, unit));
    else snprintf(out, size, "%s", cxpd_unit_name(ui->input, unit));
}

static int ensure_items(ui_state *ui, size_t capacity)
{
    if (capacity <= ui->item_capacity) return 1;
    {
        char *grown = (char *)realloc(ui->item_text, capacity * UI_TREE_TEXT);
        if (!grown) return 0;
        ui->item_text = grown;
        ui->item_capacity = capacity;
    }
    return 1;
}

/* Lazy children: roots are units; a unit node stands for its module code
 * object, so its children are the code objects whose parent is 0. */
static size_t tree_children(void *user, uint64_t parent, size_t offset, xxwidgets_tree_item *items, size_t capacity, size_t *total)
{
    ui_state *ui = (ui_state *)user;
    size_t written = 0, i, seen = 0;
    *total = 0;
    if (!ui->input) return 0;
    if (!ensure_items(ui, capacity ? capacity : 1)) return SIZE_MAX;
    if (!parent) {
        size_t count = cxpd_unit_count(ui->input);
        *total = count;
        for (i = offset; i < count && written < capacity; ++i, ++written) {
            char *text = ui->item_text + written * UI_TREE_TEXT;
            unit_label(ui, i, text, UI_TREE_TEXT);
            items[written].id = node_id(i, 0);
            items[written].text = text;
            items[written].has_children = cxpd_unit_loaded(ui->input, i) ? cxpd_code_count(ui->input, i) > 1 : !cxpd_unit_error(ui->input, i)[0];
            items[written].color = cxpd_unit_outcome(ui->input, i) == CXPD_OUTCOME_FAILED ? k_failed
                                   : cxpd_unit_outcome(ui->input, i) == CXPD_OUTCOME_FALLBACK ? k_fallback
                                                                                              : k_plain;
        }
        return written;
    }
    {
        size_t unit, code, count;
        char error[256];
        node_of(parent, &unit, &code);
        if (unit >= cxpd_unit_count(ui->input)) return 0;
        if (cxpd_unit_load(ui->input, unit, error, sizeof(error)) != CXPD_OK) return 0;
        count = cxpd_code_count(ui->input, unit);
        for (i = 1; i < count; ++i) {
            const cxpd_code *c = cxpd_code_at(ui->input, unit, i);
            size_t k;
            int has_children = 0;
            if (c->parent != code) continue;
            if (seen++ < offset || written >= capacity) continue;
            for (k = i + 1; k < count && !has_children; ++k) has_children = cxpd_code_at(ui->input, unit, k)->parent == i;
            code_label(ui, unit, i, ui->item_text + written * UI_TREE_TEXT, UI_TREE_TEXT);
            items[written].id = node_id(unit, i);
            items[written].text = ui->item_text + written * UI_TREE_TEXT;
            items[written].has_children = has_children;
            items[written].color = outcome_color(c->outcome);
            ++written;
        }
        *total = seen;
    }
    return written;
}

/* ---------------------------------------------------------------- views */

static void free_rows(view_rows *rows)
{
    free(rows->text);
    free((void *)rows->cells);
    memset(rows, 0, sizeof(*rows));
}

/* Splits text into rows; without numbers each line is its cells separated
 * by tabs ("key\tvalue"), with a line-number column first when numbered.
 * Tabs past the last cell become spaces. */
static int build_rows(view_rows *rows, const char *text, size_t size, size_t columns, int numbered)
{
    size_t lines = 1, i, row = 0, digits_size;
    char *p, *storage;
    free_rows(rows);
    for (i = 0; i < size; ++i)
        if (text[i] == '\n') ++lines;
    if (size && text[size - 1] == '\n') --lines;
    if (lines > UI_MAX_ROWS) lines = UI_MAX_ROWS;
    /* expanded tabs and line numbers need room: copy with slack per line */
    digits_size = numbered ? 12 : 0;
    if (size > (SIZE_MAX - lines * (digits_size + 1)) / 4) return 0;
    storage = (char *)malloc(size * 4 + lines * (digits_size + 2) + 2);
    rows->cells = (const char **)calloc(lines * columns + 1, sizeof(char *));
    if (!storage || !rows->cells) {
        free(storage);
        free((void *)rows->cells);
        rows->cells = NULL;
        return 0;
    }
    rows->text = storage;
    rows->columns = columns;
    p = storage;
    for (i = 0; i < size && row < lines;) {
        size_t end = i, column = 0, k, cell = numbered ? 1 : 0;
        const char *cell_start;
        while (end < size && text[end] != '\n') ++end;
        if (numbered) {
            int written = snprintf(p, digits_size, "%zu", row + 1);
            rows->cells[row * columns] = p;
            p += written + 1;
        }
        cell_start = p;
        for (k = numbered ? 1 : 0; k < columns; ++k) rows->cells[row * columns + k] = NULL;
        rows->cells[row * columns + (numbered ? 1 : 0)] = cell_start;
        column = 0;
        for (k = i; k < end; ++k) {
            char c = text[k];
            if (c == '\r') continue;
            if (c == '\t') {
                if (!numbered && cell + 1 < columns) { /* the next cell */
                    *p++ = 0;
                    rows->cells[row * columns + ++cell] = p;
                    column = 0;
                    continue;
                }
                do {
                    *p++ = ' ';
                } while (++column % 4);
                continue;
            }
            *p++ = c;
            ++column;
        }
        *p++ = 0;
        for (k = 0; k < columns; ++k)
            if (!rows->cells[row * columns + k]) rows->cells[row * columns + k] = p - 1; /* "" */
        ++row;
        i = end + 1;
    }
    if (!size) {
        /* one empty row keeps the table consistent */
        row = 0;
    }
    rows->rows = row;
    return 1;
}

static void show_rows(ui_state *ui, int tab, int select)
{
    view_rows *rows = &ui->rows[tab];
    xxwidgets_status status = xxwidgets_table_set_rows(ui->views[tab], rows->cells, rows->rows);
    if (status != XXWIDGETS_OK) set_status(ui, "Cannot show the view: %s", xxwidgets_status_string(status));
    else if (select >= 0 && (size_t)select < rows->rows) (void)xxwidgets_widget_set_value(ui->views[tab], select);
}

/* Sets a code view's text. Text the view refuses (over 8 MiB or not valid
 * UTF-8) is replaced by a note, so the view never keeps stale text. */
static int set_code_text(xxwidgets_widget *view, const char *text, const char *what)
{
    char note[256];
    xxwidgets_status status = xxwidgets_codeview_set_text(view, text ? text : "");
    if (status == XXWIDGETS_OK) return 1;
    snprintf(note, sizeof(note), "# The %s cannot be shown in this view (%s: over 8 MiB or not valid UTF-8).\n# Save source as / the console still give it.\n",
             what, xxwidgets_status_string(status));
    (void)xxwidgets_codeview_set_text(view, note);
    return 0;
}

/* One-based line of a code view: start, length (no LF) and indentation. */
static const char *code_line(xxwidgets_widget *view, size_t line, size_t *length, size_t *indent)
{
    const char *text = xxwidgets_codeview_text(view);
    size_t offset = 0, n = 0, i = 0;
    if (!text || xxwidgets_codeview_line_range(view, line, &offset, &n) != XXWIDGETS_OK) return NULL;
    while (i < n && (text[offset + i] == ' ' || text[offset + i] == '\t')) ++i;
    *length = n;
    *indent = i;
    return text + offset;
}

static int has_prefix(const char *text, size_t length, const char *prefix)
{
    size_t n = strlen(prefix);
    return length >= n && !memcmp(text, prefix, n);
}

static int is_definition(const char *text, size_t length)
{
    return has_prefix(text, length, "def ") || has_prefix(text, length, "class ") || has_prefix(text, length, "async def ");
}

static int reserve_markers(ui_state *ui, size_t count)
{
    xxwidgets_code_marker *grown;
    size_t capacity;
    if (count <= ui->marker_capacity) return 1;
    capacity = ui->marker_capacity ? ui->marker_capacity * 2 : 16;
    while (capacity < count) capacity *= 2;
    grown = (xxwidgets_code_marker *)realloc(ui->markers, capacity * sizeof(*grown));
    if (!grown) return 0;
    ui->markers = grown;
    ui->marker_capacity = capacity;
    return 1;
}

/* Last line of a "# FALLBACK" block that starts at line first with
 * indentation depth: the stub's comments, "...", "if False:" guards, (header)
 * a detached definition header right below it and everything indented deeper.
 * The next "# FALLBACK" or "# detached definition" comment at the same depth
 * starts something else. */
static size_t fallback_block_end(xxwidgets_widget *view, size_t first, size_t depth, size_t lines, int header)
{
    size_t line, last = first, length, indent;
    for (line = first + 1; line <= lines; ++line) {
        const char *p = code_line(view, line, &length, &indent), *q;
        size_t n;
        if (!p) break;
        if (indent == length) continue; /* blank */
        if (indent > depth) {
            last = line;
            continue;
        }
        if (indent < depth) break;
        q = p + indent;
        n = length - indent;
        if (has_prefix(q, n, "# FALLBACK") || has_prefix(q, n, "# detached definition")) break;
        if (q[0] == '#' || (n == 3 && !memcmp(q, "...", 3)) || has_prefix(q, n, "if False:") || (header && line == first + 1 && is_definition(q, n))) {
            last = line;
            continue;
        }
        break;
    }
    return last;
}

/* Markers for the "# INCOMPLETE" header and every "# FALLBACK" block of the
 * source view, kept after markers[0] (the selected code object). */
static void scan_fallbacks(ui_state *ui)
{
    xxwidgets_widget *view = ui->views[TAB_SOURCE];
    size_t lines = xxwidgets_codeview_line_count(view), line, length, indent;
    ui->fallback_count = 0;
    if (!reserve_markers(ui, 1)) return;
    for (line = 1; line <= lines && ui->fallback_count < 65534; ++line) {
        const char *p = code_line(view, line, &length, &indent);
        xxwidgets_code_marker marker[2];
        size_t count = 1;
        if (!p) break;
        if (has_prefix(p + indent, length - indent, "# INCOMPLETE")) {
            /* the header; a module whose own body is the fallback stub
             * continues with the stub's comments right below it */
            size_t end = fallback_block_end(view, line, indent, lines, 0);
            marker[0] = (xxwidgets_code_marker){line, line, MARK_INCOMPLETE_LIGHT, MARK_INCOMPLETE_DARK};
            if (end > line) marker[count++] = (xxwidgets_code_marker){line + 1, end, MARK_FALLBACK_LIGHT, MARK_FALLBACK_DARK};
        } else if (has_prefix(p + indent, length - indent, "# FALLBACK"))
            marker[0] = (xxwidgets_code_marker){line, fallback_block_end(view, line, indent, lines, 1), MARK_FALLBACK_LIGHT, MARK_FALLBACK_DARK};
        else continue;
        if (!reserve_markers(ui, ui->fallback_count + 1 + count)) break;
        memcpy(ui->markers + 1 + ui->fallback_count, marker, count * sizeof(*marker));
        ui->fallback_count += count;
    }
}

/* Lines of the definition starting at line first: decorators right above it
 * at the same indentation, then every line indented deeper. */
static void definition_block(xxwidgets_widget *view, size_t first, size_t *start, size_t *last)
{
    size_t lines = xxwidgets_codeview_line_count(view), line, length, indent, depth;
    const char *p = code_line(view, first, &length, &depth);
    *start = *last = first;
    if (!p) return;
    while (*start > 1 && (p = code_line(view, *start - 1, &length, &indent)) != NULL && indent == depth && indent < length && p[indent] == '@') --*start;
    for (line = first + 1; line <= lines; ++line) {
        if (!(p = code_line(view, line, &length, &indent))) break;
        if (indent == length) continue;
        if (indent <= depth) break;
        *last = line;
    }
}

/* Scrolls the source to the selected code object's definition and marks its
 * lines (lambdas and comprehensions: the enclosing definition); the module or
 * an object without a source line clears the selection markers and goes to
 * line 1. Fallback markers stay. */
static void show_code_object(ui_state *ui)
{
    xxwidgets_widget *view = ui->views[TAB_SOURCE];
    size_t code = ui->code == SIZE_MAX ? 0 : ui->code, start, last;
    long line = code ? cxpd_source_line(ui->input, ui->unit, code) : -1;
    size_t first = line >= 0 ? (size_t)line + 1 : 0;
    if (first && first <= xxwidgets_codeview_line_count(view) && ui->markers) {
        xxwidgets_code_marker current = {first, first, MARK_CURRENT_LIGHT, MARK_CURRENT_DARK};
        definition_block(view, first, &start, &last);
        ui->markers[0] = (xxwidgets_code_marker){start, last, MARK_CODE_LIGHT, MARK_CODE_DARK};
        (void)xxwidgets_codeview_set_markers(view, ui->markers, ui->fallback_count + 1);
        (void)xxwidgets_codeview_set_current_marker(view, &current);
        (void)xxwidgets_codeview_go_to_line(view, first);
        (void)xxwidgets_codeview_set_first_visible_line(view, start);
    } else {
        (void)xxwidgets_codeview_set_markers(view, ui->markers ? ui->markers + 1 : NULL, ui->markers ? ui->fallback_count : 0);
        (void)xxwidgets_codeview_set_current_marker(view, NULL);
        (void)xxwidgets_codeview_go_to_line(view, 1);
    }
}

static void select_tab(ui_state *ui, int tab)
{
    int i;
    ui->tab = tab;
    for (i = 0; i < TAB_COUNT; ++i) {
        char label[32];
        static const char *const names[TAB_COUNT] = {"Python", "IL", "Disassembly", "Elements", "Info", "Symbols"};
        snprintf(label, sizeof(label), i == tab ? "[%s]" : "%s", names[i]);
        (void)xxwidgets_widget_set_text(ui->tabs[i], label);
        (void)xxwidgets_widget_set_visible(ui->views[i], i == tab);
    }
}

static void update_status(ui_state *ui)
{
    char release[16];
    size_t structured = 0, fallback = 0, failed = 0;
    const cxpd_code *code;
    cxpd_outcome outcome;
    if (!ui->input || ui->unit == SIZE_MAX) {
        set_status(ui, ui->input ? "%zu units. Select one to decompile it." : "Open a .pyc file, a folder or an archive (Ctrl+O).",
                   ui->input ? cxpd_unit_count(ui->input) : (size_t)0);
        return;
    }
    outcome = cxpd_unit_outcome(ui->input, ui->unit);
    cxpd_unit_counts(ui->input, ui->unit, &structured, &fallback, &failed);
    code = cxpd_code_at(ui->input, ui->unit, ui->code);
    cxpd_release_text(cxpd_unit_release(ui->input, ui->unit), release, sizeof(release));
    if (outcome == CXPD_OUTCOME_FAILED)
        set_status(ui, "Python %s | %s | FAILED: %s", release, cxpd_unit_name(ui->input, ui->unit), cxpd_unit_diagnostic(ui->input, ui->unit));
    else if (outcome == CXPD_OUTCOME_FALLBACK)
        set_status(ui, "Python %s | %s | FALLBACK: %zu structured, %zu fallback, %zu failed | %s%s%s", release, cxpd_unit_name(ui->input, ui->unit), structured,
                   fallback, failed, code ? code->qualname : "", code && code->outcome > 0 ? " - " : "", code && code->outcome > 0 ? code->reason : "");
    else if (outcome == CXPD_OUTCOME_PROVEN)
        set_status(ui, "Python %s | %s | proven: %zu code objects | %s", release, cxpd_unit_name(ui->input, ui->unit), structured, code ? code->qualname : "");
    else set_status(ui, "Python %s | %s | %s", release, cxpd_unit_name(ui->input, ui->unit), cxpd_unit_error(ui->input, ui->unit));
}

static void clear_view(ui_state *ui, int tab)
{
    if (IS_CODE_TAB(tab)) {
        (void)xxwidgets_codeview_set_text(ui->views[tab], "");
        if (tab == TAB_SOURCE) ui->fallback_count = 0;
    } else {
        free_rows(&ui->rows[tab]);
        show_rows(ui, tab, -1);
    }
}

static void apply_tokens(ui_state *ui);

/* Puts the unit's decompiled source into the Source view when it shows
 * another unit (fallback markers rescanned, selection markers pending). */
static void ensure_source(ui_state *ui)
{
    if (ui->shown_unit[TAB_SOURCE] != ui->unit) {
        size_t size = 0;
        const char *source;
        cxpd_text text;
        cxpd_text_init(&text);
        (void)cxpd_unit_decompile(ui->input, ui->unit, 0);
        source = cxpd_unit_source(ui->input, ui->unit, &size);
        if (!source) cxpd_text_printf(&text, "# decompile failed: %s\n", cxpd_unit_diagnostic(ui->input, ui->unit));
        (void)set_code_text(ui->views[TAB_SOURCE], source ? source : text.data, "source");
        scan_fallbacks(ui);
        ui->highlight_guid[0] = 0;
        apply_tokens(ui);
        ui->shown_unit[TAB_SOURCE] = ui->unit;
        ui->shown_code[TAB_SOURCE] = SIZE_MAX;
        cxpd_text_free(&text);
    }
    if (ui->shown_code[TAB_SOURCE] != ui->code) {
        show_code_object(ui);
        ui->shown_code[TAB_SOURCE] = ui->code;
        ui->linked_line = 0;
    }
}

/* Symbols table of the unit: one row per xxsymbols symbol, or one row with
 * the reason the unit has none. */
static void build_symbols(ui_state *ui)
{
    cxpd_text text;
    char error[512];
    size_t i, count;
    cxpd_text_init(&text);
    if (cxpd_symbols_load(ui->input, ui->unit, error, sizeof(error)) != CXPD_SYM_OK)
        cxpd_text_printf(&text, "-\t-\tno symbols: %s\t\t\n", error);
    count = cxpd_symbol_count(ui->input, ui->unit);
    for (i = 0; i < count; ++i) {
        const cxpd_symbol *s = cxpd_symbol_at(ui->input, ui->unit, i);
        cxpd_text_printf(&text, "0x%08" PRIX64 "-0x%08" PRIX64 "\t%" PRIu64 "\t%s\t%s\t", s->address, s->address + s->size, s->size, s->qualname, s->file);
        if (s->first_line >= 0) cxpd_text_printf(&text, "%d\n", (int)s->first_line);
        else cxpd_text_puts(&text, "?\n");
    }
    build_rows(&ui->rows[TAB_SYMBOLS], text.data ? text.data : "", text.size, SYMBOL_COLUMNS, 0);
    show_rows(ui, TAB_SYMBOLS, -1);
    cxpd_text_free(&text);
}

static void refresh_view(ui_state *ui);
static void refresh_tree(ui_state *ui);
/* ------------------------------------------------------------- elements */

#define NO_ELEMENT CXPD_NO_ELEMENT

/* Tokens of the Python view: every reference of every element (one token
 * per place: "x += 1" has a store and a load at the same bytes), id =
 * element index + 1, the definition flagged. The highlight follows the
 * remembered GUID. */
static void apply_tokens(ui_state *ui)
{
    xxwidgets_widget *view = ui->views[TAB_SOURCE];
    size_t count, i, r, n = 0, total = 0, highlight = NO_ELEMENT;
    char error[256];
    ui->token_count = 0;
    (void)xxwidgets_codeview_set_tokens(view, NULL, 0);
    if (!ui->input || ui->unit == SIZE_MAX || cxpd_elem_build(ui->input, ui->unit, error, sizeof(error)) != CXPD_OK) {
        (void)xxwidgets_codeview_set_highlight(view, 0);
        return;
    }
    count = cxpd_elem_count(ui->input, ui->unit);
    for (i = 1; i < count; ++i) total += cxpd_elem_at(ui->input, ui->unit, i)->ref_count;
    if (total > ui->token_capacity) {
        xxwidgets_code_token *bigger = (xxwidgets_code_token *)realloc(ui->tokens, total * sizeof(*bigger));
        if (!bigger) return;
        ui->tokens = bigger;
        ui->token_capacity = total;
    }
    for (i = 1; i < count; ++i) {
        const cxpd_elem *e = cxpd_elem_at(ui->input, ui->unit, i);
        for (r = 0; r < e->ref_count; ++r) {
            ui->tokens[n].offset = e->refs[r].offset;
            ui->tokens[n].length = e->refs[r].length;
            ui->tokens[n].id = (uint64_t)i + 1;
            ui->tokens[n].flags = r == e->definition ? XXWIDGETS_CODE_TOKEN_DEFINITION : 0;
            ++n;
        }
        if (ui->highlight_guid[0] && !strcmp(e->guid, ui->highlight_guid)) highlight = i;
    }
    /* text order; one token per place (the definition wins) */
    for (i = 1; i < n; ++i) {
        xxwidgets_code_token t = ui->tokens[i];
        size_t k = i;
        while (k > 0 && (ui->tokens[k - 1].offset > t.offset || (ui->tokens[k - 1].offset == t.offset && ui->tokens[k - 1].flags < t.flags))) {
            ui->tokens[k] = ui->tokens[k - 1];
            --k;
        }
        ui->tokens[k] = t;
    }
    for (i = 0, r = 0; i < n; ++i)
        if (!r || ui->tokens[i].offset >= ui->tokens[r - 1].offset + ui->tokens[r - 1].length) ui->tokens[r++] = ui->tokens[i];
    ui->token_count = r;
    if (xxwidgets_codeview_set_tokens(view, ui->tokens, ui->token_count) != XXWIDGETS_OK) ui->token_count = 0;
    (void)xxwidgets_codeview_set_highlight(view, highlight != NO_ELEMENT ? (uint64_t)highlight + 1 : 0);
}

/* The element at the Python view's caret, NO_ELEMENT none. */
static size_t caret_element(ui_state *ui)
{
    xxwidgets_code_token token;
    if (!ui->input || ui->unit == SIZE_MAX || !ui->token_count) return NO_ELEMENT;
    if (xxwidgets_codeview_token_at(ui->views[TAB_SOURCE], xxwidgets_codeview_cursor(ui->views[TAB_SOURCE]), &token) != XXWIDGETS_OK) return NO_ELEMENT;
    return (size_t)token.id - 1;
}

static void element_status(ui_state *ui, size_t element)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    if (!e) return;
    set_status(ui, "%s %s | %zu reference%s%s%s | %s%s", cxpd_elem_kind_name(e->kind), e->path, e->ref_count, e->ref_count == 1 ? "" : "s",
               e->type ? " | type " : "", e->type ? e->type : "", e->guid, cxpd_unit_edited(ui->input, ui->unit) ? " | edited" : "");
}

/* Highlights every reference of an element (NO_ELEMENT clears it). */
static void highlight_element(ui_state *ui, size_t element)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    if (e) snprintf(ui->highlight_guid, sizeof(ui->highlight_guid), "%s", e->guid);
    else ui->highlight_guid[0] = 0;
    (void)xxwidgets_codeview_set_highlight(ui->views[TAB_SOURCE], e ? (uint64_t)element + 1 : 0);
    if (e) element_status(ui, element);
}

static void source_caret(ui_state *ui)
{
    size_t element = caret_element(ui);
    if (element != NO_ELEMENT) highlight_element(ui, element);
    else if (xxwidgets_codeview_highlight(ui->views[TAB_SOURCE])) {
        ui->highlight_guid[0] = 0;
        (void)xxwidgets_codeview_set_highlight(ui->views[TAB_SOURCE], 0);
        update_status(ui);
    }
}

/* Puts the caret on a reference of an element and highlights it. */
static void go_to_reference(ui_state *ui, size_t element, size_t ref)
{
    const cxpd_elem *e = cxpd_elem_at(ui->input, ui->unit, element);
    xxwidgets_widget *view = ui->views[TAB_SOURCE];
    if (!e || !e->ref_count) return;
    if (ref >= e->ref_count) ref = 0;
    select_tab(ui, TAB_SOURCE);
    refresh_view(ui);
    (void)xxwidgets_codeview_ensure_line_visible(view, e->refs[ref].line);
    (void)xxwidgets_codeview_set_selection(view, e->refs[ref].offset, e->refs[ref].length);
    highlight_element(ui, element);
}

static void go_to_definition(ui_state *ui, size_t element)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    if (!e || !e->ref_count) {
        set_status(ui, e ? "%s has no reference in the source." : "No element at the caret.", e ? e->path : "");
        return;
    }
    go_to_reference(ui, element, e->definition < e->ref_count ? e->definition : 0);
}

/* The next reference after the caret (wraps). */
static void next_reference(ui_state *ui, size_t element)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    size_t caret = xxwidgets_codeview_cursor(ui->views[TAB_SOURCE]), r;
    if (!e || !e->ref_count) {
        set_status(ui, "No element at the caret.");
        return;
    }
    for (r = 0; r < e->ref_count; ++r)
        if (e->refs[r].offset >= caret) break;
    go_to_reference(ui, element, r < e->ref_count ? r : 0);
}

/* The Python view after an edit of the unit's source: same first visible
 * line and caret line, fallback markers and tokens rebuilt. */
static void reload_edited_source(ui_state *ui)
{
    xxwidgets_widget *view = ui->views[TAB_SOURCE];
    size_t first = xxwidgets_codeview_first_visible_line(view), line = xxwidgets_codeview_current_line(view), size = 0;
    const char *source = cxpd_unit_source(ui->input, ui->unit, &size);
    (void)set_code_text(view, source ? source : "", "source");
    scan_fallbacks(ui);
    ui->shown_unit[TAB_SOURCE] = ui->unit;
    ui->shown_code[TAB_SOURCE] = SIZE_MAX;
    (void)xxwidgets_codeview_set_markers(view, ui->markers ? ui->markers + 1 : NULL, ui->markers ? ui->fallback_count : 0);
    ui->shown_code[TAB_SOURCE] = ui->code;
    apply_tokens(ui);
    if (line) (void)xxwidgets_codeview_go_to_line(view, line);
    if (first) (void)xxwidgets_codeview_set_first_visible_line(view, first);
    ui->shown_unit[TAB_ELEMENTS] = SIZE_MAX;
    refresh_tree(ui);
}

/* Shows the edit's messages; returns nonzero when the edit was made. */
static int finish_edit(ui_state *ui, cxpd_status status, cxpd_text *messages, const char *what, int interactive)
{
    if (status == CXPD_OK) {
        ++ui->edits;
        reload_edited_source(ui);
        if (ui->highlight_guid[0]) {
            size_t element = cxpd_elem_find(ui->input, ui->unit, ui->highlight_guid);
            if (element != NO_ELEMENT) element_status(ui, element);
        } else
            set_status(ui, "%s done.", what);
        return 1;
    }
    if (interactive && messages->size) (void)xxwidgets_text_dialog(ui->window, what, messages->data);
    set_status(ui, "%s refused: %s", what, messages->size ? messages->data : "the edit could not be made");
    return 0;
}

/* Edits by GUID: the scripting surface the dialogs and the smoke test use. */
static int edit_rename(ui_state *ui, size_t element, const char *name, int interactive)
{
    cxpd_text messages;
    cxpd_status status;
    int done;
    cxpd_text_init(&messages);
    status = cxpd_elem_rename_check(ui->input, ui->unit, element, name, &messages);
    if (status == CXPD_OK && interactive && messages.size) {
        int accepted = 0;
        cxpd_text_puts(&messages, "\nRename anyway?");
        if (xxwidgets_question_dialog(ui->window, "Rename", messages.data, "Rename", "Cancel", &accepted) != XXWIDGETS_OK || !accepted) {
            cxpd_text_free(&messages);
            set_status(ui, "Rename cancelled.");
            return 0;
        }
    }
    messages.size = 0;
    if (messages.data) messages.data[0] = 0;
    if (status == CXPD_OK) status = cxpd_elem_rename(ui->input, ui->unit, element, name, &messages);
    else (void)cxpd_elem_rename_check(ui->input, ui->unit, element, name, &messages);
    done = finish_edit(ui, status, &messages, "Rename", interactive);
    cxpd_text_free(&messages);
    return done;
}

enum { EDIT_TYPE = 1, EDIT_RETURN, EDIT_DEFAULT, EDIT_REMOVE, EDIT_ADD };

static int edit_element(ui_state *ui, int what, size_t element, const char *a, const char *b, const char *c, int flag, int interactive)
{
    cxpd_text messages;
    cxpd_status status;
    const char *title = what == EDIT_TYPE ? "Change type" : what == EDIT_RETURN ? "Change return type" : what == EDIT_DEFAULT ? "Set default"
                        : what == EDIT_REMOVE ? "Remove parameter" : "Add parameter";
    int done;
    cxpd_text_init(&messages);
    switch (what) {
        case EDIT_TYPE: status = cxpd_elem_set_type(ui->input, ui->unit, element, a, &messages); break;
        case EDIT_RETURN: status = cxpd_elem_set_return_type(ui->input, ui->unit, element, a, &messages); break;
        case EDIT_DEFAULT: status = cxpd_elem_set_default(ui->input, ui->unit, element, a, &messages); break;
        case EDIT_REMOVE: status = cxpd_elem_remove_parameter(ui->input, ui->unit, element, &messages); break;
        default: status = cxpd_elem_add_parameter(ui->input, ui->unit, element, a, b, c, flag, &messages); break;
    }
    done = finish_edit(ui, status, &messages, title, interactive);
    if (done && interactive && messages.size) set_status(ui, "%s done; %s", title, messages.data);
    cxpd_text_free(&messages);
    return done;
}

static void ask_rename(ui_state *ui, size_t element)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    char name[256];
    xxwidgets_form_field field = {"New name", name, sizeof(name), 0, 0};
    int accepted = 0;
    char title[300];
    if (!e) {
        set_status(ui, "No element at the caret to rename.");
        return;
    }
    snprintf(name, sizeof(name), "%s", e->name);
    snprintf(title, sizeof(title), "Rename %s %s", cxpd_elem_kind_name(e->kind), e->path);
    if (xxwidgets_form_dialog(ui->window, title, &field, 1, &accepted) != XXWIDGETS_OK || !accepted) return;
    (void)edit_rename(ui, element, name, 1);
}

static void ask_type(ui_state *ui, size_t element, int what)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    char value[512];
    xxwidgets_form_field field = {what == EDIT_DEFAULT ? "Default (empty removes it)" : "Type (empty removes it)", value, sizeof(value), 0, 0};
    int accepted = 0;
    char title[300];
    if (!e) return;
    snprintf(value, sizeof(value), "%s", what == EDIT_DEFAULT ? (e->default_text ? e->default_text : "") : (e->type ? e->type : ""));
    snprintf(title, sizeof(title), "%s of %s", what == EDIT_DEFAULT ? "Default" : what == EDIT_RETURN ? "Return type" : "Type", e->path);
    if (xxwidgets_form_dialog(ui->window, title, &field, 1, &accepted) != XXWIDGETS_OK || !accepted) return;
    (void)edit_element(ui, what, element, value, NULL, NULL, 0, 1);
}

static void ask_add_parameter(ui_state *ui, size_t element)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    char name[256] = "", type[512] = "", value[512] = "", title[300];
    xxwidgets_form_field fields[4] = {{"Name", name, sizeof(name), 0, 0},
                                      {"Type (optional)", type, sizeof(type), 0, 0},
                                      {"Default (optional)", value, sizeof(value), 0, 0},
                                      {"Keyword-only", NULL, 0, 1, 0}};
    int accepted = 0;
    if (!e) return;
    snprintf(title, sizeof(title), "Add parameter to %s", e->path);
    if (xxwidgets_form_dialog(ui->window, title, fields, 4, &accepted) != XXWIDGETS_OK || !accepted) return;
    (void)edit_element(ui, EDIT_ADD, element, name, type[0] ? type : NULL, value[0] ? value : NULL, fields[3].checked, 1);
}

static void show_element_info(ui_state *ui, size_t element)
{
    cxpd_text text;
    char title[300];
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    if (!e) {
        set_status(ui, "No element at the caret.");
        return;
    }
    cxpd_text_init(&text);
    (void)cxpd_elem_info(ui->input, ui->unit, element, 0, &text);
    snprintf(title, sizeof(title), "%s %s", cxpd_elem_kind_name(e->kind), e->path);
    (void)xxwidgets_text_dialog(ui->window, title, text.data ? text.data : "");
    cxpd_text_free(&text);
}

static void revert_edits(ui_state *ui)
{
    if (!ui->input || ui->unit == SIZE_MAX || !cxpd_unit_edited(ui->input, ui->unit)) {
        set_status(ui, "The unit has no edits.");
        return;
    }
    (void)cxpd_unit_revert(ui->input, ui->unit);
    reload_edited_source(ui);
    set_status(ui, "Edits of %s reverted.", cxpd_unit_name(ui->input, ui->unit));
}

/* Menu of the element at the caret. Items are "-" separators and '~'
 * prefixes for what does not apply; ids parallel the items. */
enum { M_INFO = 1, M_DEFINITION, M_NEXT, M_RENAME, M_TYPE, M_RETURN, M_DEFAULT, M_ADD, M_REMOVE, M_COPY_GUID, M_COPY_PATH, M_REVERT };

static size_t element_menu_items(ui_state *ui, size_t element, const char **items, int *ids, size_t capacity)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    size_t n = 0;
    int named = e && e->kind != CXPD_ELEM_MODULE && e->kind != CXPD_ELEM_LAMBDA && e->kind != CXPD_ELEM_COMPREHENSION && e->kind != CXPD_ELEM_BUILTIN &&
                e->kind != CXPD_ELEM_UNRESOLVED;
    int typed = e && (e->kind == CXPD_ELEM_PARAMETER || e->kind == CXPD_ELEM_LOCAL || e->kind == CXPD_ELEM_GLOBAL || e->kind == CXPD_ELEM_CLASS_ATTRIBUTE);
    int function = e && e->kind == CXPD_ELEM_FUNCTION;
    int parameter = e && e->kind == CXPD_ELEM_PARAMETER && !(e->flags & (CXPD_ELEM_F_VARARGS | CXPD_ELEM_F_VARKW));
#define ITEM(text, id, enabled)                                       \
    do {                                                              \
        if (n < capacity) {                                           \
            items[n] = (enabled) ? (text) : "~" text;                 \
            ids[n++] = (id);                                          \
        }                                                             \
    } while (0)
#define SEPARATOR()                    \
    do {                               \
        if (n < capacity) {            \
            items[n] = "-";            \
            ids[n++] = 0;              \
        }                              \
    } while (0)
    ITEM("Info\tCtrl+I", M_INFO, e != NULL);
    ITEM("Go to definition\tF12", M_DEFINITION, e && e->definition < e->ref_count);
    ITEM("Next reference\tShift+F12", M_NEXT, e && e->ref_count > 1);
    SEPARATOR();
    ITEM("Rename...\tF2", M_RENAME, named);
    ITEM("Change type...", M_TYPE, typed);
    ITEM("Change return type...", M_RETURN, function);
    ITEM("Set default...", M_DEFAULT, parameter);
    ITEM("Add parameter...", M_ADD, function);
    ITEM("Remove parameter", M_REMOVE, e && e->kind == CXPD_ELEM_PARAMETER);
    SEPARATOR();
    ITEM("Copy GUID", M_COPY_GUID, e != NULL);
    ITEM("Copy path", M_COPY_PATH, e != NULL);
    ITEM("Revert edits of the unit", M_REVERT, ui->input && ui->unit != SIZE_MAX && cxpd_unit_edited(ui->input, ui->unit));
#undef ITEM
#undef SEPARATOR
    /* the terminal's choice dialog has no columns: drop the shortcut hints */
    return n;
}

static void element_action(ui_state *ui, size_t element, int id)
{
    const cxpd_elem *e = element != NO_ELEMENT ? cxpd_elem_at(ui->input, ui->unit, element) : NULL;
    switch (id) {
        case M_INFO: show_element_info(ui, element); break;
        case M_DEFINITION: go_to_definition(ui, element); break;
        case M_NEXT: next_reference(ui, element); break;
        case M_RENAME: ask_rename(ui, element); break;
        case M_TYPE: ask_type(ui, element, EDIT_TYPE); break;
        case M_RETURN: ask_type(ui, element, EDIT_RETURN); break;
        case M_DEFAULT: ask_type(ui, element, EDIT_DEFAULT); break;
        case M_ADD: ask_add_parameter(ui, element); break;
        case M_REMOVE: {
            int accepted = 0;
            char question[400];
            if (!e) break;
            snprintf(question, sizeof(question), "Remove the parameter %s?", e->path);
            if (xxwidgets_question_dialog(ui->window, "Remove parameter", question, "Remove", "Cancel", &accepted) == XXWIDGETS_OK && accepted)
                (void)edit_element(ui, EDIT_REMOVE, element, NULL, NULL, NULL, 0, 1);
            break;
        }
        case M_COPY_GUID:
        case M_COPY_PATH:
            if (e && xxwidgets_clipboard_set_text(ui->window, id == M_COPY_GUID ? e->guid : e->path) == XXWIDGETS_OK)
                set_status(ui, "Copied %s.", id == M_COPY_GUID ? e->guid : e->path);
            break;
        case M_REVERT: revert_edits(ui); break;
        default: break;
    }
}

static void element_menu(ui_state *ui)
{
    const char *items[24];
    char *plain[24];
    int ids[24], selected = -1;
    size_t element, n, i;
    if (ui->tab != TAB_SOURCE || !ui->input || ui->unit == SIZE_MAX) return;
    element = caret_element(ui);
    if (element != NO_ELEMENT) highlight_element(ui, element);
    n = element_menu_items(ui, element, items, ids, 24);
    /* "Rename...\tF2" is shown "Rename...  (F2)" */
    for (i = 0; i < n; ++i) {
        const char *tab = strchr(items[i], '\t');
        plain[i] = NULL;
        if (tab) {
            size_t length = (size_t)(tab - items[i]);
            plain[i] = (char *)malloc(length + strlen(tab) + 8);
            if (plain[i]) {
                sprintf(plain[i], "%.*s  (%s)", (int)length, items[i], tab + 1);
                items[i] = plain[i];
            }
        }
    }
    if (ui->menu_x < 0) {
        /* from the keyboard: beside the caret line (cells in the terminal,
         * points of the window elsewhere) */
        size_t row = xxwidgets_codeview_current_line(ui->views[TAB_SOURCE]), first = xxwidgets_codeview_first_visible_line(ui->views[TAB_SOURCE]);
        size_t visible = row >= first ? row - first : 0;
        ui->menu_x = ui->backend == XXWIDGETS_BACKEND_TUI ? 8 : 60;
        ui->menu_y = ui->backend == XXWIDGETS_BACKEND_TUI ? (int)visible : (int)(visible * 16 + 16);
    }
    if (xxwidgets_popup_menu(ui->views[TAB_SOURCE], ui->menu_x, ui->menu_y, items, n, &selected) == XXWIDGETS_OK && selected >= 0 && (size_t)selected < n)
        element_action(ui, element, ids[selected]);
    for (i = 0; i < n; ++i) free(plain[i]);
}

/* Elements table: one row per element (the module first). */
static void build_elements(ui_state *ui)
{
    cxpd_text text;
    char error[256];
    size_t i, count, row = 0;
    cxpd_text_init(&text);
    free(ui->row_elements);
    ui->row_elements = NULL;
    if (cxpd_elem_build(ui->input, ui->unit, error, sizeof(error)) != CXPD_OK) {
        cxpd_text_printf(&text, "-\tno elements: %s\t\t\t\t\n", error[0] ? error : "the unit has no source");
    } else {
        count = cxpd_elem_count(ui->input, ui->unit);
        ui->row_elements = (size_t *)calloc(count ? count : 1, sizeof(size_t));
        for (i = 0; i < count; ++i) {
            const cxpd_elem *e = cxpd_elem_at(ui->input, ui->unit, i);
            cxpd_text_printf(&text, "%s\t%s\t%zu\t%u\t%s\t%s\n", cxpd_elem_kind_name(e->kind), e->path, e->ref_count, (unsigned)e->line, e->type ? e->type : "",
                             e->guid);
            if (ui->row_elements) ui->row_elements[row++] = i;
        }
    }
    build_rows(&ui->rows[TAB_ELEMENTS], text.data ? text.data : "", text.size, ELEMENT_COLUMNS, 0);
    show_rows(ui, TAB_ELEMENTS, -1);
    cxpd_text_free(&text);
}

static void element_row(ui_state *ui)
{
    int row = -1;
    if (!ui->input || ui->unit == SIZE_MAX || !ui->row_elements || xxwidgets_widget_get_value(ui->views[TAB_ELEMENTS], &row) != XXWIDGETS_OK || row < 0 ||
        (size_t)row >= ui->rows[TAB_ELEMENTS].rows)
        return;
    go_to_definition(ui, ui->row_elements[row]);
}

/* Builds the current tab for the selection when it is stale. */
static void refresh_view(ui_state *ui)
{
    int tab = ui->tab;
    cxpd_text text;
    if (!ui->input || ui->unit == SIZE_MAX) {
        clear_view(ui, tab);
        ui->shown_unit[tab] = ui->shown_code[tab] = SIZE_MAX;
        return;
    }
    cxpd_text_init(&text);
    if (tab == TAB_SOURCE) ensure_source(ui);
    else if (tab == TAB_SYMBOLS) {
        if (ui->shown_unit[tab] != ui->unit) {
            build_symbols(ui);
            ui->shown_unit[tab] = ui->unit;
            ui->shown_code[tab] = SIZE_MAX;
        }
        if (ui->shown_code[tab] != ui->code) {
            size_t symbol = ui->code == SIZE_MAX ? SIZE_MAX : cxpd_symbol_for_code(ui->input, ui->unit, ui->code);
            if (symbol != SIZE_MAX && symbol < ui->rows[tab].rows) (void)xxwidgets_widget_set_value(ui->views[tab], (int)symbol);
            ui->shown_code[tab] = ui->code;
        }
    } else if (tab == TAB_IL || tab == TAB_ELEMENTS) {
        /* per unit, not per code object */
        if (ui->shown_unit[tab] != ui->unit) {
            if (tab == TAB_IL) {
                (void)cxpd_unit_il(ui->input, ui->unit, &text);
                (void)set_code_text(ui->views[tab], text.data ? text.data : "", "IL");
            } else
                build_elements(ui);
            ui->shown_unit[tab] = ui->unit;
        }
        if (tab == TAB_ELEMENTS && ui->shown_code[tab] != ui->code && ui->row_elements) {
            size_t element = ui->code == SIZE_MAX ? SIZE_MAX : cxpd_elem_for_code(ui->input, ui->unit, ui->code), row;
            for (row = 0; element != SIZE_MAX && row < ui->rows[tab].rows; ++row)
                if (ui->row_elements[row] == element) {
                    (void)xxwidgets_widget_set_value(ui->views[tab], (int)row);
                    break;
                }
        }
        ui->shown_code[tab] = ui->code;
    } else if (ui->shown_unit[tab] != ui->unit || ui->shown_code[tab] != ui->code) {
        if (tab == TAB_DISASM) {
            free(ui->dis_addresses);
            ui->dis_addresses = NULL;
            ui->dis_lines = 0;
            (void)cxpd_disassemble_map(ui->input, ui->unit, ui->code, &text, &ui->dis_addresses, &ui->dis_lines);
            (void)set_code_text(ui->views[tab], text.data ? text.data : "", "disassembly");
        } else {
            (void)cxpd_describe(ui->input, ui->unit, SIZE_MAX, &text);
            if (ui->code != SIZE_MAX) {
                cxpd_text_puts(&text, "\t\nCode object\t\n");
                (void)cxpd_describe(ui->input, ui->unit, ui->code, &text);
            }
            build_rows(&ui->rows[tab], text.data ? text.data : "", text.size, 2, 0);
            show_rows(ui, tab, 0);
        }
        ui->shown_unit[tab] = ui->unit;
        ui->shown_code[tab] = ui->code;
    }
    cxpd_text_free(&text);
    update_status(ui);
}

static void invalidate_views(ui_state *ui)
{
    int i;
    for (i = 0; i < TAB_COUNT; ++i) ui->shown_unit[i] = ui->shown_code[i] = SIZE_MAX;
}

/* Tree labels show decompile outcomes once known. */
static void refresh_tree(ui_state *ui)
{
    (void)xxwidgets_treeview_source_refresh(ui->tree);
}

static void select_node(ui_state *ui, size_t unit, size_t code)
{
    char error[256];
    int was_decompiled;
    if (!ui->input || unit >= cxpd_unit_count(ui->input)) return;
    was_decompiled = cxpd_unit_outcome(ui->input, unit) != CXPD_OUTCOME_PENDING;
    (void)cxpd_unit_load(ui->input, unit, error, sizeof(error));
    ui->unit = unit;
    ui->code = code < cxpd_code_count(ui->input, unit) ? code : (cxpd_code_count(ui->input, unit) ? 0 : SIZE_MAX);
    (void)cxpd_unit_decompile(ui->input, unit, 0);
    refresh_view(ui);
    if (!was_decompiled && !ui->smoke) refresh_tree(ui);
}

/* Selects a code object's node in the tree (its ancestors expanded). */
static void select_tree_node(ui_state *ui, size_t unit, size_t code)
{
    uint64_t path[64];
    size_t chain[64], depth = 0, count = 0, c;
    const cxpd_code *object;
    path[count++] = node_id(unit, 0);
    for (c = code; c != 0 && c != CXPD_NO_PARENT && depth < 63 && (object = cxpd_code_at(ui->input, unit, c)) != NULL; c = object->parent) chain[depth++] = c;
    while (depth) path[count++] = node_id(unit, chain[--depth]);
    (void)xxwidgets_treeview_source_select(ui->tree, path, count);
}

/* A Symbols row: select its code object in the tree and the views. */
static void select_symbol_row(ui_state *ui)
{
    int row = -1;
    const cxpd_symbol *symbol;
    if (!ui->input || ui->unit == SIZE_MAX || xxwidgets_widget_get_value(ui->views[TAB_SYMBOLS], &row) != XXWIDGETS_OK || row < 0) return;
    symbol = cxpd_symbol_at(ui->input, ui->unit, (size_t)row);
    if (!symbol || symbol->code == SIZE_MAX) return;
    select_tree_node(ui, ui->unit, symbol->code);
    if (symbol->code != ui->code) select_node(ui, ui->unit, symbol->code);
}

/* The Disassembly caret line's instruction: its xxsymbols line row marks the
 * matching line of the Source view with the current marker. Returns the
 * Source line marked, 0 when none. */
static size_t link_disassembly_caret(ui_state *ui)
{
    xxwidgets_widget *view = ui->views[TAB_DISASM], *source = ui->views[TAB_SOURCE];
    size_t line = xxwidgets_codeview_current_line(view), symbol = SIZE_MAX;
    uint64_t address;
    cxpd_line row;
    cxpd_sym_status status;
    const cxpd_symbol *s;
    long target;
    ui->linked_line = 0;
    ui->linked_original = 0;
    if (!ui->input || ui->unit == SIZE_MAX || !line || line > ui->dis_lines || ui->dis_addresses[line - 1] == UINT64_MAX) return 0;
    address = ui->dis_addresses[line - 1];
    ensure_source(ui);
    if (cxpd_symbol_at_address(ui->input, ui->unit, address, &symbol) != CXPD_SYM_OK || !(s = cxpd_symbol_at(ui->input, ui->unit, symbol))) {
        set_status(ui, "Offset 0x%" PRIX64 ": %s", address, cxpd_symbols_error(ui->input, ui->unit)[0] ? cxpd_symbols_error(ui->input, ui->unit) : "no code object");
        return 0;
    }
    status = cxpd_addr_to_line(ui->input, ui->unit, address, &row);
    if (status != CXPD_SYM_OK) {
        (void)xxwidgets_codeview_set_current_marker(source, NULL);
        set_status(ui, "Offset 0x%" PRIX64 " (%s+0x%" PRIX64 "): %s", address, s->qualname, address - s->address,
                   status == CXPD_SYM_NOT_FOUND ? "no line (an instruction without a line-table row)" : cxpd_sym_status_name(status));
        return 0;
    }
    target = s->code == SIZE_MAX ? -1 : cxpd_source_line_of_original(ui->input, ui->unit, s->code, row.line);
    if (target < 0 || (size_t)target + 1 > xxwidgets_codeview_line_count(source)) {
        set_status(ui, "Offset 0x%" PRIX64 " -> %s:%u:%u (%s); no matching Source line", address, row.file, (unsigned)row.line, (unsigned)row.column, s->qualname);
        return 0;
    }
    {
        xxwidgets_code_marker current = {(size_t)target + 1, (size_t)target + 1, MARK_CURRENT_LIGHT, MARK_CURRENT_DARK};
        (void)xxwidgets_codeview_set_current_marker(source, &current);
        (void)xxwidgets_codeview_ensure_line_visible(source, current.first_line);
    }
    ui->linked_line = (size_t)target + 1;
    ui->linked_original = row.line;
    set_status(ui, "Offset 0x%" PRIX64 " -> %s:%u:%u (%s) -> Source line %zu (placed by the nearest definition; the decompiler gives no line map)", address,
               row.file, (unsigned)row.line, (unsigned)row.column, s->qualname, ui->linked_line);
    return ui->linked_line;
}

static void select_from_tree(ui_state *ui)
{
    uint64_t id = 0;
    size_t unit, code;
    if (xxwidgets_treeview_source_selection(ui->tree, &id) != XXWIDGETS_OK || !id) return;
    node_of(id, &unit, &code);
    if (unit == ui->unit && code == ui->code) return;
    select_node(ui, unit, code);
}

/* --------------------------------------------------------------- input */

static void close_input(ui_state *ui)
{
    int i;
    if (ui->tree) (void)xxwidgets_treeview_set_source(ui->tree, NULL);
    cxpd_close(ui->input);
    ui->input = NULL;
    ui->unit = ui->code = SIZE_MAX;
    free(ui->dis_addresses);
    ui->dis_addresses = NULL;
    ui->dis_lines = 0;
    ui->linked_line = 0;
    ui->token_count = 0;
    ui->highlight_guid[0] = 0;
    free(ui->row_elements);
    ui->row_elements = NULL;
    for (i = 0; i < TAB_COUNT; ++i) {
        if (ui->views[i]) clear_view(ui, i);
        else free_rows(&ui->rows[i]);
    }
    invalidate_views(ui);
}

/* ---------------------------------------------------------- recent files */

static void apply_menu(ui_state *ui);

/* The list is kept in the per-user recent_files.txt, or the file named by
 * CXPYTHONDECOMPILER_RECENT_FILES (tests point it at a scratch file). */
static void load_recent(ui_state *ui)
{
    const char *override = getenv("CXPYTHONDECOMPILER_RECENT_FILES");
    if (xxwidgets_recent_files_create(10, &ui->recent) != XXWIDGETS_OK) return;
    if (override && *override) snprintf(ui->recent_path, sizeof(ui->recent_path), "%s", override);
    else if (xxwidgets_recent_files_default_path("CXPythonDecompiler", ui->recent_path, sizeof(ui->recent_path)) != XXWIDGETS_OK)
        ui->recent_path[0] = 0;
    if (ui->recent_path[0]) (void)xxwidgets_recent_files_load(ui->recent, ui->recent_path);
}

static void save_recent(ui_state *ui)
{
    if (ui->recent && ui->recent_path[0]) (void)xxwidgets_recent_files_save(ui->recent, ui->recent_path);
    apply_menu(ui);
}

/* A file or folder that opened goes to the top, as an absolute path (bare
 * marshal blobs need --magic, so they are not remembered). */
static void remember_recent(ui_state *ui, const char *path, uint32_t magic)
{
    char *absolute = NULL;
    if (!ui->recent || magic) return;
#ifdef _WIN32
    {
        char full[4096];
        if (_fullpath(full, path, sizeof(full))) absolute = copy_string(full);
    }
#else
    absolute = realpath(path, NULL);
#endif
    if (xxwidgets_recent_files_add(ui->recent, absolute ? absolute : path) == XXWIDGETS_OK) save_recent(ui);
    free(absolute);
}

static void open_recent(ui_state *ui, size_t index);

static int open_input(ui_state *ui, const char *path)
{
    char error[1024];
    cxpd_input *input = NULL;
    xxwidgets_tree_source source;
    cxpd_status status;
    if (!path || !*path) {
        set_status(ui, "Enter a path or choose Open / Folder.");
        return 0;
    }
    status = cxpd_open(path, ui->magic, &input, error, sizeof(error));
    if (status != CXPD_OK) {
        set_status(ui, "%s", error[0] ? error : "Cannot open the input");
        return 0;
    }
    close_input(ui);
    ui->input = input;
    if (path != ui->input_path) {
        char *copy = copy_string(path);
        if (copy) {
            free(ui->input_path);
            ui->input_path = copy;
        }
    }
    if (ui->path) (void)xxwidgets_widget_set_text(ui->path, path);
    memset(&source, 0, sizeof(source));
    source.children = tree_children;
    source.user = ui;
    if (xxwidgets_treeview_set_source(ui->tree, &source) != XXWIDGETS_OK) {
        set_status(ui, "Cannot fill the tree");
        return 0;
    }
    if (cxpd_unit_count(input)) {
        size_t first = xxwidgets_treeview_source_find(ui->tree, node_id(0, 0));
        if (cxpd_unit_count(input) == 1 && first != SIZE_MAX) (void)xxwidgets_treeview_set_expanded(ui->tree, first, 1);
        select_node(ui, 0, 0);
    } else set_status(ui, "%s: no Python units found", path);
    remember_recent(ui, path, ui->magic);
    return 1;
}

/* --------------------------------------------------------------- actions */

static char *choose_path(ui_state *ui, xxwidgets_file_dialog_mode mode, const char *title, const char *initial)
{
    if (xxwidgets_file_dialog_available(ui->app)) {
        char *path = NULL;
        int accepted = 0;
        xxwidgets_status result = xxwidgets_file_dialog(ui->window, mode, title, initial, &path, &accepted);
        if (result != XXWIDGETS_OK) set_status(ui, "%s", xxwidgets_status_string(result));
        if (!accepted) {
            free(path);
            path = NULL;
        }
        return path;
    }
    {
        char path[4096];
        xxwidgets_form_field fields[1];
        int accepted = 0;
        snprintf(path, sizeof(path), "%s", initial ? initial : "");
        fields[0].label = mode == XXWIDGETS_FILE_DIALOG_FOLDER ? "Folder" : "File path";
        fields[0].value = path;
        fields[0].capacity = sizeof(path);
        fields[0].checkbox = 0;
        fields[0].checked = 0;
        if (xxwidgets_form_dialog(ui->window, title, fields, 1, &accepted) != XXWIDGETS_OK || !accepted || !*path) return NULL;
        return copy_string(path);
    }
}

static void save_source(ui_state *ui)
{
    size_t size = 0;
    const char *source;
    char initial[4096], *path;
    if (!ui->input || ui->unit == SIZE_MAX) {
        set_status(ui, "Select a unit first.");
        return;
    }
    (void)cxpd_unit_decompile(ui->input, ui->unit, 0);
    source = cxpd_unit_source(ui->input, ui->unit, &size);
    if (!source) {
        set_status(ui, "No source to save: %s", cxpd_unit_diagnostic(ui->input, ui->unit));
        return;
    }
    {
        const char *name = cxpd_unit_name(ui->input, ui->unit), *p, *base = name;
        size_t length;
        for (p = name; *p; ++p)
            if (*p == '/' || *p == '\\') base = p + 1;
        snprintf(initial, sizeof(initial), "%s", base);
        length = strlen(initial);
        if (length > 4 && !strcmp(initial + length - 4, ".pyc")) initial[length - 1] = 0;
        else if (length + 3 < sizeof(initial)) strcat(initial, ".py");
    }
    path = choose_path(ui, XXWIDGETS_FILE_DIALOG_SAVE, "Save source as", initial);
    if (!path) return;
    if (cxpd_write_file(path, source, size) == CXPD_OK)
        set_status(ui, "Saved %s (%s)", path, cxpd_outcome_name(cxpd_unit_outcome(ui->input, ui->unit)));
    else set_status(ui, "Cannot write %s", path);
    free(path);
}

/* Decompiles every unit into folder; the window stays responsive between
 * units. Returns the number of units written. */
static size_t save_all_to(ui_state *ui, const char *folder, size_t *fallbacks, size_t *failures)
{
    size_t i, written = 0, count = cxpd_unit_count(ui->input);
    *fallbacks = *failures = 0;
    cxpd_write_reset(ui->input);
    for (i = 0; i < count && ui->running; ++i) {
        char name[4096], error[512];
        int was_pending = cxpd_unit_outcome(ui->input, i) == CXPD_OUTCOME_PENDING;
        if (!ui->smoke) {
            set_status(ui, "Saving %zu/%zu: %s", i + 1, count, cxpd_unit_name(ui->input, i));
            (void)xxwidgets_app_poll(ui->app, 0);
        }
        if (cxpd_write_source(ui->input, i, folder, name, sizeof(name), error, sizeof(error)) == CXPD_OK) {
            ++written;
            if (cxpd_unit_outcome(ui->input, i) != CXPD_OUTCOME_PROVEN) ++*fallbacks;
        } else ++*failures;
        /* keep memory flat over big inputs; the selected unit stays */
        if (was_pending && i != ui->unit) cxpd_unit_forget(ui->input, i);
    }
    return written;
}

static void save_all(ui_state *ui)
{
    char *folder;
    size_t written, fallbacks, failures;
    if (!ui->input || !cxpd_unit_count(ui->input)) {
        set_status(ui, "Open an input first.");
        return;
    }
    folder = choose_path(ui, XXWIDGETS_FILE_DIALOG_FOLDER, "Save all sources to folder", NULL);
    if (!folder) return;
    written = save_all_to(ui, folder, &fallbacks, &failures);
    set_status(ui, "Saved %zu of %zu units to %s (%zu with fallbacks, %zu failed)", written, cxpd_unit_count(ui->input), folder, fallbacks, failures);
    refresh_tree(ui);
    free(folder);
}

/* Text of the Info table (selected_only: the selected row). */
static char *view_text(ui_state *ui, int selected_only)
{
    view_rows *rows = &ui->rows[ui->tab];
    cxpd_text text;
    size_t r, c, first = 0, last = rows->rows;
    int value = -1;
    if (selected_only) {
        if (xxwidgets_widget_get_value(ui->views[ui->tab], &value) != XXWIDGETS_OK || value < 0 || (size_t)value >= rows->rows) return NULL;
        first = (size_t)value;
        last = first + 1;
    }
    cxpd_text_init(&text);
    for (r = first; r < last; ++r) {
        for (c = 0; c < rows->columns; ++c) {
            const char *cell = rows->cells[r * rows->columns + c];
            if (c) cxpd_text_puts(&text, "\t");
            cxpd_text_puts(&text, cell ? cell : "");
        }
        cxpd_text_puts(&text, "\n");
    }
    if (text.failed) {
        cxpd_text_free(&text);
        return NULL;
    }
    return text.data ? text.data : copy_string("");
}

/* Code views: line_only copies the caret line; otherwise the selection, or
 * the whole text when nothing is selected. Info: the selected row / table. */
static void copy_view(ui_state *ui, int line_only)
{
    xxwidgets_status status;
    const char *what;
    if (IS_CODE_TAB(ui->tab)) {
        xxwidgets_widget *view = ui->views[ui->tab];
        const char *all = xxwidgets_codeview_text(view);
        size_t offset = 0, length = 0;
        if (!all || !*all) {
            set_status(ui, "Nothing to copy.");
            return;
        }
        if (line_only) {
            char *line;
            if (xxwidgets_codeview_line_range(view, xxwidgets_codeview_current_line(view), &offset, &length) != XXWIDGETS_OK ||
                !(line = (char *)malloc(length + 2))) {
                set_status(ui, "Select a line first.");
                return;
            }
            memcpy(line, all + offset, length);
            line[length] = '\n';
            line[length + 1] = 0;
            status = xxwidgets_clipboard_set_text(ui->window, line);
            free(line);
            what = "the line";
        } else if (xxwidgets_codeview_get_selection(view, &offset, &length) == XXWIDGETS_OK && length) {
            status = xxwidgets_codeview_copy(view);
            what = "the selection";
        } else {
            status = xxwidgets_clipboard_set_text(ui->window, all);
            what = "the view";
        }
    } else {
        char *text = view_text(ui, line_only);
        if (!text) {
            set_status(ui, line_only ? "Select a line first." : "Nothing to copy.");
            return;
        }
        status = xxwidgets_clipboard_set_text(ui->window, text);
        free(text);
        what = line_only ? "the line" : "the view";
    }
    if (status == XXWIDGETS_OK) set_status(ui, "Copied %s.", what);
    else set_status(ui, "Cannot copy: %s", xxwidgets_status_string(status));
}

static int contains_text(const char *haystack, const char *needle)
{
    size_t n = strlen(needle), i, j;
    if (!haystack) return 0;
    for (i = 0; haystack[i]; ++i) {
        for (j = 0; j < n && haystack[i + j] && tolower((unsigned char)haystack[i + j]) == tolower((unsigned char)needle[j]); ++j) {
        }
        if (j == n) return 1;
    }
    return 0;
}

/* Finds the next occurrence of the find text (ASCII case-insensitive) after
 * the current selection, wrapping once. Code views select the match; the Info
 * table selects the row. Returns the zero-based line/row, -1 when none. */
static int find_next(ui_state *ui)
{
    view_rows *rows = &ui->rows[ui->tab];
    char *needle = control_text(ui->find);
    int value = -1;
    size_t start, step, r, c;
    if (!needle || !*needle) {
        free(needle);
        set_status(ui, "Type the text to find, then Find (F3).");
        if (!ui->smoke) (void)xxwidgets_widget_focus(ui->find);
        return -1;
    }
    if (IS_CODE_TAB(ui->tab)) {
        xxwidgets_widget *view = ui->views[ui->tab];
        if (xxwidgets_codeview_find(view, needle, 0, 0) == XXWIDGETS_OK) {
            size_t line = xxwidgets_codeview_current_line(view), element;
            /* the Python view: the name at the caret gets highlighted, the
             * status keeps the find result */
            if (ui->tab == TAB_SOURCE && (element = caret_element(ui)) != NO_ELEMENT) highlight_element(ui, element);
            set_status(ui, "Found \"%s\" at line %zu.", needle, line);
            free(needle);
            return line ? (int)(line - 1) : 0;
        }
        set_status(ui, "\"%s\" not found in this view.", needle);
        free(needle);
        return -1;
    }
    (void)xxwidgets_widget_get_value(ui->views[ui->tab], &value);
    start = value >= 0 ? (size_t)value + 1 : 0;
    for (step = 0; step < rows->rows; ++step) {
        r = (start + step) % rows->rows;
        for (c = 0; c < rows->columns; ++c) {
            if (contains_text(rows->cells[r * rows->columns + c], needle)) {
                (void)xxwidgets_widget_set_value(ui->views[ui->tab], (int)r);
                set_status(ui, "Found \"%s\" at row %zu.", needle, r + 1);
                free(needle);
                return (int)r;
            }
        }
    }
    set_status(ui, "\"%s\" not found in this view.", needle);
    free(needle);
    return -1;
}

static void about(ui_state *ui)
{
    char text[1024];
    snprintf(text, sizeof(text),
             "CXPythonDecompiler %s\n"
             "Python bytecode decompiler over xxdecompiler, xxbyte, xxfclib and xxwidgets.\n"
             "Opens .pyc files, folders of .pyc files and Python archives (ZIP/egg/wheel,\n"
             "PYZ, PyInstaller CArchive). No input code is executed.\n"
             "Code objects the decompiler cannot prove are shown as marked fallbacks.\n"
             "MIT license.",
             CXPYTHONDECOMPILER_VERSION);
    (void)xxwidgets_text_dialog(ui->window, "About CXPythonDecompiler", text);
}

/* ---------------------------------------------------------------- layout */

static void layout(ui_state *ui)
{
    xxwidgets_rect b;
    int top = 0, x, height, right;
    if (!ui->window || xxwidgets_widget_get_rect(ui->window, &b) != XXWIDGETS_OK) return;
    if (b.width < UI_MIN_WIDTH) b.width = UI_MIN_WIDTH;
    if (b.height < UI_MIN_HEIGHT) b.height = UI_MIN_HEIGHT;
    if (ui->left < 16) ui->left = 16;
    /* the right side keeps room for the six tabs (67 columns) */
    if (ui->left > b.width - TABS_WIDTH - 5) ui->left = b.width - TABS_WIDTH - 5;
    (void)xxwidgets_widget_set_rect(ui->path, (xxwidgets_rect){1, top, b.width - 36, 1});
    (void)xxwidgets_widget_set_rect(ui->open_file, (xxwidgets_rect){b.width - 34, top, 10, 1});
    (void)xxwidgets_widget_set_rect(ui->open_folder, (xxwidgets_rect){b.width - 23, top, 11, 1});
    (void)xxwidgets_widget_set_rect(ui->load, (xxwidgets_rect){b.width - 11, top, 10, 1});
    x = ui->left + 2;
    {
        /* "[Python]" and so on: the label and its brackets plus two */
        static const int widths[TAB_COUNT] = {10, 6, 15, 12, 8, 11};
        int at = x;
        for (int i = 0; i < TAB_COUNT; ++i) {
            (void)xxwidgets_widget_set_rect(ui->tabs[i], (xxwidgets_rect){at, top + 2, widths[i], 1});
            at += widths[i] + 1;
        }
    }
    right = b.width - 1;
    {
        /* Find label and field, then Find/Copy/Save/Save all (32 columns),
         * go beside the tabs when a 12-column field fits there; otherwise on
         * the free line under the tabs, so nothing draws over a tab. */
        int wide = right - x >= TABS_WIDTH + 1 + 6 + 12 + 32;
        int row = wide ? top + 2 : top + 3, label_x = wide ? x + TABS_WIDTH + 1 : x;
        int find_x = label_x + 6, find_w = right - 32 - find_x;
        if (find_w < 1) find_w = 1;
        (void)xxwidgets_widget_set_rect(ui->save_all, (xxwidgets_rect){right - 10, row, 10, 1});
        (void)xxwidgets_widget_set_rect(ui->save, (xxwidgets_rect){right - 17, row, 6, 1});
        (void)xxwidgets_widget_set_rect(ui->copy, (xxwidgets_rect){right - 24, row, 6, 1});
        (void)xxwidgets_widget_set_rect(ui->find_next, (xxwidgets_rect){right - 31, row, 6, 1});
        (void)xxwidgets_widget_set_rect(ui->find_label, (xxwidgets_rect){label_x, row, 5, 1});
        (void)xxwidgets_widget_set_rect(ui->find, (xxwidgets_rect){find_x, row, find_w, 1});
    }
    height = b.height - top - 6;
    (void)xxwidgets_widget_set_rect(ui->tree, (xxwidgets_rect){1, top + 2, ui->left, height + 2});
    (void)xxwidgets_widget_set_rect(ui->splitter, (xxwidgets_rect){ui->left + 1, top + 2, 1, height + 2});
    for (int i = 0; i < TAB_COUNT; ++i) (void)xxwidgets_widget_set_rect(ui->views[i], (xxwidgets_rect){x, top + 4, right - x, height});
    (void)xxwidgets_widget_set_rect(ui->status, (xxwidgets_rect){1, b.height - 1, b.width - 2, 1});
}

static void terminal_size(int *columns, int *rows)
{
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info;
    HANDLE console = CreateFileW(L"CONOUT$", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (console != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(console, &info)) {
        *columns = info.srWindow.Right - info.srWindow.Left + 1;
        *rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    }
    if (console != INVALID_HANDLE_VALUE) CloseHandle(console);
#else
    struct winsize size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col && size.ws_row) {
        *columns = size.ws_col;
        *rows = size.ws_row;
    }
#endif
}

static void terminal_resize(ui_state *ui)
{
    int columns = 120, rows = 36;
    xxwidgets_rect current;
    terminal_size(&columns, &rows);
    if (columns < UI_MIN_WIDTH + 2 || rows < UI_MIN_HEIGHT + 2) return;
    if (xxwidgets_widget_get_rect(ui->window, &current) == XXWIDGETS_OK && (current.width != columns - 2 || current.height != rows - 2)) {
        (void)xxwidgets_widget_set_rect(ui->window, (xxwidgets_rect){0, 0, columns - 2, rows - 2});
        layout(ui);
    }
}

/* ---------------------------------------------------------------- events */

static void on_event(xxwidgets_app *app, const xxwidgets_event *e, void *user)
{
    ui_state *ui = (ui_state *)user;
    int i;
    (void)app;
    if (e->type == XXWIDGETS_EVENT_CLOSE && e->widget == ui->window) {
        ui->running = 0;
        return;
    }
    if (e->type == XXWIDGETS_EVENT_RESIZE && e->widget == ui->window) {
        layout(ui);
        return;
    }
    if (e->type == XXWIDGETS_EVENT_DRAG && e->widget == ui->splitter) {
        ui->left = e->x - 1;
        layout(ui);
        return;
    }
    if (e->type == XXWIDGETS_EVENT_SHORTCUT) {
        ui->pending = e->value;
        if (e->value == ACT_ELEMENT_MENU) ui->menu_x = ui->menu_y = -1; /* at the caret */
        return;
    }
    if (e->type == XXWIDGETS_EVENT_DROP_FILES && e->path_count && e->paths && e->paths[0]) {
        char *path = copy_string(e->paths[0]);
        if (path) {
            free(ui->pending_path);
            ui->pending_path = path;
            ui->pending = ACT_LOAD;
        }
        return;
    }
    if (e->type == XXWIDGETS_EVENT_SELECT && e->widget == ui->tree) {
        ui->pending = ACT_SELECT;
        return;
    }
    if ((e->type == XXWIDGETS_EVENT_SELECT || e->type == XXWIDGETS_EVENT_ACTIVATE) && e->widget == ui->views[TAB_SYMBOLS]) {
        ui->pending = ACT_SYMBOL_SELECT;
        return;
    }
    if (e->type == XXWIDGETS_EVENT_SELECT && e->widget == ui->views[TAB_SOURCE]) {
        if (ui->pending == ACT_NONE) ui->pending = ACT_SOURCE_CARET;
        return;
    }
    if (e->type == XXWIDGETS_EVENT_CONTEXT_MENU && e->widget == ui->views[TAB_SOURCE]) {
        ui->menu_x = e->x;
        ui->menu_y = e->y;
        ui->pending = ACT_ELEMENT_MENU;
        return;
    }
    if (e->type == XXWIDGETS_EVENT_ACTIVATE && e->widget == ui->views[TAB_ELEMENTS]) {
        ui->pending = ACT_ELEMENT_ROW;
        return;
    }
    if (e->type == XXWIDGETS_EVENT_SELECT && e->widget == ui->views[TAB_DISASM]) {
        ui->pending = ACT_DISASM_CARET;
        return;
    }
    if (e->type == XXWIDGETS_EVENT_ACTIVATE) {
        if (e->widget == ui->path) ui->pending = ACT_LOAD;
        else if (e->widget == ui->find) ui->pending = ACT_FIND_NEXT;
        else if (e->widget == ui->tree) ui->pending = ACT_SELECT;
        return;
    }
    if (e->type == XXWIDGETS_EVENT_CLICK) {
        if (e->widget == ui->open_file) ui->pending = ACT_OPEN_FILE;
        else if (e->widget == ui->open_folder) ui->pending = ACT_OPEN_FOLDER;
        else if (e->widget == ui->load) ui->pending = ACT_LOAD;
        else if (e->widget == ui->find_next) ui->pending = ACT_FIND_NEXT;
        else if (e->widget == ui->copy) ui->pending = ACT_COPY_VIEW;
        else if (e->widget == ui->save) ui->pending = ACT_SAVE;
        else if (e->widget == ui->save_all) ui->pending = ACT_SAVE_ALL;
        else
            for (i = 0; i < TAB_COUNT; ++i)
                if (e->widget == ui->tabs[i]) ui->pending = ACT_TAB_SOURCE + i;
    }
}

/* Opens recent file `index`; one that no longer opens leaves the list. */
static void open_recent(ui_state *ui, size_t index)
{
    const char *entry = ui->recent ? xxwidgets_recent_files_get(ui->recent, index) : NULL;
    char *path = entry ? copy_string(entry) : NULL;
    if (!path) return;
    ui->magic = 0;
    if (!open_input(ui, path)) {
        char *status = control_text(ui->status);
        (void)xxwidgets_recent_files_remove(ui->recent, index);
        save_recent(ui);
        set_status(ui, "Removed from recent files: %s", status && *status ? status : "it cannot be opened");
        free(status);
    }
    free(path);
}

static void run_pending(ui_state *ui)
{
    int act = ui->pending;
    ui->pending = ACT_NONE;
    if (act >= ACT_RECENT_FIRST) {
        size_t index = ui->recent ? xxwidgets_recent_files_menu_index(ui->recent, ACT_RECENT_FIRST, act) : SIZE_MAX;
        if (index != SIZE_MAX) open_recent(ui, index);
        return;
    }
    switch (act) {
        case ACT_OPEN_FILE:
        case ACT_OPEN_FOLDER: {
            char *path = choose_path(ui, act == ACT_OPEN_FILE ? XXWIDGETS_FILE_DIALOG_OPEN : XXWIDGETS_FILE_DIALOG_FOLDER,
                                     act == ACT_OPEN_FILE ? "Open .pyc or Python archive" : "Open folder of .pyc files", ui->input_path);
            if (path) {
                ui->magic = 0;
                (void)open_input(ui, path);
                free(path);
            }
            break;
        }
        case ACT_RECENT_DIALOG:
            if (ui->recent) {
                char path[4096];
                xxwidgets_recent_files_outcome outcome = XXWIDGETS_RECENT_FILES_CANCELLED;
                if (xxwidgets_recent_files_dialog(ui->window, ui->recent, path, sizeof(path), &outcome) != XXWIDGETS_OK) break;
                if (outcome == XXWIDGETS_RECENT_FILES_CHOSEN) open_recent(ui, 0); /* the dialog moved it to the top */
                else if (outcome == XXWIDGETS_RECENT_FILES_CLEARED) {
                    save_recent(ui);
                    set_status(ui, "Recent files cleared.");
                }
            }
            break;
        case ACT_RECENT_CLEAR:
            if (ui->recent) {
                xxwidgets_recent_files_clear(ui->recent);
                save_recent(ui);
                set_status(ui, "Recent files cleared.");
            }
            break;
        case ACT_LOAD: {
            char *path = ui->pending_path ? ui->pending_path : control_text(ui->path);
            ui->pending_path = NULL;
            if (path) {
                ui->magic = 0;
                (void)open_input(ui, path);
            }
            free(path);
            break;
        }
        case ACT_RELOAD:
            if (ui->input_path) {
                char *path = copy_string(ui->input_path);
                if (path) {
                    (void)open_input(ui, path);
                    free(path);
                }
            }
            break;
        case ACT_SAVE: save_source(ui); break;
        case ACT_SAVE_ALL: save_all(ui); break;
        case ACT_QUIT: ui->running = 0; break;
        case ACT_COPY_LINE: copy_view(ui, 1); break;
        case ACT_COPY_VIEW: copy_view(ui, 0); break;
        case ACT_FIND: (void)xxwidgets_widget_focus(ui->find); break;
        case ACT_FIND_NEXT: (void)find_next(ui); break;
        case ACT_TAB_SOURCE:
        case ACT_TAB_IL:
        case ACT_TAB_DISASM:
        case ACT_TAB_ELEMENTS:
        case ACT_TAB_INFO:
        case ACT_TAB_SYMBOLS:
            select_tab(ui, act - ACT_TAB_SOURCE);
            refresh_view(ui);
            break;
        case ACT_ABOUT: about(ui); break;
        case ACT_SELECT: select_from_tree(ui); break;
        case ACT_SYMBOL_SELECT: select_symbol_row(ui); break;
        case ACT_DISASM_CARET: (void)link_disassembly_caret(ui); break;
        case ACT_SOURCE_CARET: source_caret(ui); break;
        case ACT_ELEMENT_MENU:
            if (ui->tab == TAB_SOURCE) element_menu(ui);
            break;
        case ACT_ELEMENT_INFO:
        case ACT_RENAME:
        case ACT_SET_TYPE:
        case ACT_ADD_PARAMETER:
        case ACT_GO_DEFINITION:
        case ACT_NEXT_REFERENCE: {
            size_t element;
            if (ui->tab != TAB_SOURCE || !ui->input || ui->unit == SIZE_MAX) {
                set_status(ui, "Element actions work on the Python view (Alt+1).");
                break;
            }
            element = caret_element(ui);
            if (element == NO_ELEMENT) {
                set_status(ui, "No element at the caret.");
                break;
            }
            if (act == ACT_ELEMENT_INFO) show_element_info(ui, element);
            else if (act == ACT_RENAME) ask_rename(ui, element);
            else if (act == ACT_SET_TYPE) {
                const cxpd_elem *e = cxpd_elem_at(ui->input, ui->unit, element);
                ask_type(ui, element, e && e->kind == CXPD_ELEM_FUNCTION ? EDIT_RETURN : EDIT_TYPE);
            } else if (act == ACT_ADD_PARAMETER) ask_add_parameter(ui, element);
            else if (act == ACT_GO_DEFINITION) go_to_definition(ui, element);
            else next_reference(ui, element);
            break;
        }
        case ACT_ELEMENT_ROW: element_row(ui); break;
        case ACT_REVERT: revert_edits(ui); break;
        default: break;
    }
}

static const xxwidgets_menu_item main_menu[] = {
    {"File", "Open file...\tCtrl+O", ACT_OPEN_FILE, 1},
    {"File", "Open folder...\tCtrl+Shift+O", ACT_OPEN_FOLDER, 1},
    {"File", "Reload\tF5", ACT_RELOAD, 1},
    {"File", NULL, 0, 0},
    {"File", "Recent files...\tCtrl+R", ACT_RECENT_DIALOG, 1}, /* the list follows */
    {"File", NULL, 0, 0},
    {"File", "Save source as...\tCtrl+S", ACT_SAVE, 1},
    {"File", "Save all...\tCtrl+Shift+S", ACT_SAVE_ALL, 1},
    {"File", NULL, 0, 0},
    {"File", "Quit\tCtrl+Q", ACT_QUIT, 1},
    {"Edit", "Copy line\tCtrl+L", ACT_COPY_LINE, 1},
    {"Edit", "Copy selection or view\tCtrl+Shift+C", ACT_COPY_VIEW, 1},
    {"Edit", NULL, 0, 0},
    {"Edit", "Find\tCtrl+F", ACT_FIND, 1},
    {"Edit", "Find next\tF3", ACT_FIND_NEXT, 1},
    {"View", "Python\tAlt+1", ACT_TAB_SOURCE, 1},
    {"View", "IL (xxdecompiler)\tAlt+2", ACT_TAB_IL, 1},
    {"View", "Disassembly (xxbyte)\tAlt+3", ACT_TAB_DISASM, 1},
    {"View", "Elements\tAlt+4", ACT_TAB_ELEMENTS, 1},
    {"View", "Info\tAlt+5", ACT_TAB_INFO, 1},
    {"View", "Symbols\tAlt+6", ACT_TAB_SYMBOLS, 1},
    {"Element", "Element menu\tCtrl+E", ACT_ELEMENT_MENU, 1},
    {"Element", "Info\tCtrl+I", ACT_ELEMENT_INFO, 1},
    {"Element", "Go to definition\tF12", ACT_GO_DEFINITION, 1},
    {"Element", "Next reference\tShift+F12", ACT_NEXT_REFERENCE, 1},
    {"Element", NULL, 0, 0},
    {"Element", "Rename...\tF2", ACT_RENAME, 1},
    {"Element", "Change type...\tCtrl+T", ACT_SET_TYPE, 1},
    {"Element", "Add parameter...\tCtrl+Shift+P", ACT_ADD_PARAMETER, 1},
    {"Element", NULL, 0, 0},
    {"Element", "Revert edits of the unit", ACT_REVERT, 1},
    {"Help", "About\tF1", ACT_ABOUT, 1},
};

/* The window menu: main_menu with the recent files after "Recent files..."
 * (rebuilt when the list changes). The terminal has no menu bar. */
static void apply_menu(ui_state *ui)
{
    enum { MAIN = sizeof(main_menu) / sizeof(main_menu[0]) };
    xxwidgets_menu_item items[MAIN + XXWIDGETS_RECENT_FILES_MAX_LIMIT + 2];
    static char labels[XXWIDGETS_RECENT_FILES_LABELS_SIZE];
    size_t i, n = 0;
    if (!ui->window || ui->backend == XXWIDGETS_BACKEND_TUI || ui->smoke) return;
    for (i = 0; i < MAIN; ++i) {
        items[n++] = main_menu[i];
        if (main_menu[i].action == ACT_RECENT_DIALOG && ui->recent)
            n += xxwidgets_recent_files_menu_items(ui->recent, "File", ACT_RECENT_FIRST, ACT_RECENT_CLEAR, items + n, XXWIDGETS_RECENT_FILES_MAX_LIMIT + 2,
                                                   labels, sizeof(labels));
    }
    (void)xxwidgets_window_set_menu(ui->window, items, n);
}

static int create_ui(ui_state *ui, int columns, int rows)
{
    xxwidgets_config config;
    static const char *const info_titles[] = {"Field", "Value"};
    static const char *const symbol_titles[SYMBOL_COLUMNS] = {"Address", "Size", "Name", "File", "First line"};
    static const char *const element_titles[ELEMENT_COLUMNS] = {"Kind", "Path", "Refs", "Line", "Type", "GUID"};
    static const xxwidgets_shortcut shortcuts[] = {
        {"Ctrl+O", ACT_OPEN_FILE},       {"Ctrl+Shift+O", ACT_OPEN_FOLDER}, {"F5", ACT_RELOAD},          {"Ctrl+S", ACT_SAVE},
        {"Ctrl+Shift+S", ACT_SAVE_ALL},  {"Ctrl+Q", ACT_QUIT},              {"Ctrl+L", ACT_COPY_LINE},    {"Ctrl+Shift+C", ACT_COPY_VIEW},
        {"Ctrl+F", ACT_FIND},            {"F3", ACT_FIND_NEXT},             {"Alt+1", ACT_TAB_SOURCE},    {"Alt+2", ACT_TAB_IL},
        {"Alt+3", ACT_TAB_DISASM},       {"Alt+4", ACT_TAB_ELEMENTS},       {"Alt+5", ACT_TAB_INFO},      {"Alt+6", ACT_TAB_SYMBOLS},
        {"F1", ACT_ABOUT},               {"F2", ACT_RENAME},                {"F12", ACT_GO_DEFINITION},   {"Shift+F12", ACT_NEXT_REFERENCE},
        {"Ctrl+I", ACT_ELEMENT_INFO},    {"Ctrl+T", ACT_SET_TYPE},          {"Ctrl+Shift+P", ACT_ADD_PARAMETER}, {"Ctrl+E", ACT_ELEMENT_MENU},
        {"Shift+F10", ACT_ELEMENT_MENU}, {"Ctrl+R", ACT_RECENT_DIALOG}};
    xxwidgets_rect rect = {0, 0, columns, rows};
    int i;
#define MAKE(var, kind, text)                                                                                        \
    if (xxwidgets_widget_create(ui->app, ui->window, kind, text, (xxwidgets_rect){1, 1, 8, 1}, &ui->var) != XXWIDGETS_OK) \
    return 0
    memset(&config, 0, sizeof(config));
    config.backend = ui->backend;
    config.on_event = on_event;
    config.user_data = ui;
    if (xxwidgets_app_create(&config, &ui->app) != XXWIDGETS_OK) return 0;
    if (ui->smoke) xxwidgets_app_set_create_hidden(ui->app, 1);
    if (xxwidgets_widget_create(ui->app, NULL, XXWIDGETS_WINDOW, "CXPythonDecompiler", rect, &ui->window) != XXWIDGETS_OK) return 0;
    (void)xxwidgets_window_set_minimum_size(ui->window, UI_MIN_WIDTH, UI_MIN_HEIGHT);
    MAKE(path, XXWIDGETS_EDIT, "");
    MAKE(open_file, XXWIDGETS_BUTTON, "Open...");
    MAKE(open_folder, XXWIDGETS_BUTTON, "Folder...");
    MAKE(load, XXWIDGETS_BUTTON, "Load");
    MAKE(tree, XXWIDGETS_TREEVIEW, "");
    MAKE(splitter, XXWIDGETS_SPLITTER, "");
    MAKE(tabs[TAB_SOURCE], XXWIDGETS_BUTTON, "Python");
    MAKE(tabs[TAB_IL], XXWIDGETS_BUTTON, "IL");
    MAKE(tabs[TAB_DISASM], XXWIDGETS_BUTTON, "Disassembly");
    MAKE(tabs[TAB_ELEMENTS], XXWIDGETS_BUTTON, "Elements");
    MAKE(tabs[TAB_INFO], XXWIDGETS_BUTTON, "Info");
    MAKE(tabs[TAB_SYMBOLS], XXWIDGETS_BUTTON, "Symbols");
    MAKE(find_label, XXWIDGETS_LABEL, "Find");
    MAKE(find, XXWIDGETS_EDIT, "");
    MAKE(find_next, XXWIDGETS_BUTTON, "Find");
    MAKE(copy, XXWIDGETS_BUTTON, "Copy");
    MAKE(save, XXWIDGETS_BUTTON, "Save");
    MAKE(save_all, XXWIDGETS_BUTTON, "Save all");
    /* Source and Disassembly: read-only code views with line numbers; the
     * source gets the Python highlighter, the listing stays plain text. */
    if (!xxwidgets_app_supports_kind(ui->app, XXWIDGETS_CODEVIEW)) {
        fprintf(stderr, "this xxwidgets backend has no code view\n");
        return 0;
    }
    MAKE(views[TAB_SOURCE], XXWIDGETS_CODEVIEW, "");
    MAKE(views[TAB_IL], XXWIDGETS_CODEVIEW, "");
    MAKE(views[TAB_DISASM], XXWIDGETS_CODEVIEW, "");
#undef MAKE
    if (xxwidgets_codeview_set_highlighter(ui->views[TAB_SOURCE], xxwidgets_code_python_highlighter(), NULL) != XXWIDGETS_OK) return 0;
    for (i = TAB_SOURCE; i <= TAB_DISASM; ++i) {
        (void)xxwidgets_codeview_set_line_numbers(ui->views[i], 1);
        (void)xxwidgets_codeview_set_tab_width(ui->views[i], 4);
    }
    (void)xxwidgets_codeview_set_context_events(ui->views[TAB_SOURCE], 1);
    if (xxwidgets_table_create(ui->window, (xxwidgets_rect){1, 1, 20, 5}, info_titles, 2, &ui->views[TAB_INFO]) != XXWIDGETS_OK) return 0;
    if (xxwidgets_table_create(ui->window, (xxwidgets_rect){1, 1, 20, 5}, symbol_titles, SYMBOL_COLUMNS, &ui->views[TAB_SYMBOLS]) != XXWIDGETS_OK) return 0;
    if (xxwidgets_table_create(ui->window, (xxwidgets_rect){1, 1, 20, 5}, element_titles, ELEMENT_COLUMNS, &ui->views[TAB_ELEMENTS]) != XXWIDGETS_OK) return 0;
    if (xxwidgets_widget_create(ui->app, ui->window, XXWIDGETS_LABEL, "", (xxwidgets_rect){1, rows - 1, columns - 2, 1}, &ui->status) != XXWIDGETS_OK) return 0;
    if (!ui->smoke) load_recent(ui);
    (void)xxwidgets_window_set_shortcuts(ui->window, shortcuts, sizeof(shortcuts) / sizeof(shortcuts[0]));
    if (ui->backend != XXWIDGETS_BACKEND_TUI) {
        apply_menu(ui);
        (void)xxwidgets_window_set_accept_file_drops(ui->window, 1);
    }
    for (i = 0; i < TAB_COUNT; ++i) ui->shown_unit[i] = ui->shown_code[i] = SIZE_MAX;
    ui->left = columns / 3;
    select_tab(ui, TAB_SOURCE);
    layout(ui);
    update_status(ui);
    return 1;
}

static void print_help(const char *name)
{
    printf("CXPythonDecompiler %s - Python bytecode decompiler viewer (no input code is executed)\n"
           "Usage: %s [OPTIONS] [INPUT]\n"
           "  INPUT               .pyc file, folder of .pyc files, Python archive\n"
           "                      (ZIP/egg/wheel, PYZ, PyInstaller CArchive)\n"
           "  --magic N           INPUT is a bare marshal code blob with CPython magic N\n"
           "  --smoke-test        open INPUT in a hidden window, build every view, check the\n"
           "                      Source code view (styles, markers, find), the Symbols view\n"
           "                      and the Disassembly -> Source linkage, exit\n"
           "  --smoke-output DIR  with --smoke-test: Save all into DIR\n"
           "  --smoke-find TEXT   with --smoke-test: Find TEXT in the Source view\n"
           "  --version, --help\n"
           "Keys: Ctrl+O open, Ctrl+Shift+O folder, F5 reload, Ctrl+S save source,\n"
           "      Ctrl+Shift+S save all, Ctrl+R recent files, Alt+1..6 Python/IL/Disassembly/Elements/Info/Symbols,\n"
           "      Ctrl+F find, F3 next, Ctrl+L copy line, Ctrl+Shift+C copy view, F1 about,\n"
           "      Ctrl+Q quit.\n"
           "Elements (Python view): the name at the caret and all its references are\n"
           "      highlighted; right click, Shift+F10 or Ctrl+E element menu, F2 rename,\n"
           "      Ctrl+T change type, Ctrl+Shift+P add parameter, Ctrl+I info,\n"
           "      F12 definition, Shift+F12 next reference.\n",
           CXPYTHONDECOMPILER_VERSION, name);
}

/* Lines a view shows: code-view lines or Info table rows. */
static size_t view_lines(ui_state *ui, int tab)
{
    if (IS_CODE_TAB(tab)) return xxwidgets_codeview_text(ui->views[tab]) ? xxwidgets_codeview_line_count(ui->views[tab]) : 0;
    return xxwidgets_table_row_count(ui->views[tab]) == ui->rows[tab].rows ? ui->rows[tab].rows : 0;
}

/* Checks that the Source view is a Python code view: the first def/class of
 * the first units is styled (keyword, then function/class name), selecting it
 * marks its lines and puts the caret and the current marker on it, the code
 * view's find lands on it, and selecting the module clears the selection
 * markers. Prints one "smoke-codeview:" line. */
/* "first-last,..." of the first fallback markers. */
static const char *fallback_ranges(const ui_state *ui, char *out, size_t size)
{
    size_t i, used = 0;
    out[0] = 0;
    for (i = 0; i < ui->fallback_count && i < 8 && used + 48 < size; ++i)
        used += (size_t)snprintf(out + used, size - used, "%s%zu-%zu", i ? "," : "", ui->markers[1 + i].first_line, ui->markers[1 + i].last_line);
    if (i < ui->fallback_count && used + 4 < size) strcat(out, ",...");
    return out;
}

static int smoke_codeview(ui_state *ui, size_t units)
{
    char ranges[512];
    xxwidgets_widget *view = ui->views[TAB_SOURCE];
    size_t unit, code;
    select_tab(ui, TAB_SOURCE);
    if (xxwidgets_codeview_highlighter(view) != xxwidgets_code_python_highlighter()) {
        fprintf(stderr, "smoke: the Source view has no Python highlighter\n");
        return 1;
    }
    for (unit = 0; unit < units && unit < 8; ++unit) {
        size_t count;
        select_node(ui, unit, 0);
        count = cxpd_code_count(ui->input, unit);
        for (code = 1; code < count && code < 64; ++code) {
            long found = cxpd_source_line(ui->input, unit, code);
            size_t first, length, indent, offset, start, last, name, selection = 0, selected = 0, keyword_length;
            uint32_t keyword_style, name_style;
            const char *line, *text;
            char needle[96];
            if (found < 0) continue;
            first = (size_t)found + 1;
            if (!(line = code_line(view, first, &length, &indent)) || !is_definition(line + indent, length - indent)) continue;
            select_node(ui, unit, code);
            if (!(line = code_line(view, first, &length, &indent))) return 1;
            text = xxwidgets_codeview_text(view);
            offset = (size_t)(line - text) + indent;
            keyword_length = line[indent] == 'a' ? 9 : line[indent] == 'c' ? 5 : 3; /* "async def", "class", "def" */
            name = offset + keyword_length + 1;
            keyword_style = xxwidgets_codeview_style_at(view, offset);
            name_style = xxwidgets_codeview_style_at(view, name);
            definition_block(view, first, &start, &last);
            if (keyword_style != XXWIDGETS_CODE_STYLE_KEYWORD || (name_style != XXWIDGETS_CODE_STYLE_FUNCTION && name_style != XXWIDGETS_CODE_STYLE_CLASS)) {
                fprintf(stderr, "smoke: %s line %zu is not styled as Python (styles %u, %u)\n", cxpd_unit_name(ui->input, unit), first, (unsigned)keyword_style,
                        (unsigned)name_style);
                return 1;
            }
            if (xxwidgets_codeview_current_line(view) != first || xxwidgets_codeview_marker_count(view) != ui->fallback_count + 1 ||
                xxwidgets_codeview_line_background(view, first, 0) != MARK_CURRENT_LIGHT ||
                (last > first && xxwidgets_codeview_line_background(view, last, 0) == XXWIDGETS_CODE_COLOR_DEFAULT)) {
                fprintf(stderr, "smoke: selecting %s line %zu did not mark it (caret line %zu, %zu markers)\n", cxpd_unit_name(ui->input, unit), first,
                        xxwidgets_codeview_current_line(view), xxwidgets_codeview_marker_count(view));
                return 1;
            }
            /* the code view's own find, from the line above the definition */
            {
                size_t end = name;
                while (end < offset + (length - indent) && text[end] != '(' && text[end] != ':' && end - offset < sizeof(needle) - 1) ++end;
                memcpy(needle, text + offset, end - offset);
                needle[end - offset] = 0;
            }
            if (first > 1) (void)xxwidgets_codeview_go_to_line(view, first - 1);
            else (void)xxwidgets_codeview_set_cursor(view, 0);
            if (xxwidgets_codeview_find(view, needle, 1, 0) != XXWIDGETS_OK || xxwidgets_codeview_get_selection(view, &selection, &selected) != XXWIDGETS_OK ||
                selection != offset || selected != strlen(needle)) {
                fprintf(stderr, "smoke: code view find \"%s\" missed line %zu\n", needle, first);
                return 1;
            }
            select_node(ui, unit, 0);
            if (xxwidgets_codeview_current_line(view) != 1 || xxwidgets_codeview_marker_count(view) != ui->fallback_count ||
                xxwidgets_codeview_line_background(view, first, 0) == MARK_CURRENT_LIGHT) {
                fprintf(stderr, "smoke: selecting the module did not clear the markers\n");
                return 1;
            }
            printf("smoke-codeview: python, %s, %zu lines, %zu fallback markers [%s], \"%s\" at line %zu styled %u/%u, block %zu-%zu, find ok\n",
                   cxpd_unit_name(ui->input, unit), xxwidgets_codeview_line_count(view), ui->fallback_count, fallback_ranges(ui, ranges, sizeof(ranges)), needle,
                   first, (unsigned)keyword_style, (unsigned)name_style, start, last);
            return 0;
        }
    }
    select_node(ui, 0, 0);
    printf("smoke-codeview: python, %s, %zu lines, %zu fallback markers [%s], no definition\n", cxpd_unit_name(ui->input, 0),
           xxwidgets_codeview_line_count(view), ui->fallback_count, fallback_ranges(ui, ranges, sizeof(ranges)));
    return 0;
}

/* Checks the Symbols view and the Disassembly -> Source linkage on the first
 * unit with symbols: one table row per xxsymbols symbol; selecting the last
 * row selects its code object in the tree and the views; the Disassembly
 * caret on the object's first instruction whose line is neither 0 (3.11+
 * module prologue) nor its definition line marks the Source line with the current marker. Prints one
 * "smoke-symbols:" line. */
static int smoke_symbols(ui_state *ui, size_t units)
{
    xxwidgets_widget *table = ui->views[TAB_SYMBOLS], *source = ui->views[TAB_SOURCE];
    size_t unit;
    for (unit = 0; unit < units && unit < 8; ++unit) {
        size_t count, row, line, target, length = 0, indent = 0;
        const cxpd_symbol *symbol;
        const char *text;
        uint64_t id = 0, address = UINT64_MAX;
        cxpd_line found;
        select_node(ui, unit, 0);
        if (cxpd_symbols_load(ui->input, unit, NULL, 0) != CXPD_SYM_OK || !(count = cxpd_symbol_count(ui->input, unit))) continue;
        select_tab(ui, TAB_SYMBOLS);
        refresh_view(ui);
        row = count - 1;
        symbol = cxpd_symbol_at(ui->input, unit, row);
        if (xxwidgets_table_row_count(table) != count || strcmp(xxwidgets_table_cell(table, row, 2), symbol->qualname) != 0) {
            fprintf(stderr, "smoke: the Symbols view has %zu rows for %zu symbols\n", xxwidgets_table_row_count(table), count);
            return 1;
        }
        (void)xxwidgets_widget_set_value(table, (int)row);
        select_symbol_row(ui);
        if (symbol->code == SIZE_MAX || ui->code != symbol->code || xxwidgets_treeview_source_selection(ui->tree, &id) != XXWIDGETS_OK ||
            id != node_id(unit, symbol->code)) {
            fprintf(stderr, "smoke: Symbols row %zu (%s) did not select its code object in the tree\n", row, symbol->qualname);
            return 1;
        }
        select_tab(ui, TAB_DISASM);
        refresh_view(ui);
        memset(&found, 0, sizeof(found));
        for (line = 1; line <= ui->dis_lines; ++line) {
            address = ui->dis_addresses[line - 1];
            if (address != UINT64_MAX && cxpd_addr_to_line(ui->input, unit, address, &found) == CXPD_SYM_OK && found.line > 0 &&
                (symbol->first_line < 0 || found.line != (uint32_t)symbol->first_line))
                break;
        }
        if (line > ui->dis_lines) {
            printf("smoke-symbols: %s, %zu symbols, row %zu -> %s, tree ok; no instruction with a body line\n", cxpd_unit_name(ui->input, unit), count, row,
                   symbol->qualname);
            select_tab(ui, TAB_SOURCE);
            return 0;
        }
        (void)xxwidgets_codeview_go_to_line(ui->views[TAB_DISASM], line);
        target = link_disassembly_caret(ui);
        text = target ? code_line(source, target, &length, &indent) : NULL;
        if (!text || ui->linked_original != found.line || xxwidgets_codeview_line_background(source, target, 0) != MARK_CURRENT_LIGHT) {
            fprintf(stderr, "smoke: Disassembly line %zu (0x%" PRIX64 ", line %u) did not mark a Source line\n", line, address, (unsigned)found.line);
            return 1;
        }
        printf("smoke-symbols: %s, %zu symbols, row %zu -> %s, tree ok; disassembly line %zu 0x%" PRIX64 " -> line %u -> source line %zu: %.*s\n",
               cxpd_unit_name(ui->input, unit), count, row, symbol->qualname, line, address, (unsigned)found.line, target, (int)(length - indent), text + indent);
        select_tab(ui, TAB_SOURCE);
        return 0;
    }
    printf("smoke-symbols: no unit with symbols: %s\n", cxpd_symbols_error(ui->input, 0));
    select_tab(ui, TAB_SOURCE);
    return 0;
}

/* Element checks on the first units: the model validates; the Python view
 * has one token per name place and each token covers its element's name;
 * putting the caret on every element highlights exactly its references and
 * names it in the status line; its menu offers what applies; Go to
 * definition / Next reference land on references; the Elements table has a
 * row per element and activating one goes to its definition; the IL view is
 * filled; renames (every element the check accepts, up to a limit), type,
 * default, return-type and parameter edits are made through the same code
 * as the dialogs, keep the highlight on the same GUID, and undoing them (or
 * Revert) gives back the decompiled source byte for byte. Prints one
 * "smoke-elements:" line. */
static int smoke_fail(ui_state *ui, size_t unit, const char *format, ...)
{
    va_list args;
    fprintf(stderr, "smoke: %s: elements: ", cxpd_unit_name(ui->input, unit));
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    return 1;
}

static int same_source(ui_state *ui, size_t unit, const char *original)
{
    const char *now = cxpd_unit_source(ui->input, unit, NULL);
    return now && !strcmp(now, original) && !strcmp(xxwidgets_codeview_text(ui->views[TAB_SOURCE]), original);
}

static size_t distinct_places(const cxpd_elem *e)
{
    size_t r, n = 0;
    for (r = 0; r < e->ref_count; ++r)
        if (!r || e->refs[r].offset != e->refs[r - 1].offset) ++n;
    return n;
}

static int smoke_elements(ui_state *ui, size_t units)
{
    xxwidgets_widget *view = ui->views[TAB_SOURCE];
    size_t unit, elements = 0, tokens = 0, highlighted = 0, menus = 0, renames = 0, types = 0, signatures = 0, reverts = 0, il_lines = 0, rows = 0, navigated = 0;
    for (unit = 0; unit < units && unit < 4; ++unit) {
        size_t count, i, t, budget;
        const char *source, *text;
        char *original;
        cxpd_text problems;
        select_node(ui, unit, 0);
        select_tab(ui, TAB_SOURCE);
        refresh_view(ui);
        source = cxpd_unit_source(ui->input, unit, NULL);
        if (!source) continue;
        if (!(original = copy_string(source))) return 1;
        count = cxpd_elem_count(ui->input, unit);
        cxpd_text_init(&problems);
        if (!count || cxpd_elem_validate(ui->input, unit, &problems)) {
            fprintf(stderr, "%s", problems.data ? problems.data : "");
            cxpd_text_free(&problems);
            free(original);
            return smoke_fail(ui, unit, "the model has %zu elements and does not validate", count);
        }
        cxpd_text_free(&problems);
        elements += count;
        /* tokens */
        text = xxwidgets_codeview_text(view);
        if (xxwidgets_codeview_token_count(view) != ui->token_count || (count > 1 && !ui->token_count)) {
            free(original);
            return smoke_fail(ui, unit, "%zu tokens in the view, %zu built", xxwidgets_codeview_token_count(view), ui->token_count);
        }
        for (t = 0; t < ui->token_count; ++t) {
            const cxpd_elem *e = cxpd_elem_at(ui->input, unit, (size_t)ui->tokens[t].id - 1);
            int anonymous = e && (e->kind == CXPD_ELEM_LAMBDA || e->kind == CXPD_ELEM_COMPREHENSION);
            if (!e || (!anonymous && (ui->tokens[t].length != strlen(e->name) || memcmp(text + ui->tokens[t].offset, e->name, ui->tokens[t].length)))) {
                free(original);
                return smoke_fail(ui, unit, "token at byte %zu does not cover its element's name", ui->tokens[t].offset);
            }
        }
        tokens += ui->token_count;
        /* caret on each element: highlight, status, menu, navigation */
        for (i = 1; i < count && i < 400; ++i) {
            const cxpd_elem *e = cxpd_elem_at(ui->input, unit, i);
            const char *items[24];
            int ids[24];
            size_t n, k, place = e->definition < e->ref_count ? e->definition : 0, caret;
            char *status;
            int has_rename = 0, named;
            if (!e->ref_count) continue;
            (void)xxwidgets_codeview_set_cursor(view, e->refs[place].offset);
            source_caret(ui);
            if (xxwidgets_codeview_highlight(view) != (uint64_t)i + 1 || xxwidgets_codeview_highlight_count(view) != distinct_places(e)) {
                free(original);
                return smoke_fail(ui, unit, "caret on %s highlights id %llu with %zu tokens, expected %zu", e->path,
                                  (unsigned long long)xxwidgets_codeview_highlight(view), xxwidgets_codeview_highlight_count(view), distinct_places(e));
            }
            status = control_text(ui->status);
            if (!status || !strstr(status, e->path) || !strstr(status, e->guid)) {
                free(status);
                free(original);
                return smoke_fail(ui, unit, "the status line does not name %s", e->path);
            }
            free(status);
            ++highlighted;
            n = element_menu_items(ui, i, items, ids, 24);
            named = e->kind != CXPD_ELEM_LAMBDA && e->kind != CXPD_ELEM_COMPREHENSION && e->kind != CXPD_ELEM_BUILTIN && e->kind != CXPD_ELEM_UNRESOLVED;
            for (k = 0; k < n; ++k)
                if (ids[k] == M_RENAME) has_rename = items[k][0] != '~';
            if (!n || has_rename != named) {
                free(original);
                return smoke_fail(ui, unit, "the menu of %s %s rename", e->path, has_rename ? "offers" : "does not offer");
            }
            ++menus;
            if (e->ref_count > 1) {
                element_action(ui, i, M_NEXT);
                caret = xxwidgets_codeview_cursor(view);
                for (k = 0; k < e->ref_count; ++k)
                    if (caret == e->refs[k].offset + e->refs[k].length) break;
                if (k == e->ref_count || ui->tab != TAB_SOURCE) {
                    free(original);
                    return smoke_fail(ui, unit, "Next reference of %s left the caret at byte %zu", e->path, caret);
                }
                element_action(ui, i, M_DEFINITION);
                if (xxwidgets_codeview_cursor(view) != e->refs[place].offset + e->refs[place].length) {
                    free(original);
                    return smoke_fail(ui, unit, "Go to definition of %s missed", e->path);
                }
                ++navigated;
            }
        }
        /* IL and Elements views */
        select_tab(ui, TAB_IL);
        refresh_view(ui);
        if (!view_lines(ui, TAB_IL) || strncmp(xxwidgets_codeview_text(ui->views[TAB_IL]), "# ", 2)) {
            free(original);
            return smoke_fail(ui, unit, "the IL view is empty");
        }
        il_lines += view_lines(ui, TAB_IL);
        select_tab(ui, TAB_ELEMENTS);
        refresh_view(ui);
        if (xxwidgets_table_row_count(ui->views[TAB_ELEMENTS]) != count || strcmp(xxwidgets_table_cell(ui->views[TAB_ELEMENTS], 0, 0), "module")) {
            free(original);
            return smoke_fail(ui, unit, "the Elements table has %zu rows for %zu elements", xxwidgets_table_row_count(ui->views[TAB_ELEMENTS]), count);
        }
        rows += count;
        for (i = count; i-- > 1;) {
            const cxpd_elem *e = cxpd_elem_at(ui->input, unit, i);
            if (!e->ref_count || e->definition >= e->ref_count) continue;
            (void)xxwidgets_widget_set_value(ui->views[TAB_ELEMENTS], (int)i);
            element_row(ui);
            if (ui->tab != TAB_SOURCE || xxwidgets_codeview_highlight(view) != (uint64_t)i + 1 ||
                xxwidgets_codeview_cursor(view) != e->refs[e->definition].offset + e->refs[e->definition].length) {
                free(original);
                return smoke_fail(ui, unit, "activating the Elements row of %s did not go to its definition", e->path);
            }
            break;
        }
        select_tab(ui, TAB_SOURCE);
        refresh_view(ui);
        /* renames through the UI's edit path, each undone */
        budget = unit < 2 ? 60 : 8;
        for (i = 1; i < cxpd_elem_count(ui->input, unit) && budget; ++i) {
            const cxpd_elem *e = cxpd_elem_at(ui->input, unit, i);
            char guid[CXPD_GUID_SIZE], name[256], fresh[64];
            size_t now, r;
            cxpd_text messages;
            cxpd_text_init(&messages);
            snprintf(fresh, sizeof(fresh), "zz_smoke_%zu", i);
            if (cxpd_elem_rename_check(ui->input, unit, i, fresh, &messages) != CXPD_OK) {
                cxpd_text_free(&messages);
                continue;
            }
            cxpd_text_free(&messages);
            snprintf(guid, sizeof(guid), "%s", e->guid);
            snprintf(name, sizeof(name), "%s", e->name);
            highlight_element(ui, i);
            if (!edit_rename(ui, i, fresh, 0)) {
                free(original);
                return smoke_fail(ui, unit, "rename of %s to %s failed after its check passed", name, fresh);
            }
            now = cxpd_elem_find(ui->input, unit, guid);
            e = now != NO_ELEMENT ? cxpd_elem_at(ui->input, unit, now) : NULL;
            text = xxwidgets_codeview_text(view);
            if (!e || strcmp(e->name, fresh) || strcmp(text, cxpd_unit_source(ui->input, unit, NULL)) || xxwidgets_codeview_highlight(view) != (uint64_t)now + 1 ||
                !cxpd_unit_edited(ui->input, unit)) {
                free(original);
                return smoke_fail(ui, unit, "after renaming %s the view, the GUID or the highlight is wrong", name);
            }
            for (r = 0; r < e->ref_count; ++r)
                if (memcmp(text + e->refs[r].offset, fresh, strlen(fresh))) {
                    free(original);
                    return smoke_fail(ui, unit, "reference %u:%u of the renamed %s does not read %s", (unsigned)e->refs[r].line, (unsigned)e->refs[r].column, name,
                                      fresh);
                }
            if (!edit_rename(ui, now, name, 0) || !same_source(ui, unit, original)) {
                free(original);
                return smoke_fail(ui, unit, "renaming %s back did not restore the source", name);
            }
            ++renames;
            --budget;
        }
        /* types, defaults and signatures (Python 3) */
        if (cxpd_unit_release(ui->input, unit) >= 0x300) {
            int typed = 0, signed_ = 0;
            for (i = 1; i < cxpd_elem_count(ui->input, unit) && (!typed || !signed_); ++i) {
                const cxpd_elem *e = cxpd_elem_at(ui->input, unit, i);
                char guid[CXPD_GUID_SIZE], path[512];
                size_t now;
                snprintf(guid, sizeof(guid), "%s", e->guid);
                snprintf(path, sizeof(path), "%s", e->path);
                if (!typed && e->kind == CXPD_ELEM_PARAMETER && !e->type && !e->default_text && !(e->flags & (CXPD_ELEM_F_VARARGS | CXPD_ELEM_F_VARKW)) &&
                    !strstr(e->path, "<lambda")) {
                    if (!edit_element(ui, EDIT_TYPE, i, "list[int]", NULL, NULL, 0, 0)) {
                        free(original);
                        return smoke_fail(ui, unit, "setting the type of %s failed", path);
                    }
                    now = cxpd_elem_find(ui->input, unit, guid);
                    e = now != NO_ELEMENT ? cxpd_elem_at(ui->input, unit, now) : NULL;
                    if (!e || !e->type || strcmp(e->type, "list[int]") || !edit_element(ui, EDIT_TYPE, now, "", NULL, NULL, 0, 0) || !same_source(ui, unit, original)) {
                        free(original);
                        return smoke_fail(ui, unit, "the type of %s did not read back or undo", path);
                    }
                    ++types;
                    typed = 1;
                    continue;
                }
                if (!signed_ && e->kind == CXPD_ELEM_FUNCTION && !e->type && !(e->flags & CXPD_ELEM_F_REDEFINED) && !strchr(e->path, '<')) {
                    char param[600];
                    size_t added;
                    if (!edit_element(ui, EDIT_RETURN, i, "str", NULL, NULL, 0, 0)) {
                        free(original);
                        return smoke_fail(ui, unit, "setting the return type of %s failed", path);
                    }
                    now = cxpd_elem_find(ui->input, unit, guid);
                    if (now == NO_ELEMENT || !edit_element(ui, EDIT_ADD, now, "zz_flag", "bool", "False", 1, 0)) {
                        free(original);
                        return smoke_fail(ui, unit, "adding a parameter to %s failed", path);
                    }
                    snprintf(param, sizeof(param), "%s.zz_flag", path);
                    added = cxpd_elem_find(ui->input, unit, param);
                    if (added == NO_ELEMENT || !edit_element(ui, EDIT_DEFAULT, added, "True", NULL, NULL, 0, 0) ||
                        (added = cxpd_elem_find(ui->input, unit, param)) == NO_ELEMENT || !cxpd_elem_at(ui->input, unit, added)->default_text ||
                        strcmp(cxpd_elem_at(ui->input, unit, added)->default_text, "True") || !edit_element(ui, EDIT_REMOVE, added, NULL, NULL, NULL, 0, 0) ||
                        (now = cxpd_elem_find(ui->input, unit, guid)) == NO_ELEMENT || !edit_element(ui, EDIT_RETURN, now, "", NULL, NULL, 0, 0) ||
                        !same_source(ui, unit, original)) {
                        free(original);
                        return smoke_fail(ui, unit, "the signature edits of %s did not undo", path);
                    }
                    ++signatures;
                    signed_ = 1;
                }
            }
        }
        /* Revert */
        for (i = 1; i < cxpd_elem_count(ui->input, unit); ++i)
            if (cxpd_elem_rename_check(ui->input, unit, i, "zz_revert", NULL) == CXPD_OK) {
                if (!edit_rename(ui, i, "zz_revert", 0)) break;
                revert_edits(ui);
                if (cxpd_unit_edited(ui->input, unit) || !same_source(ui, unit, original)) {
                    free(original);
                    return smoke_fail(ui, unit, "Revert did not restore the decompiled source");
                }
                ++reverts;
                break;
            }
        if (!same_source(ui, unit, original)) {
            free(original);
            return smoke_fail(ui, unit, "the source changed");
        }
        free(original);
    }
    printf("smoke-elements: %zu elements, %zu tokens, %zu highlighted, %zu menus, %zu navigated, %zu rows, il %zu lines, %zu renames, %zu type edits, "
           "%zu signature edits, %zu reverts\n",
           elements, tokens, highlighted, menus, navigated, rows, il_lines, renames, types, signatures, reverts);
    select_tab(ui, TAB_SOURCE);
    return 0;
}

/* Opens the input in a hidden window, selects every code object of the
 * first units, builds all three views for each, checks the Source code view,
 * optionally finds text and saves all sources, then closes. */
static int smoke_test(ui_state *ui, const char *file, const char *output, const char *find_text)
{
    size_t units, unit, code, codes = 0, views = 0, rows[TAB_COUNT] = {0};
    int tab, polls;
    if (!open_input(ui, file)) {
        fprintf(stderr, "smoke: cannot open %s\n", file);
        return 1;
    }
    units = cxpd_unit_count(ui->input);
    if (!units) {
        fprintf(stderr, "smoke: no units in %s\n", file);
        return 1;
    }
    for (unit = 0; unit < units && unit < 8; ++unit) {
        size_t count;
        select_node(ui, unit, 0);
        count = cxpd_code_count(ui->input, unit);
        for (code = 0; code < count && code < 64; ++code) {
            select_node(ui, unit, code);
            for (tab = 0; tab < TAB_COUNT; ++tab) {
                size_t lines;
                select_tab(ui, tab);
                refresh_view(ui);
                lines = view_lines(ui, tab);
                if (!lines) {
                    fprintf(stderr, "smoke: empty %d view for %s #%zu\n", tab, cxpd_unit_name(ui->input, unit), code);
                    return 1;
                }
                if (tab == TAB_SOURCE) {
                    size_t size = 0;
                    const char *source = cxpd_unit_source(ui->input, unit, &size);
                    if (source && !strchr(source, '\r') && strcmp(source, xxwidgets_codeview_text(ui->views[tab])) != 0) {
                        fprintf(stderr, "smoke: the Source view does not hold the source of %s\n", cxpd_unit_name(ui->input, unit));
                        return 1;
                    }
                }
                rows[tab] += lines;
                ++views;
            }
            ++codes;
        }
    }
    /* the tree shows the units and, once expanded, their code objects */
    if (xxwidgets_treeview_count(ui->tree) < 1) {
        fprintf(stderr, "smoke: empty tree\n");
        return 1;
    }
    if (smoke_codeview(ui, units)) return 1;
    if (smoke_symbols(ui, units)) return 1;
    if (smoke_elements(ui, units)) return 1;
    select_tab(ui, TAB_SOURCE);
    select_node(ui, 0, 0);
    refresh_view(ui);
    {
        char *status = control_text(ui->status);
        printf("smoke-status: %s\n", status ? status : "");
        free(status);
    }
    if (find_text) {
        int row;
        (void)xxwidgets_widget_set_text(ui->find, find_text);
        row = find_next(ui);
        printf("smoke-find: %s %d\n", find_text, row);
        if (row < 0) return 1;
    }
    if (output) {
        size_t fallbacks, failures, written = save_all_to(ui, output, &fallbacks, &failures);
        printf("smoke-output: %zu written, %zu with fallbacks, %zu failed\n", written, fallbacks, failures);
        if (!written) return 1;
    }
    for (polls = 0; polls < 5; ++polls)
        if (xxwidgets_app_poll(ui->app, 10) != XXWIDGETS_OK) return 1;
    printf("smoke: %s, %zu units, %zu code objects, %zu views, rows source %zu disassembly %zu info %zu symbols %zu il %zu elements %zu, tree %zu nodes, "
           "first unit %s\n",
           file, units, codes, views, rows[TAB_SOURCE], rows[TAB_DISASM], rows[TAB_INFO], rows[TAB_SYMBOLS], rows[TAB_IL], rows[TAB_ELEMENTS],
           xxwidgets_treeview_count(ui->tree),
           cxpd_outcome_name(cxpd_unit_outcome(ui->input, 0)));
    return 0;
}

int cxpythondecompiler_ui_run(int argc, char **argv, xxwidgets_backend backend)
{
    ui_state ui;
    int i, result = 0, columns = 150, rows = 44, positional = 0;
    const char *file = NULL, *smoke_output = NULL, *smoke_find = NULL;
    const char *name = backend == XXWIDGETS_BACKEND_TUI ? "cxpythondecompiler-tui" : "cxpythondecompiler-gui";
    memset(&ui, 0, sizeof(ui));
    ui.unit = ui.code = SIZE_MAX;
    for (i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!positional && !strcmp(arg, "--")) positional = 1;
        else if (!positional && (!strcmp(arg, "--help") || !strcmp(arg, "-h"))) {
            print_help(name);
            return 0;
        } else if (!positional && !strcmp(arg, "--version")) {
            printf("%s %s\n", name, CXPYTHONDECOMPILER_VERSION);
            return 0;
        } else if (!positional && !strcmp(arg, "--smoke-test")) ui.smoke = 1;
        else if (!positional && (!strcmp(arg, "--smoke-output") || !strcmp(arg, "--smoke-find") || !strcmp(arg, "--magic"))) {
            if (++i >= argc) {
                fprintf(stderr, "%s: %s needs a value\n", name, arg);
                return 2;
            }
            if (!strcmp(arg, "--smoke-output")) smoke_output = argv[i];
            else if (!strcmp(arg, "--smoke-find")) smoke_find = argv[i];
            else {
                char *end = NULL;
                unsigned long magic = strtoul(argv[i], &end, 0);
                if (!end || *end || !magic || magic > 0xFFFFu) {
                    fprintf(stderr, "%s: --magic needs a CPython magic number 1..65535\n", name);
                    return 2;
                }
                ui.magic = (uint32_t)magic;
            }
        } else if (!positional && arg[0] == '-' && arg[1]) {
            fprintf(stderr, "%s: unknown option %s (see --help)\n", name, arg);
            return 2;
        } else if (!file) file = arg;
        else {
            fprintf(stderr, "%s: one input at a time\n", name);
            return 2;
        }
    }
    if (ui.smoke && !file) {
        fprintf(stderr, "%s: --smoke-test needs an input\n", name);
        return 2;
    }
    if (backend == XXWIDGETS_BACKEND_TUI) {
        columns = 120;
        rows = 36;
        terminal_size(&columns, &rows);
        if (columns < UI_MIN_WIDTH + 2 || rows < UI_MIN_HEIGHT + 2) {
            fprintf(stderr, "%s needs a terminal of at least %d columns by %d rows.\n", name, UI_MIN_WIDTH + 2, UI_MIN_HEIGHT + 2);
            return 1;
        }
        columns -= 2;
        rows -= 2;
    }
    ui.backend = backend;
    ui.running = 1;
    if (!create_ui(&ui, columns, rows)) {
        fprintf(stderr, "%s: cannot create the %s interface\n", name, backend == XXWIDGETS_BACKEND_TUI ? "terminal" : "native");
        result = 1;
        goto done;
    }
    if (ui.smoke) {
        result = smoke_test(&ui, file, smoke_output, smoke_find);
        goto done;
    }
    if (file) (void)open_input(&ui, file);
    (void)xxwidgets_widget_focus(ui.tree);
    while (ui.running) {
        if (backend == XXWIDGETS_BACKEND_TUI) terminal_resize(&ui);
        if (xxwidgets_app_poll(ui.app, 50) != XXWIDGETS_OK) {
            result = 1;
            break;
        }
        while (ui.running && ui.pending != ACT_NONE) run_pending(&ui);
    }
done:
    close_input(&ui);
    free(ui.input_path);
    free(ui.pending_path);
    free(ui.item_text);
    free(ui.markers);
    free(ui.dis_addresses);
    free(ui.tokens);
    free(ui.row_elements);
    xxwidgets_recent_files_destroy(ui.recent);
    if (ui.window) (void)xxwidgets_widget_destroy(ui.window);
    if (ui.app) (void)xxwidgets_app_destroy(ui.app);
    return result;
}

#ifdef _WIN32
int cxpythondecompiler_ui_windows_arguments(int *argc, char ***argv)
{
    int count = 0;
    wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &count);
    char **values;
    if (!wide) return 0;
    values = (char **)calloc((size_t)count + 1, sizeof(*values));
    if (!values) {
        LocalFree(wide);
        return 0;
    }
    for (int i = 0; i < count; ++i) {
        int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, NULL, 0, NULL, NULL);
        if (!size || !(values[i] = (char *)malloc((size_t)size)) || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, values[i], size, NULL, NULL)) {
            cxpythondecompiler_ui_free_arguments(count, values);
            LocalFree(wide);
            return 0;
        }
    }
    LocalFree(wide);
    *argc = count;
    *argv = values;
    return 1;
}

void cxpythondecompiler_ui_free_arguments(int argc, char **argv)
{
    if (!argv) return;
    for (int i = 0; i < argc; ++i) free(argv[i]);
    free(argv);
}
#endif
