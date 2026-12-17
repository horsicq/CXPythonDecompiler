/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* The CXPythonDecompiler model over xxdecompiler (structured source and the
 * library's fallback marking), xxbyte (code-object walk, dis-style listing,
 * constants, names, line and exception tables) and xxfclib (files). The
 * output-name rules follow CXDecompiler's python_batch.c (same author, MIT). */
#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#include "core.h"
#include "core_private.h"
#include "elements.h"

#include <xxbyte/xxbyte.h>
#include <xxbyte/xxbyte_python.h>
#include <xxbyte/xxbyte_xxfc.h>
#include <xxdecompiler/xxdecompiler_mode.h>
#include <xxdecompiler/xxdecompiler_python.h>
#include <xxfclib/algo/store/xx_store.h>
#include <xxsymbols/xxsym_query.h>
#include <xxfclib/io/xx_io.h>

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#ifndef XXBYTE_MODE_AUTO
#define XXBYTE_MODE_AUTO 0xFFFFFFFFu
#endif

#define CXPD_PATH_MAX 16384u
#define CXPD_MAX_UNIT_BYTES (64u * 1024u * 1024u)
#define CXPD_MAX_UNITS 4096u
#define CXPD_NAME_MAX 4096u

typedef struct cxpd_unit {
    char *name;
    char *path;    /* file units */
    size_t member; /* archive units */
    uint64_t file_size;
    int loaded, load_failed;
    char error[256];
    uint8_t *data;
    size_t size;
    xxbyte_python_file *file;
    cxpd_header header;
    uint32_t release, magic;
    cxpd_code *codes;
    size_t code_count;
    /* archive members: the library's disassembly listing, one section per code object */
    char *dis;
    size_t dis_size;
    size_t *dis_begin, *dis_end;
    /* decompile */
    int decompiled;
    cxpd_outcome outcome;
    char *source;
    size_t source_size;
    size_t structured, fallback, failed;
    char diagnostic[256];
    /* edits (elements.c): the decompiled source kept for revert, the model */
    char *original_source;
    size_t original_size, edits;
    void *model;
    /* symbols and line rows: an xxsymbols module over data (not copied) */
    xxsym_module *symbols;
    int symbols_tried;
    cxpd_sym_status symbols_status;
    char symbols_error[256];
    cxpd_symbol *symbol_list;
    size_t symbol_count;
    size_t *symbol_order; /* symbol indexes by address */
} cxpd_unit;

struct cxpd_input {
    cxpd_input_kind kind;
    char *path;
    uint32_t magic;
    cxpd_unit *units;
    size_t count, capacity;
    xxdecompiler_python_archive *archive;
    char **written;
    size_t written_count, written_capacity;
    int failed_alloc;
};

/* ------------------------------------------------------------------ text */

void cxpd_text_init(cxpd_text *text)
{
    memset(text, 0, sizeof(*text));
}

void cxpd_text_free(cxpd_text *text)
{
    free(text->data);
    memset(text, 0, sizeof(*text));
}

int cxpd_text_append(cxpd_text *text, const char *bytes, size_t size)
{
    if (text->failed) return 0;
    if (size > SIZE_MAX - text->size - 1) {
        text->failed = 1;
        return 0;
    }
    if (text->size + size + 1 > text->capacity) {
        size_t capacity = text->capacity ? text->capacity : 256;
        char *grown;
        while (capacity < text->size + size + 1) {
            if (capacity > SIZE_MAX / 2) {
                capacity = text->size + size + 1;
                break;
            }
            capacity *= 2;
        }
        grown = (char *)realloc(text->data, capacity);
        if (!grown) {
            text->failed = 1;
            return 0;
        }
        text->data = grown;
        text->capacity = capacity;
    }
    if (size) memcpy(text->data + text->size, bytes, size);
    text->size += size;
    text->data[text->size] = 0;
    return 1;
}

int cxpd_text_puts(cxpd_text *text, const char *string)
{
    return cxpd_text_append(text, string ? string : "", string ? strlen(string) : 0);
}

int cxpd_text_vprintf(cxpd_text *text, const char *format, va_list args)
{
    char small[512];
    va_list copy;
    int length;
    va_copy(copy, args);
    length = vsnprintf(small, sizeof(small), format, copy);
    va_end(copy);
    if (length < 0) {
        text->failed = 1;
        return 0;
    }
    if ((size_t)length < sizeof(small)) return cxpd_text_append(text, small, (size_t)length);
    {
        char *large = (char *)malloc((size_t)length + 1);
        int ok;
        if (!large) {
            text->failed = 1;
            return 0;
        }
        vsnprintf(large, (size_t)length + 1, format, args);
        ok = cxpd_text_append(text, large, (size_t)length);
        free(large);
        return ok;
    }
}

int cxpd_text_printf(cxpd_text *text, const char *format, ...)
{
    va_list args;
    int ok;
    va_start(args, format);
    ok = cxpd_text_vprintf(text, format, args);
    va_end(args);
    return ok;
}

int cxpd_text_json(cxpd_text *text, const char *string)
{
    const unsigned char *p = (const unsigned char *)(string ? string : "");
    char escape[16];
    if (!cxpd_text_append(text, "\"", 1)) return 0;
    for (; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            escape[0] = '\\';
            escape[1] = (char)*p;
            cxpd_text_append(text, escape, 2);
        } else if (*p < 32 || *p == 127) {
            snprintf(escape, sizeof(escape), "\\u%04x", *p);
            cxpd_text_puts(text, escape);
        } else if (*p >= 128) {
            uint32_t cp = 0, minimum = 0;
            unsigned more = 0, j;
            if (*p >= 194 && *p < 224) {
                cp = *p & 31u;
                more = 1;
                minimum = 128;
            } else if (*p >= 224 && *p < 240) {
                cp = *p & 15u;
                more = 2;
                minimum = 2048;
            } else if (*p >= 240 && *p < 245) {
                cp = *p & 7u;
                more = 3;
                minimum = 65536;
            }
            for (j = 0; j < more; ++j) {
                unsigned char c = p[j + 1];
                if (!c || (c & 192u) != 128u) break;
                cp = (cp << 6) | (c & 63u);
            }
            if (!more || j != more || cp < minimum || cp > 0x10ffffu || (cp >= 0xd800u && cp < 0xe000u)) {
                snprintf(escape, sizeof(escape), "\\u%04x", *p);
                cxpd_text_puts(text, escape);
            } else {
                cxpd_text_append(text, (const char *)p, more + 1);
                p += more;
            }
        } else cxpd_text_append(text, (const char *)p, 1);
    }
    return cxpd_text_append(text, "\"", 1);
}

/* --------------------------------------------------------------- helpers */

static char *copy_string(const char *text)
{
    size_t size = strlen(text ? text : "") + 1;
    char *copy = (char *)malloc(size);
    if (copy) memcpy(copy, text ? text : "", size);
    return copy;
}

static void put_error(char *error, size_t size, const char *format, ...)
{
    va_list args;
    if (!error || !size) return;
    va_start(args, format);
    vsnprintf(error, size, format, args);
    va_end(args);
}

static int suffix(const char *text, const char *end)
{
    size_t a = strlen(text), b = strlen(end);
    if (a < b) return 0;
    text += a - b;
    while (*end)
        if (tolower((unsigned char)*text++) != tolower((unsigned char)*end++)) return 0;
    return 1;
}

/* 2 directory, 1 file, 3 link/reparse point, -1 missing. */
static int path_kind(const char *path)
{
#ifdef _WIN32
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *wide;
    DWORD attributes;
    if (count <= 0) return -1;
    wide = (wchar_t *)malloc((size_t)count * sizeof(wchar_t));
    if (!wide) return -1;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, count);
    attributes = GetFileAttributesW(wide);
    free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) return -1;
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return 3;
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? 2 : 1;
#else
    struct stat st;
    if (lstat(path, &st)) return -1;
    if (S_ISLNK(st.st_mode)) {
        if (stat(path, &st)) return 3;
    }
    return S_ISDIR(st.st_mode) ? 2 : 1;
#endif
}

static uint8_t *read_file(const char *path, size_t *size, uint64_t *total, char *error, size_t error_size)
{
    xx_io_device *device = xx_io_file_open(path, "rb");
    int64_t length;
    uint8_t *data;
    *size = 0;
    if (!device) {
        put_error(error, error_size, "cannot open %s", path);
        return NULL;
    }
    length = xx_io_total_size(device);
    if (total) *total = length > 0 ? (uint64_t)length : 0;
    if (length < 0) {
        xx_io_close(device);
        put_error(error, error_size, "cannot read %s", path);
        return NULL;
    }
    if ((uint64_t)length > CXPD_MAX_UNIT_BYTES) {
        xx_io_close(device);
        put_error(error, error_size, "%s is larger than %u MiB", path, CXPD_MAX_UNIT_BYTES >> 20);
        return NULL;
    }
    data = (uint8_t *)malloc(length ? (size_t)length : 1);
    if (!data) {
        xx_io_close(device);
        put_error(error, error_size, "out of memory reading %s", path);
        return NULL;
    }
    if (length && !xx_io_read_at(device, 0, data, (size_t)length)) {
        free(data);
        xx_io_close(device);
        put_error(error, error_size, "cannot read %s", path);
        return NULL;
    }
    xx_io_close(device);
    *size = (size_t)length;
    return data;
}

static const char *base_name(const char *path)
{
    const char *name = path, *p;
    for (p = path; *p; ++p)
        if (*p == '/' || *p == '\\') name = p + 1;
    return *name ? name : path;
}

const char *cxpd_release_text(uint32_t release, char *buffer, size_t size)
{
    if (!release) snprintf(buffer, size, "?");
    else snprintf(buffer, size, "%u.%u", (unsigned)(release >> 8), (unsigned)(release & 0xFFu));
    return buffer;
}

const char *cxpd_kind_name(cxpd_input_kind kind)
{
    switch (kind) {
        case CXPD_INPUT_PYC: return "pyc";
        case CXPD_INPUT_MARSHAL: return "marshal";
        case CXPD_INPUT_DIRECTORY: return "directory";
        case CXPD_INPUT_ARCHIVE: return "archive";
    }
    return "?";
}

const char *cxpd_outcome_name(cxpd_outcome outcome)
{
    switch (outcome) {
        case CXPD_OUTCOME_PENDING: return "pending";
        case CXPD_OUTCOME_PROVEN: return "proven";
        case CXPD_OUTCOME_FALLBACK: return "fallback";
        case CXPD_OUTCOME_FAILED: return "failed";
    }
    return "?";
}

/* ------------------------------------------------------------------ open */

static cxpd_unit *add_unit(cxpd_input *input, const char *name, const char *path)
{
    cxpd_unit *unit;
    if (input->count == input->capacity) {
        size_t capacity = input->capacity ? input->capacity * 2 : 8;
        cxpd_unit *grown = (cxpd_unit *)realloc(input->units, capacity * sizeof(*grown));
        if (!grown) return NULL;
        input->units = grown;
        input->capacity = capacity;
    }
    unit = &input->units[input->count];
    memset(unit, 0, sizeof(*unit));
    unit->name = copy_string(name);
    unit->path = path ? copy_string(path) : NULL;
    if (!unit->name || (path && !unit->path)) {
        free(unit->name);
        free(unit->path);
        return NULL;
    }
    ++input->count;
    return unit;
}

static void walk_unit(const char *path, const char *relative, void *context)
{
    cxpd_input *input = (cxpd_input *)context;
    if (input->failed_alloc) return;
    if (!add_unit(input, relative, path)) input->failed_alloc = 1;
}

static int looks_like_pyc(const uint8_t *data, size_t size)
{
    xxbyte_python_pyc_header header;
    if (xxbyte_python_parse_pyc_header(data, size, &header) == XXBYTE_STATUS_OK) return 1;
    return xxbyte_python_dialect_from_header(data, size) != XXBYTE_PYTHON_DIALECT_UNKNOWN;
}

cxpd_status cxpd_open(const char *path, uint32_t magic, cxpd_input **out, char *error, size_t error_size)
{
    cxpd_input *input;
    int kind;
    if (out) *out = NULL;
    if (error && error_size) error[0] = 0;
    if (!path || !*path || !out) {
        put_error(error, error_size, "no input");
        return CXPD_INVALID;
    }
    if (magic > 0xFFFFu) {
        put_error(error, error_size, "magic %u is not a 16-bit CPython magic number", (unsigned)magic);
        return CXPD_INVALID;
    }
    kind = path_kind(path);
    if (kind < 0) {
        put_error(error, error_size, "%s: no such file or folder", path);
        return CXPD_INPUT_ERROR;
    }
    input = (cxpd_input *)calloc(1, sizeof(*input));
    if (!input) return CXPD_NO_MEMORY;
    input->path = copy_string(path);
    input->magic = magic;
    if (!input->path) {
        free(input);
        return CXPD_NO_MEMORY;
    }
    if (kind == 2) {
        xxdecompiler_status status;
        if (magic) {
            put_error(error, error_size, "--magic applies to one bare marshal file, not a folder");
            cxpd_close(input);
            return CXPD_INVALID;
        }
        input->kind = CXPD_INPUT_DIRECTORY;
        status = xxdecompiler_python_walk_directory(path, CXPD_MAX_UNITS, walk_unit, input);
        if (input->failed_alloc) {
            cxpd_close(input);
            return CXPD_NO_MEMORY;
        }
        if (status != XXDECOMPILER_OK) {
            put_error(error, error_size, "%s: folder traversal failed: %s", path, xxdecompiler_status_string(status));
            cxpd_close(input);
            return status == XXDECOMPILER_LIMIT_REACHED ? CXPD_LIMIT : CXPD_INPUT_ERROR;
        }
        *out = input;
        return CXPD_OK;
    }
    if (magic) {
        input->kind = CXPD_INPUT_MARSHAL;
        if (!add_unit(input, base_name(path), path)) {
            cxpd_close(input);
            return CXPD_NO_MEMORY;
        }
        input->units[0].magic = magic;
        *out = input;
        return CXPD_OK;
    }
    {
        uint8_t head[16];
        size_t got = 0;
        xx_io_device *device = xx_io_file_open(path, "rb");
        if (!device) {
            put_error(error, error_size, "cannot open %s", path);
            cxpd_close(input);
            return CXPD_INPUT_ERROR;
        }
        {
            int64_t total = xx_io_total_size(device);
            got = total < 0 ? 0 : total < (int64_t)sizeof(head) ? (size_t)total : sizeof(head);
            if (got && !xx_io_read_at(device, 0, head, got)) got = 0;
        }
        xx_io_close(device);
        if (looks_like_pyc(head, got) || suffix(path, ".pyc") || suffix(path, ".pyo")) {
            input->kind = CXPD_INPUT_PYC;
            if (!add_unit(input, base_name(path), path)) {
                cxpd_close(input);
                return CXPD_NO_MEMORY;
            }
            *out = input;
            return CXPD_OK;
        }
    }
    {
        xxdecompiler_python_archive_limits limits;
        xxdecompiler_status status = XXDECOMPILER_OK;
        size_t i, count;
        int archive_name = suffix(path, ".zip") || suffix(path, ".egg") || suffix(path, ".whl") || suffix(path, ".pyz") || suffix(path, ".pkg");
        memset(&limits, 0, sizeof(limits));
        limits.struct_size = sizeof(limits);
        limits.version = 1;
        limits.max_milliseconds = 120000;
        input->archive = xxdecompiler_python_archive_open_file(path, &limits, &status);
        if (!input->archive) {
            put_error(error, error_size, archive_name ? "%s: archive not readable: %s" : "%s: not a .pyc, bare marshal (use --magic), folder or Python archive (%s)", path,
                      xxdecompiler_status_string(status));
            cxpd_close(input);
            return CXPD_INPUT_ERROR;
        }
        count = xxdecompiler_python_archive_count(input->archive);
        if (!count && !archive_name) {
            put_error(error, error_size, "%s: not a .pyc, bare marshal (use --magic), folder or Python archive", path);
            cxpd_close(input);
            return CXPD_INPUT_ERROR;
        }
        input->kind = CXPD_INPUT_ARCHIVE;
        for (i = 0; i < count; ++i) {
            xxdecompiler_python_member member;
            cxpd_unit *unit;
            memset(&member, 0, sizeof(member));
            if (xxdecompiler_python_archive_member(input->archive, i, &member) != XXDECOMPILER_OK) continue;
            unit = add_unit(input, member.name ? member.name : "?", NULL);
            if (!unit) {
                cxpd_close(input);
                return CXPD_NO_MEMORY;
            }
            unit->member = i;
            unit->magic = member.magic;
            unit->file_size = member.size;
        }
        *out = input;
        return CXPD_OK;
    }
}

static void free_unit(cxpd_unit *unit)
{
    size_t i;
    for (i = 0; i < unit->code_count; ++i) {
        free(unit->codes[i].name);
        free(unit->codes[i].qualname);
    }
    free(unit->codes);
    if (unit->file) xxbyte_python_close(unit->file);
    if (unit->symbols) (void)xxsym_module_release(unit->symbols); /* before its bytes */
    free(unit->symbol_list);
    free(unit->symbol_order);
    free(unit->data);
    free(unit->dis);
    free(unit->dis_begin);
    free(unit->dis_end);
    free(unit->source);
    free(unit->original_source);
    cxpd__model_free(unit->model);
    free(unit->name);
    free(unit->path);
}

void cxpd_close(cxpd_input *input)
{
    size_t i;
    if (!input) return;
    for (i = 0; i < input->count; ++i) free_unit(&input->units[i]);
    for (i = 0; i < input->written_count; ++i) free(input->written[i]);
    free(input->written);
    free(input->units);
    if (input->archive) xxdecompiler_python_archive_close(input->archive);
    free(input->path);
    free(input);
}

cxpd_input_kind cxpd_kind(const cxpd_input *input)
{
    return input->kind;
}

const char *cxpd_path(const cxpd_input *input)
{
    return input->path;
}

size_t cxpd_unit_count(const cxpd_input *input)
{
    return input ? input->count : 0;
}

const char *cxpd_unit_name(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].name : "";
}

uint64_t cxpd_unit_size(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].file_size : 0;
}

/* ------------------------------------------------------------------ load */

static int read_unit_bytes(cxpd_unit *unit, char *error, size_t error_size)
{
    if (unit->data || !unit->path) return unit->data != NULL;
    unit->data = read_file(unit->path, &unit->size, &unit->file_size, error, error_size);
    return unit->data != NULL;
}

static char *code_text(xxbyte_python_file *file, size_t index, uint32_t what)
{
    char buffer[CXPD_NAME_MAX];
    xxbyte_python_code_text(file, index, what, buffer, sizeof(buffer));
    return copy_string(buffer);
}

#define CXPD_CO_OPTIMIZED 0x0001u
#define CXPD_CO_NEWLOCALS 0x0002u

/* Before 3.11 there is no co_qualname: rebuild it as the compiler does,
 * "<parent>.<locals>.<name>" inside functions and lambdas, "<parent>.<name>"
 * in class bodies and comprehensions (compiler_set_qualname: a comprehension
 * scope is not a function scope, though its code has CO_NEWLOCALS). */
static int is_comprehension_name(const char *name)
{
    return !strcmp(name, "<listcomp>") || !strcmp(name, "<setcomp>") || !strcmp(name, "<dictcomp>") || !strcmp(name, "<genexpr>");
}

static char *rebuilt_qualname(const cxpd_unit *unit, const cxpd_code *code)
{
    const cxpd_code *parent;
    const char *separator;
    size_t size;
    char *text;
    if (code->parent == CXPD_NO_PARENT || code->parent == 0 || code->parent >= unit->code_count) return copy_string(code->name);
    parent = &unit->codes[code->parent];
    separator = (parent->flags & CXPD_CO_NEWLOCALS) && !is_comprehension_name(parent->name) ? ".<locals>." : ".";
    size = strlen(parent->qualname) + strlen(separator) + strlen(code->name) + 1;
    text = (char *)malloc(size);
    if (text) snprintf(text, size, "%s%s%s", parent->qualname, separator, code->name);
    return text;
}

static int load_from_bytes(cxpd_unit *unit, int marshal, char *error, size_t error_size)
{
    xxbyte_status status;
    size_t i, count;
    if (marshal) {
        /* bare marshal */
        status = xxbyte_python_open_marshal((uint16_t)unit->magic, unit->data, unit->size, 0, &unit->file);
    } else {
        xxbyte_python_pyc_header header;
        if (xxbyte_python_parse_pyc_header(unit->data, unit->size, &header) == XXBYTE_STATUS_OK) {
            unit->header.valid = 1;
            unit->header.magic = header.magic;
            unit->header.release = header.mode;
            unit->header.header_size = header.header_size;
            unit->header.flags = header.flags;
            unit->header.mtime = header.mtime;
            unit->header.source_size = header.source_size;
            unit->header.source_hash = header.source_hash;
            unit->header.hash_based = (header.flags & XXBYTE_PYTHON_PYC_HASH_BASED) != 0;
            unit->header.check_source = (header.flags & XXBYTE_PYTHON_PYC_CHECK_SOURCE) != 0;
            unit->magic = header.magic;
            unit->release = header.mode;
        } else if (unit->size >= 2) unit->magic = (uint32_t)unit->data[0] | ((uint32_t)unit->data[1] << 8);
        status = xxbyte_python_open_pyc(XXBYTE_MODE_AUTO, unit->data, unit->size, &unit->file);
    }
    if (status != XXBYTE_STATUS_OK) {
        unit->file = NULL;
        put_error(error, error_size, "%s: cannot read the code objects: %s", unit->name, xxbyte_status_string(status));
        return 0;
    }
    unit->release = xxbyte_python_file_mode(unit->file);
    count = xxbyte_python_code_count(unit->file);
    unit->codes = (cxpd_code *)calloc(count ? count : 1, sizeof(*unit->codes));
    if (!unit->codes) {
        put_error(error, error_size, "out of memory");
        return 0;
    }
    for (i = 0; i < count; ++i) {
        xxbyte_python_code_object object;
        cxpd_code *code = &unit->codes[i];
        memset(&object, 0, sizeof(object));
        xxbyte_python_get_code(unit->file, i, &object);
        code->index = i;
        code->parent = object.parent == XXBYTE_PYTHON_NO_PARENT ? CXPD_NO_PARENT : (size_t)object.parent;
        code->depth = object.depth;
        code->first_line = object.first_line;
        code->flags = object.flags;
        code->object_offset = object.offset;
        code->code_offset = object.code_offset;
        code->code_size = object.code_size;
        code->outcome = -1;
        code->name = code_text(unit->file, i, 0);
        unit->code_count = i + 1;
        if (!code->name) {
            put_error(error, error_size, "out of memory");
            return 0;
        }
        code->qualname = unit->release >= XXBYTE_PYTHON_MODE(3, 11) ? code_text(unit->file, i, 1) : rebuilt_qualname(unit, code);
        if (!code->qualname) {
            put_error(error, error_size, "out of memory");
            return 0;
        }
    }
    if (xxbyte_python_walk_truncated(unit->file)) put_error(error, error_size, "%s: code-object walk truncated at %u entries", unit->name, XXBYTE_PYTHON_MAX_CODE_OBJECTS);
    return 1;
}

/* "# CPython 3.13, first line 3; 20 code bytes" */
static void parse_dis_heading(const char *line, size_t length, uint32_t *release, int32_t *first_line, uint32_t *code_size)
{
    char copy[160];
    unsigned major = 0, minor = 0, size = 0;
    int first = 0;
    if (length >= sizeof(copy)) length = sizeof(copy) - 1;
    memcpy(copy, line, length);
    copy[length] = 0;
    if (sscanf(copy, "# CPython %u.%u, first line %d; %u code bytes", &major, &minor, &first, &size) == 4) {
        if (release && !*release) *release = (major << 8) | minor;
        *first_line = first;
        *code_size = size;
    }
}

static int load_member(cxpd_input *input, cxpd_unit *unit, char *error, size_t error_size)
{
    xxdecompiler_unit_options options = {sizeof(options), XXDECOMPILER_UNIT_VERSION, XXDECOMPILER_UNIT_DIS, 0, 0};
    xxdecompiler_unit_result result;
    xxdecompiler_status status;
    size_t i, position = 0;
    memset(&result, 0, sizeof(result));
    status = xxdecompiler_python_archive_decompile(input->archive, unit->member, &options, NULL, &result);
    if (status != XXDECOMPILER_OK || !result.source) {
        put_error(error, error_size, "%s: %s%s%s", unit->name, xxdecompiler_status_string(status != XXDECOMPILER_OK ? status : result.status),
                  result.diagnostic[0] ? ": " : "", result.diagnostic);
        xxdecompiler_unit_result_free(&result);
        return 0;
    }
    unit->dis = (char *)malloc(result.source_size + 1);
    unit->codes = (cxpd_code *)calloc(result.code_object_count ? result.code_object_count : 1, sizeof(*unit->codes));
    unit->dis_begin = (size_t *)calloc(result.code_object_count ? result.code_object_count : 1, sizeof(size_t));
    unit->dis_end = (size_t *)calloc(result.code_object_count ? result.code_object_count : 1, sizeof(size_t));
    if (!unit->dis || !unit->codes || !unit->dis_begin || !unit->dis_end) {
        xxdecompiler_unit_result_free(&result);
        put_error(error, error_size, "out of memory");
        return 0;
    }
    memcpy(unit->dis, result.source, result.source_size);
    unit->dis[result.source_size] = 0;
    unit->dis_size = result.source_size;
    for (i = 0; i < result.code_object_count; ++i) {
        cxpd_code *code = &unit->codes[i];
        const char *qualified = result.code_objects[i].qualified_name ? result.code_objects[i].qualified_name : "";
        const char *last = qualified, *p;
        size_t k, best = 0, best_length = 0;
        for (p = qualified; *p; ++p)
            if (*p == '.') last = p + 1;
        code->index = i;
        code->qualname = copy_string(qualified);
        code->name = copy_string(last);
        unit->code_count = i + 1;
        if (!code->qualname || !code->name) {
            xxdecompiler_unit_result_free(&result);
            put_error(error, error_size, "out of memory");
            return 0;
        }
        code->first_line = -1;
        code->flags = CXPD_UNKNOWN;
        code->object_offset = CXPD_UNKNOWN;
        code->code_offset = CXPD_UNKNOWN;
        code->code_size = CXPD_UNKNOWN;
        code->outcome = -1;
        /* nesting from the qualified name: the longest earlier prefix */
        code->parent = i ? 0 : CXPD_NO_PARENT;
        for (k = 1; k < i; ++k) {
            size_t length = strlen(unit->codes[k].qualname);
            if (length > best_length && !strncmp(qualified, unit->codes[k].qualname, length) && qualified[length] == '.') {
                best = k;
                best_length = length;
            }
        }
        if (best) code->parent = best;
        code->depth = code->parent == CXPD_NO_PARENT ? 0 : unit->codes[code->parent].depth + 1;
        /* the listing section: "# <qualname>" then "# disassembly/raw syntax ..." */
        unit->dis_begin[i] = unit->dis_end[i] = SIZE_MAX;
        while (position < unit->dis_size) {
            const char *line = unit->dis + position, *end = strchr(line, '\n');
            size_t length = end ? (size_t)(end - line) : strlen(line);
            const char *next = end ? end + 1 : line + length;
            if (length == strlen(qualified) + 2 && line[0] == '#' && line[1] == ' ' && !memcmp(line + 2, qualified, length - 2) &&
                !strncmp(next, "# disassembly", 13)) {
                const char *third = strchr(next, '\n');
                unit->dis_begin[i] = position;
                if (third) {
                    const char *heading = third + 1, *heading_end = strchr(heading, '\n');
                    parse_dis_heading(heading, heading_end ? (size_t)(heading_end - heading) : strlen(heading), &unit->release, &code->first_line,
                                      &code->code_size);
                }
                position = (size_t)(next - unit->dis);
                break;
            }
            position = (size_t)(next - unit->dis);
        }
        if (i && unit->dis_begin[i] != SIZE_MAX && unit->dis_begin[i - 1] != SIZE_MAX) unit->dis_end[i - 1] = unit->dis_begin[i];
    }
    if (unit->code_count && unit->dis_begin[unit->code_count - 1] != SIZE_MAX) unit->dis_end[unit->code_count - 1] = unit->dis_size;
    if (!unit->release && unit->magic) unit->release = xxbyte_python_mode_from_magic((uint16_t)unit->magic);
    xxdecompiler_unit_result_free(&result);
    return 1;
}

cxpd_status cxpd_unit_load(cxpd_input *input, size_t index, char *error, size_t error_size)
{
    cxpd_unit *unit;
    char local[256];
    if (error && error_size) error[0] = 0;
    if (!input || index >= input->count) return CXPD_INVALID;
    unit = &input->units[index];
    if (unit->loaded) return CXPD_OK;
    if (unit->load_failed) {
        put_error(error, error_size, "%s", unit->error);
        return CXPD_INPUT_ERROR;
    }
    local[0] = 0;
    if (input->kind == CXPD_INPUT_ARCHIVE) {
        if (!load_member(input, unit, local, sizeof(local))) goto failed;
    } else {
        if (!read_unit_bytes(unit, local, sizeof(local))) goto failed;
        if (!load_from_bytes(unit, input->kind == CXPD_INPUT_MARSHAL, local, sizeof(local))) goto failed;
        if (local[0]) put_error(error, error_size, "%s", local); /* warning only */
    }
    unit->loaded = 1;
    return CXPD_OK;
failed:
    unit->load_failed = 1;
    snprintf(unit->error, sizeof(unit->error), "%s", local[0] ? local : "cannot load the unit");
    put_error(error, error_size, "%s", unit->error);
    return CXPD_INPUT_ERROR;
}

int cxpd_unit_loaded(const cxpd_input *input, size_t unit)
{
    return unit < input->count && input->units[unit].loaded;
}

const char *cxpd_unit_error(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].error : "";
}

const cxpd_header *cxpd_unit_header(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? &input->units[unit].header : NULL;
}

uint32_t cxpd_unit_release(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].release : 0;
}

uint32_t cxpd_unit_magic(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].magic : 0;
}

int cxpd_unit_has_bytes(const cxpd_input *input, size_t unit)
{
    return unit < input->count && input->units[unit].file != NULL;
}

size_t cxpd_code_count(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].code_count : 0;
}

const cxpd_code *cxpd_code_at(const cxpd_input *input, size_t unit, size_t code)
{
    return unit < input->count && code < input->units[unit].code_count ? &input->units[unit].codes[code] : NULL;
}

size_t cxpd_find_code(const cxpd_input *input, size_t index, const char *text)
{
    const cxpd_unit *unit;
    size_t i;
    if (!input || index >= input->count || !text) return SIZE_MAX;
    unit = &input->units[index];
    for (i = 0; i < unit->code_count; ++i)
        if (!strcmp(unit->codes[i].qualname, text)) return i;
    for (i = 0; i < unit->code_count; ++i)
        if (!strcmp(unit->codes[i].name, text)) return i;
    return SIZE_MAX;
}

/* ------------------------------------------------------------- decompile */

static void apply_outcomes(cxpd_unit *unit, const xxdecompiler_unit_result *result)
{
    size_t i, k;
    int by_index = result->code_object_count == unit->code_count;
    for (i = 0; i < result->code_object_count; ++i) {
        const xxdecompiler_unit_code_result *entry = &result->code_objects[i];
        cxpd_code *code = NULL;
        if (by_index) code = &unit->codes[i];
        else
            for (k = 0; k < unit->code_count && !code; ++k)
                if (unit->codes[k].outcome < 0 && entry->qualified_name &&
                    (!strcmp(unit->codes[k].qualname, entry->qualified_name) || !strcmp(unit->codes[k].name, entry->qualified_name)))
                    code = &unit->codes[k];
        if (!code) continue;
        code->outcome = (int)entry->outcome;
        if (entry->outcome == XXDECOMPILER_CODE_STRUCTURED) code->reason[0] = 0;
        else if (entry->opcode[0])
            snprintf(code->reason, sizeof(code->reason), "%s (at +%u, %s)", entry->reason, (unsigned)entry->offset, entry->opcode);
        else snprintf(code->reason, sizeof(code->reason), "%s", entry->reason);
    }
}

cxpd_status cxpd_unit_decompile(cxpd_input *input, size_t index, int lines)
{
    xxdecompiler_unit_options options = {sizeof(options), XXDECOMPILER_UNIT_VERSION, XXDECOMPILER_UNIT_SOURCE, 0, 0};
    xxdecompiler_python_presentation presentation;
    xxdecompiler_unit_result result;
    xxdecompiler_status status = XXDECOMPILER_OK;
    xxdecompiler_program *program = NULL;
    cxpd_unit *unit;
    char error[256];
    if (!input || index >= input->count) return CXPD_INVALID;
    unit = &input->units[index];
    if (unit->decompiled) return unit->outcome == CXPD_OUTCOME_FAILED ? CXPD_INPUT_ERROR : CXPD_OK;
    (void)cxpd_unit_load(input, index, error, sizeof(error)); /* code-object names for the outcomes */
    memset(&presentation, 0, sizeof(presentation));
    presentation.struct_size = sizeof(presentation);
    presentation.version = 1;
    presentation.lines = lines != 0;
    memset(&result, 0, sizeof(result));
    unit->diagnostic[0] = 0;
    if (input->kind == CXPD_INPUT_ARCHIVE) {
        status = xxdecompiler_python_archive_decompile(input->archive, unit->member, &options, &presentation, &result);
    } else {
        error[0] = 0;
        if (!read_unit_bytes(unit, error, sizeof(error))) {
            snprintf(unit->diagnostic, sizeof(unit->diagnostic), "%s", error[0] ? error : "cannot read the unit");
            status = XXDECOMPILER_IO_ERROR;
        } else if (input->kind == CXPD_INPUT_MARSHAL) {
            program = xxdecompiler_open_python_marshal(unit->data, unit->size, unit->magic, &status);
        } else {
            xxdecompiler_open_options open = {sizeof(open), XXDECOMPILER_UNIT_VERSION, true};
            const char *policy = xxdecompiler_python_input_diagnostic(unit->data, unit->size);
            if (policy) {
                snprintf(unit->diagnostic, sizeof(unit->diagnostic), "%s", policy);
                status = XXDECOMPILER_UNSUPPORTED;
            } else program = xxdecompiler_open_memory(unit->data, unit->size, &open, &status);
        }
        if (program && !xxdecompiler_unit_count(program)) {
            status = XXDECOMPILER_UNSUPPORTED;
            snprintf(unit->diagnostic, sizeof(unit->diagnostic), "not a Python module unit");
        } else if (program) status = xxdecompiler_decompile_python_unit(program, 0, &options, &presentation, &result);
        else if (status == XXDECOMPILER_OK) status = XXDECOMPILER_INVALID_IMAGE;
    }
    unit->decompiled = 1;
    if (status != XXDECOMPILER_OK || result.status != XXDECOMPILER_OK || !result.source) {
        if (!unit->diagnostic[0]) {
            xxdecompiler_status shown = status != XXDECOMPILER_OK ? status : result.status;
            snprintf(unit->diagnostic, sizeof(unit->diagnostic), "%s%s%s", xxdecompiler_status_string(shown), result.diagnostic[0] ? ": " : "",
                     result.diagnostic);
        }
        unit->outcome = CXPD_OUTCOME_FAILED;
        apply_outcomes(unit, &result);
        xxdecompiler_unit_result_free(&result);
        xxdecompiler_close(program);
        return CXPD_INPUT_ERROR;
    }
    unit->source = (char *)malloc(result.source_size + 1);
    if (!unit->source) {
        unit->decompiled = 0;
        xxdecompiler_unit_result_free(&result);
        xxdecompiler_close(program);
        return CXPD_NO_MEMORY;
    }
    memcpy(unit->source, result.source, result.source_size);
    unit->source[result.source_size] = 0;
    unit->source_size = result.source_size;
    unit->structured = result.structured_count;
    unit->fallback = result.fallback_count;
    unit->failed = result.failed_count;
    /* Only the library's own complete flag proves a module. */
    unit->outcome = result.complete && !result.fallback_count && !result.failed_count ? CXPD_OUTCOME_PROVEN : CXPD_OUTCOME_FALLBACK;
    if (result.diagnostic[0]) snprintf(unit->diagnostic, sizeof(unit->diagnostic), "%s", result.diagnostic);
    apply_outcomes(unit, &result);
    xxdecompiler_unit_result_free(&result);
    xxdecompiler_close(program);
    return CXPD_OK;
}

cxpd_outcome cxpd_unit_outcome(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].outcome : CXPD_OUTCOME_FAILED;
}

const char *cxpd_unit_source(const cxpd_input *input, size_t unit, size_t *size)
{
    if (size) *size = 0;
    if (unit >= input->count || !input->units[unit].source) return NULL;
    if (size) *size = input->units[unit].source_size;
    return input->units[unit].source;
}

const char *cxpd_unit_diagnostic(const cxpd_input *input, size_t unit)
{
    return unit < input->count ? input->units[unit].diagnostic : "";
}

void cxpd_unit_counts(const cxpd_input *input, size_t unit, size_t *structured, size_t *fallback, size_t *failed)
{
    const cxpd_unit *u = unit < input->count ? &input->units[unit] : NULL;
    if (structured) *structured = u ? u->structured : 0;
    if (fallback) *fallback = u ? u->fallback : 0;
    if (failed) *failed = u ? u->failed : 0;
}

void cxpd_unit_forget(cxpd_input *input, size_t index)
{
    cxpd_unit *unit;
    size_t i;
    if (!input || index >= input->count) return;
    unit = &input->units[index];
    if (unit->edits) return; /* edited source stays */
    cxpd__model_free(unit->model);
    unit->model = NULL;
    free(unit->source);
    unit->source = NULL;
    unit->source_size = 0;
    unit->decompiled = 0;
    unit->outcome = CXPD_OUTCOME_PENDING;
    unit->structured = unit->fallback = unit->failed = 0;
    unit->diagnostic[0] = 0;
    for (i = 0; i < unit->code_count; ++i) {
        unit->codes[i].outcome = -1;
        unit->codes[i].reason[0] = 0;
    }
}

/* --------------------------------------------------------------- symbols */

const char *cxpd_sym_status_name(cxpd_sym_status status)
{
    switch (status) {
        case CXPD_SYM_OK: return "OK";
        case CXPD_SYM_NOT_AVAILABLE: return "NOT_AVAILABLE";
        case CXPD_SYM_NOT_FOUND: return "NOT_FOUND";
        case CXPD_SYM_BAD_FORMAT: return "BAD_FORMAT";
        case CXPD_SYM_UNSUPPORTED: return "UNSUPPORTED";
        case CXPD_SYM_LIMIT: return "LIMIT";
        case CXPD_SYM_NO_MEMORY: return "OUT_OF_MEMORY";
        case CXPD_SYM_ERROR: return "ERROR";
    }
    return "?";
}

static const char *xxsym_status_text(xxsym_status status)
{
    static const char *const names[] = {"OK",           "INVALID_ARGUMENT", "OUT_OF_MEMORY", "NOT_FOUND", "NOT_IMPLEMENTED",
                                        "UNSUPPORTED",  "IO",               "BAD_FORMAT",    "CANCELLED", "LIMIT",
                                        "AMBIGUOUS",    "UNAVAILABLE",      "BUFFER_TOO_SMALL", "OVERLAP", "END"};
    return (size_t)status < sizeof(names) / sizeof(names[0]) ? names[status] : "?";
}

static cxpd_sym_status from_xxsym(xxsym_status status)
{
    switch (status) {
        case XXSYM_OK: return CXPD_SYM_OK;
        case XXSYM_E_NOT_FOUND: return CXPD_SYM_NOT_FOUND;
        case XXSYM_E_BAD_FORMAT: return CXPD_SYM_BAD_FORMAT;
        case XXSYM_E_UNSUPPORTED: return CXPD_SYM_UNSUPPORTED;
        case XXSYM_E_LIMIT: return CXPD_SYM_LIMIT;
        case XXSYM_E_OUT_OF_MEMORY: return CXPD_SYM_NO_MEMORY;
        default: return CXPD_SYM_ERROR;
    }
}

typedef struct symbol_sink {
    cxpd_symbol *items;
    size_t count, capacity;
} symbol_sink;

static xxsym_status collect_symbol(void *user, const xxsym_symbol_info *info)
{
    symbol_sink *sink = (symbol_sink *)user;
    cxpd_symbol *symbol;
    if (sink->count == sink->capacity) {
        size_t capacity = sink->capacity ? sink->capacity * 2 : 32;
        cxpd_symbol *grown = (cxpd_symbol *)realloc(sink->items, capacity * sizeof(*grown));
        if (!grown) return XXSYM_E_OUT_OF_MEMORY;
        sink->items = grown;
        sink->capacity = capacity;
    }
    symbol = &sink->items[sink->count++];
    memset(symbol, 0, sizeof(*symbol));
    symbol->qualname = info->qualified_name ? info->qualified_name : info->name ? info->name : "";
    symbol->name = info->raw_name ? info->raw_name : symbol->qualname;
    symbol->file = "";
    symbol->address = info->rva;
    symbol->size = info->size;
    symbol->first_line = -1;
    symbol->code = SIZE_MAX;
    return XXSYM_OK;
}

static const cxpd_unit *g_sort_unit; /* qsort has no context argument in C11 */

static int compare_symbol_address(const void *a, const void *b)
{
    uint64_t x = g_sort_unit->symbol_list[*(const size_t *)a].address, y = g_sort_unit->symbol_list[*(const size_t *)b].address;
    return x < y ? -1 : x > y;
}

/* Symbol whose range holds address, SIZE_MAX none (ranges do not overlap). */
static size_t symbol_lookup(const cxpd_unit *unit, uint64_t address)
{
    size_t low = 0, high = unit->symbol_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (unit->symbol_list[unit->symbol_order[middle]].address <= address) low = middle + 1;
        else high = middle;
    }
    if (low) {
        const cxpd_symbol *symbol = &unit->symbol_list[unit->symbol_order[low - 1]];
        if (address - symbol->address < symbol->size) return unit->symbol_order[low - 1];
    }
    return SIZE_MAX;
}

typedef struct line_sink {
    const cxpd_unit *unit;
    cxpd_line *items;
    size_t count, capacity;
    int counting; /* count rows per symbol instead of keeping them */
    cxpd_unit *owner;
} line_sink;

static void line_from(const cxpd_unit *unit, const xxsym_line_info *info, cxpd_line *line)
{
    memset(line, 0, sizeof(*line));
    line->start = info->range.start_rva;
    line->end = info->range.end_rva;
    line->line = info->line;
    line->line_end = info->line_end;
    line->column = info->column;
    line->column_end = info->column_end;
    line->statement = info->is_statement;
    line->file = info->file ? info->file : "";
    line->symbol = symbol_lookup(unit, line->start);
}

static xxsym_status collect_line(void *user, const xxsym_line_info *info)
{
    line_sink *sink = (line_sink *)user;
    if (sink->counting) {
        size_t symbol = symbol_lookup(sink->unit, info->range.start_rva);
        if (symbol != SIZE_MAX) {
            cxpd_symbol *s = &sink->owner->symbol_list[symbol];
            if (!s->line_rows && info->file) s->file = info->file;
            ++s->line_rows;
        }
        return XXSYM_OK;
    }
    if (sink->count == sink->capacity) {
        size_t capacity = sink->capacity ? sink->capacity * 2 : 64;
        cxpd_line *grown = (cxpd_line *)realloc(sink->items, capacity * sizeof(*grown));
        if (!grown) return XXSYM_E_OUT_OF_MEMORY;
        sink->items = grown;
        sink->capacity = capacity;
    }
    line_from(sink->unit, info, &sink->items[sink->count++]);
    return XXSYM_OK;
}

static cxpd_sym_status symbols_fail(cxpd_unit *unit, cxpd_sym_status status, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(unit->symbols_error, sizeof(unit->symbols_error), format, args);
    va_end(args);
    unit->symbols_status = status;
    if (unit->symbols) (void)xxsym_module_release(unit->symbols);
    unit->symbols = NULL;
    free(unit->symbol_list);
    free(unit->symbol_order);
    unit->symbol_list = NULL;
    unit->symbol_order = NULL;
    unit->symbol_count = 0;
    return status;
}

cxpd_sym_status cxpd_symbols_load(cxpd_input *input, size_t index, char *error, size_t error_size)
{
    cxpd_unit *unit;
    xxsym_module_options options;
    xxsym_status status;
    symbol_sink symbols;
    line_sink lines;
    char local[256];
    size_t i, k;
    local[0] = 0;
    if (error && error_size) error[0] = 0;
    if (!input || index >= input->count) return CXPD_SYM_ERROR;
    unit = &input->units[index];
    if (!unit->symbols_tried) {
        unit->symbols_tried = 1;
        unit->symbols_status = CXPD_SYM_OK;
        unit->symbols_error[0] = 0;
        if (input->kind == CXPD_INPUT_ARCHIVE)
            symbols_fail(unit, CXPD_SYM_NOT_AVAILABLE, "not available for archive members (the library exposes no member bytes)");
        else if (input->kind == CXPD_INPUT_MARSHAL)
            symbols_fail(unit, CXPD_SYM_NOT_AVAILABLE, "not available for a bare marshal blob (xxsymbols reads .pyc files, this input has no .pyc header)");
        else if (cxpd_unit_load(input, index, NULL, 0) != CXPD_OK && !read_unit_bytes(unit, local, sizeof(local)))
            /* a unit xxbyte cannot walk still goes to xxsymbols, which names its own status */
            symbols_fail(unit, CXPD_SYM_NOT_AVAILABLE, "not available: %s", local[0] ? local : "cannot read the unit");
        else if (xxsym_module_default_options(&options) != XXSYM_OK)
            symbols_fail(unit, CXPD_SYM_ERROR, "xxsymbols: cannot initialize the module options");
        else {
            options.source_mask = XXSYM_SOURCE_BIT(XXSYM_SOURCE_PYC);
            options.copy_memory = false; /* unit->data outlives the module */
            options.max_input_bytes = CXPD_MAX_UNIT_BYTES;
            status = xxsym_module_open_memory(unit->name, unit->data, unit->size, &options, &unit->symbols);
            if (status != XXSYM_OK) {
                unit->symbols = NULL;
                symbols_fail(unit, from_xxsym(status), "xxsymbols: %s%s", xxsym_status_text(status),
                             status == XXSYM_E_NOT_FOUND     ? " (not recognized as a .pyc by the .pyc provider)"
                             : status == XXSYM_E_BAD_FORMAT  ? " (the .pyc marshal data does not parse)"
                             : status == XXSYM_E_UNSUPPORTED ? " (unsupported code-object layout)"
                                                             : "");
            } else {
                memset(&symbols, 0, sizeof(symbols));
                status = xxsym_module_enum_symbols(unit->symbols, NULL, collect_symbol, &symbols);
                unit->symbol_list = symbols.items;
                unit->symbol_count = symbols.count;
                unit->symbol_order = (size_t *)malloc((symbols.count ? symbols.count : 1) * sizeof(size_t));
                if (status != XXSYM_OK && status != XXSYM_E_NOT_FOUND)
                    symbols_fail(unit, from_xxsym(status), "xxsymbols: symbols: %s", xxsym_status_text(status));
                else if (!unit->symbol_order) symbols_fail(unit, CXPD_SYM_NO_MEMORY, "out of memory");
                else {
                    for (i = 0; i < unit->symbol_count; ++i) unit->symbol_order[i] = i;
                    g_sort_unit = unit;
                    qsort(unit->symbol_order, unit->symbol_count, sizeof(size_t), compare_symbol_address);
                    for (i = 0; i < unit->symbol_count; ++i) {
                        cxpd_symbol *symbol = &unit->symbol_list[i];
                        for (k = 0; k < unit->code_count; ++k)
                            if (unit->codes[k].code_offset == symbol->address) {
                                symbol->code = k;
                                symbol->first_line = unit->codes[k].first_line;
                                break;
                            }
                    }
                    memset(&lines, 0, sizeof(lines));
                    lines.unit = unit;
                    lines.owner = unit;
                    lines.counting = 1;
                    status = xxsym_module_enum_lines(unit->symbols, NULL, collect_line, &lines);
                    if (status != XXSYM_OK && status != XXSYM_E_NOT_FOUND)
                        symbols_fail(unit, from_xxsym(status), "xxsymbols: line rows: %s", xxsym_status_text(status));
                }
            }
        }
    }
    if (unit->symbols_status != CXPD_SYM_OK) put_error(error, error_size, "%s", unit->symbols_error);
    return unit->symbols_status;
}

const char *cxpd_symbols_error(const cxpd_input *input, size_t unit)
{
    return input && unit < input->count ? input->units[unit].symbols_error : "";
}

size_t cxpd_symbol_count(const cxpd_input *input, size_t unit)
{
    return input && unit < input->count ? input->units[unit].symbol_count : 0;
}

const cxpd_symbol *cxpd_symbol_at(const cxpd_input *input, size_t unit, size_t symbol)
{
    return input && unit < input->count && symbol < input->units[unit].symbol_count ? &input->units[unit].symbol_list[symbol] : NULL;
}

size_t cxpd_symbol_for_code(const cxpd_input *input, size_t index, size_t code)
{
    const cxpd_unit *unit;
    size_t i;
    if (!input || index >= input->count) return SIZE_MAX;
    unit = &input->units[index];
    for (i = 0; i < unit->symbol_count; ++i)
        if (unit->symbol_list[i].code == code) return i;
    /* a code object listed twice by the walk shares its first symbol */
    if (code < unit->code_count)
        for (i = 0; i < unit->symbol_count; ++i)
            if (unit->symbol_list[i].address == unit->codes[code].code_offset) return i;
    return SIZE_MAX;
}

static cxpd_unit *symbols_unit(cxpd_input *input, size_t index, cxpd_sym_status *status)
{
    *status = cxpd_symbols_load(input, index, NULL, 0);
    return *status == CXPD_SYM_OK ? &input->units[index] : NULL;
}

cxpd_sym_status cxpd_symbol_at_address(cxpd_input *input, size_t index, uint64_t address, size_t *symbol)
{
    cxpd_sym_status status;
    cxpd_unit *unit = symbols_unit(input, index, &status);
    xxsym_func_info func;
    if (symbol) *symbol = SIZE_MAX;
    if (!unit) return status;
    memset(&func, 0, sizeof(func));
    status = from_xxsym(xxsym_module_get_func_at(unit->symbols, address, &func));
    if (status == CXPD_SYM_OK && symbol) *symbol = symbol_lookup(unit, func.symbol.rva);
    return status;
}

cxpd_sym_status cxpd_addr_to_line(cxpd_input *input, size_t index, uint64_t address, cxpd_line *line)
{
    cxpd_sym_status status;
    cxpd_unit *unit = symbols_unit(input, index, &status);
    xxsym_line_info info;
    if (line) memset(line, 0, sizeof(*line));
    if (!unit) return status;
    memset(&info, 0, sizeof(info));
    status = from_xxsym(xxsym_module_addr_to_line(unit->symbols, address, &info));
    if (status == CXPD_SYM_OK && line) line_from(unit, &info, line);
    return status;
}

cxpd_sym_status cxpd_symbol_lines(cxpd_input *input, size_t index, size_t symbol, cxpd_line **lines, size_t *count)
{
    cxpd_sym_status status;
    cxpd_unit *unit = symbols_unit(input, index, &status);
    xxsym_query_filter filter;
    line_sink sink;
    *lines = NULL;
    *count = 0;
    if (!unit) return status;
    if (symbol != SIZE_MAX && symbol >= unit->symbol_count) return CXPD_SYM_NOT_FOUND;
    memset(&filter, 0, sizeof(filter));
    filter.struct_size = sizeof(filter);
    if (symbol != SIZE_MAX) {
        filter.has_range = true;
        filter.range.start_rva = unit->symbol_list[symbol].address;
        filter.range.end_rva = unit->symbol_list[symbol].address + unit->symbol_list[symbol].size;
    }
    memset(&sink, 0, sizeof(sink));
    sink.unit = unit;
    status = from_xxsym(xxsym_module_enum_lines(unit->symbols, &filter, collect_line, &sink));
    if (status == CXPD_SYM_NOT_FOUND) status = CXPD_SYM_OK; /* no rows */
    if (status != CXPD_SYM_OK) {
        free(sink.items);
        return status;
    }
    *lines = sink.items;
    *count = sink.count;
    return CXPD_SYM_OK;
}

cxpd_sym_status cxpd_line_to_addrs(cxpd_input *input, size_t index, uint32_t line, cxpd_line **lines, size_t *count)
{
    cxpd_sym_status status;
    cxpd_unit *unit = symbols_unit(input, index, &status);
    line_sink sink;
    const char *file = NULL;
    size_t i;
    *lines = NULL;
    *count = 0;
    if (!unit) return status;
    for (i = 0; i < unit->symbol_count && !file; ++i)
        if (unit->symbol_list[i].file[0]) file = unit->symbol_list[i].file;
    if (!file || !line) return CXPD_SYM_NOT_FOUND;
    memset(&sink, 0, sizeof(sink));
    sink.unit = unit;
    status = from_xxsym(xxsym_module_line_to_addrs(unit->symbols, file, line, 0, collect_line, &sink));
    if (status != CXPD_SYM_OK) {
        free(sink.items);
        return status;
    }
    *lines = sink.items;
    *count = sink.count;
    return CXPD_SYM_OK;
}

/* ----------------------------------------------------------- disassembly */

static int compare_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

typedef struct label_set {
    uint32_t *items;
    size_t count, capacity;
} label_set;

static int label_add(label_set *set, uint32_t value)
{
    if (set->count == set->capacity) {
        size_t capacity = set->capacity ? set->capacity * 2 : 32;
        uint32_t *grown = (uint32_t *)realloc(set->items, capacity * sizeof(*grown));
        if (!grown) return 0;
        set->items = grown;
        set->capacity = capacity;
    }
    set->items[set->count++] = value;
    return 1;
}

static void label_finish(label_set *set)
{
    size_t i, used = 0;
    if (!set->count) return;
    qsort(set->items, set->count, sizeof(uint32_t), compare_u32);
    for (i = 0; i < set->count; ++i)
        if (!used || set->items[used - 1] != set->items[i]) set->items[used++] = set->items[i];
    set->count = used;
}

/* 1-based label number of offset, 0 when it is not a label. */
static size_t label_of(const label_set *set, uint32_t offset)
{
    size_t low = 0, high = set->count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (set->items[middle] < offset) low = middle + 1;
        else high = middle;
    }
    return low < set->count && set->items[low] == offset ? low + 1 : 0;
}

static xxbyte_python_exception_entry *exception_table(xxbyte_python_file *file, size_t index, size_t *count)
{
    xxbyte_python_exception_entry *entries = NULL;
    size_t total = 0;
    *count = 0;
    if (xxbyte_python_exception_entries(file, index, NULL, 0, &total) != XXBYTE_STATUS_OK || !total) return NULL;
    entries = (xxbyte_python_exception_entry *)calloc(total, sizeof(*entries));
    if (!entries) return NULL;
    if (xxbyte_python_exception_entries(file, index, entries, total, count) != XXBYTE_STATUS_OK) {
        free(entries);
        *count = 0;
        return NULL;
    }
    if (*count > total) *count = total;
    return entries;
}

static xxbyte_python_position *positions_of(xxbyte_python_file *file, size_t index, size_t *count)
{
    xxbyte_python_position *entries;
    size_t total = 0;
    *count = 0;
    if (xxbyte_python_positions(file, index, NULL, 0, &total) != XXBYTE_STATUS_OK || !total) return NULL;
    entries = (xxbyte_python_position *)calloc(total, sizeof(*entries));
    if (!entries) return NULL;
    if (xxbyte_python_positions(file, index, entries, total, count) != XXBYTE_STATUS_OK) {
        free(entries);
        *count = 0;
        return NULL;
    }
    if (*count > total) *count = total;
    return entries;
}

/* Per output line of a listing: the file offset of its instruction. */
typedef struct dis_map {
    uint64_t *items;
    size_t count, capacity;
    size_t scanned; /* bytes of the text already counted */
    int failed;
} dis_map;

static void map_push(dis_map *map, uint64_t address)
{
    if (map->failed) return;
    if (map->count == map->capacity) {
        size_t capacity = map->capacity ? map->capacity * 2 : 256;
        uint64_t *grown = (uint64_t *)realloc(map->items, capacity * sizeof(*grown));
        if (!grown) {
            map->failed = 1;
            return;
        }
        map->items = grown;
        map->capacity = capacity;
    }
    map->items[map->count++] = address;
}

/* Counts the lines appended since the last call; the last one gets address
 * (UINT64_MAX: every line is a heading, label or table line). */
static void map_sync(dis_map *map, const cxpd_text *out, uint64_t address)
{
    size_t last = SIZE_MAX, i;
    if (!map || !out->data) return;
    for (i = map->scanned; i < out->size; ++i)
        if (out->data[i] == '\n') last = i;
    for (i = map->scanned; i < out->size; ++i)
        if (out->data[i] == '\n') map_push(map, i == last ? address : UINT64_MAX);
    map->scanned = out->size;
}

/* Line rows of a code object as [start, end) offsets inside its bytecode:
 * xxsymbols' rows when the code object owns its symbol, else (bare marshal,
 * or a second code object sharing the bytecode through a marshal reference,
 * whose own line table xxsymbols does not keep) xxbyte's position table.
 * Entries without a line have line -1. */
typedef struct code_rows {
    uint32_t start, end;
    int32_t line;
} code_rows;

static code_rows *rows_of(cxpd_input *input, size_t unit_index, size_t index, size_t *count)
{
    cxpd_unit *unit = &input->units[unit_index];
    code_rows *rows = NULL;
    size_t i, symbol;
    *count = 0;
    if (cxpd_symbols_load(input, unit_index, NULL, 0) == CXPD_SYM_OK && (symbol = cxpd_symbol_for_code(input, unit_index, index)) != SIZE_MAX &&
        unit->symbol_list[symbol].code == index) {
        cxpd_line *lines = NULL;
        size_t total = 0;
        uint64_t base = unit->symbol_list[symbol].address;
        if (cxpd_symbol_lines(input, unit_index, symbol, &lines, &total) == CXPD_SYM_OK && total) {
            rows = (code_rows *)calloc(total, sizeof(*rows));
            for (i = 0; rows && i < total; ++i) {
                rows[i].start = (uint32_t)(lines[i].start - base);
                rows[i].end = (uint32_t)(lines[i].end - base);
                rows[i].line = (int32_t)lines[i].line;
            }
            if (rows) *count = total;
        }
        free(lines);
        return rows;
    }
    {
        xxbyte_python_position *positions = positions_of(unit->file, index, count);
        if (!positions) return NULL;
        rows = (code_rows *)calloc(*count ? *count : 1, sizeof(*rows));
        for (i = 0; rows && i < *count; ++i) {
            rows[i].start = positions[i].start;
            rows[i].end = positions[i].end;
            rows[i].line = positions[i].line;
        }
        if (!rows) *count = 0;
        free(positions);
        return rows;
    }
}

static void disassemble_code(cxpd_input *input, size_t unit_index, size_t index, cxpd_text *out, dis_map *map)
{
    cxpd_unit *unit = &input->units[unit_index];
    xxbyte_python_code_view view;
    code_rows *positions;
    xxbyte_python_exception_entry *exceptions;
    size_t position_count = 0, exception_count = 0, next_position = 0, i;
    label_set labels;
    uint32_t mode = unit->release, offset;
    size_t step = xxbyte_unit_size(XXBYTE_FAMILY_PYTHON, mode);
    int labelled = mode >= XXBYTE_PYTHON_MODE(3, 13);
    int32_t last_line = -2;
    char repr[1024], text[2048];
    memset(&labels, 0, sizeof(labels));
    if (!step) step = 1;
    xxbyte_python_code_repr(unit->file, index, repr, sizeof(repr));
    cxpd_text_printf(out, "Disassembly of %s:\n", repr);
    if (xxbyte_python_get_code_view(unit->file, index, &view) != XXBYTE_STATUS_OK || !view.code) {
        cxpd_text_puts(out, "  (no bytecode)\n\n");
        return;
    }
    if (xxbyte_python_select(unit->file, index) != XXBYTE_STATUS_OK) {
        cxpd_text_puts(out, "  (cannot select the code object)\n\n");
        return;
    }
    positions = rows_of(input, unit_index, index, &position_count);
    exceptions = exception_table(unit->file, index, &exception_count);
    /* jump targets and exception-table bounds, numbered in offset order as
     * dis does (labels from 3.13, ">>" markers before) */
    for (offset = 0; offset < view.metadata.code_size;) {
        xxbyte_instruction instruction;
        uint32_t k;
        if (xxbyte_decode(XXBYTE_FAMILY_PYTHON, mode, view.code + offset, view.metadata.code_size - offset, offset, &instruction) != XXBYTE_STATUS_OK ||
            !instruction.size) {
            offset += (uint32_t)step;
            continue;
        }
        for (k = 0; k < instruction.operand_count; ++k)
            if (instruction.operands[k].type == XXBYTE_OPERAND_BRANCH && instruction.operands[k].value >= 0)
                label_add(&labels, (uint32_t)instruction.operands[k].value);
        offset += instruction.size;
    }
    for (i = 0; i < exception_count; ++i) {
        label_add(&labels, exceptions[i].start);
        label_add(&labels, exceptions[i].end);
        label_add(&labels, exceptions[i].target);
    }
    label_finish(&labels);
    for (offset = 0; offset < view.metadata.code_size;) {
        xxbyte_instruction instruction;
        char line_text[16];
        int32_t line = -1;
        size_t label = label_of(&labels, offset);
        while (next_position < position_count && positions[next_position].end <= offset) ++next_position;
        if (next_position < position_count && positions[next_position].start <= offset) line = positions[next_position].line;
        if (xxbyte_decode(XXBYTE_FAMILY_PYTHON, mode, view.code + offset, view.metadata.code_size - offset, offset, &instruction) != XXBYTE_STATUS_OK ||
            !instruction.size) {
            cxpd_text_printf(out, "%6s %s %6u  <invalid byte 0x%02X>\n", "", "  ", (unsigned)offset, view.code[offset]);
            map_sync(map, out, (uint64_t)view.metadata.code_offset + offset);
            offset += (uint32_t)step;
            continue;
        }
        if (labelled && label) cxpd_text_printf(out, "L%zu:\n", label);
        line_text[0] = 0;
        if (line != last_line) {
            if (line >= 0) snprintf(line_text, sizeof(line_text), "%d", line);
            else if (last_line != -2 && line < 0) snprintf(line_text, sizeof(line_text), "--");
            last_line = line;
        }
        xxbyte_format_ex(&instruction, XXBYTE_FORMAT_DEFAULT, xxbyte_python_resolver, unit->file, text, sizeof(text));
        cxpd_text_printf(out, "%6s %s %6u  %s\n", line_text, !labelled && label ? ">>" : "  ", (unsigned)offset, text);
        map_sync(map, out, (uint64_t)view.metadata.code_offset + offset);
        offset += instruction.size;
    }
    if (exception_count) {
        cxpd_text_puts(out, "ExceptionTable:\n");
        for (i = 0; i < exception_count; ++i) {
            const xxbyte_python_exception_entry *e = &exceptions[i];
            if (labelled)
                cxpd_text_printf(out, "  L%zu to L%zu -> L%zu [%u]%s\n", label_of(&labels, e->start), label_of(&labels, e->end), label_of(&labels, e->target),
                                 (unsigned)e->depth, e->lasti ? " lasti" : "");
            else
                cxpd_text_printf(out, "  %u to %u -> %u [%u]%s\n", (unsigned)e->start, (unsigned)e->end, (unsigned)e->target, (unsigned)e->depth,
                                 e->lasti ? " lasti" : "");
        }
    }
    cxpd_text_puts(out, "\n");
    free(labels.items);
    free(positions);
    free(exceptions);
}

static cxpd_status disassemble(cxpd_input *input, size_t index, size_t code, cxpd_text *out, dis_map *map)
{
    cxpd_unit *unit;
    char error[256];
    size_t i;
    if (!input || index >= input->count || !out) return CXPD_INVALID;
    if (map) map->scanned = out->size;
    if (cxpd_unit_load(input, index, error, sizeof(error)) != CXPD_OK && !input->units[index].loaded) {
        cxpd_text_printf(out, "# %s\n", input->units[index].error);
        map_sync(map, out, UINT64_MAX);
        return CXPD_INPUT_ERROR;
    }
    unit = &input->units[index];
    if (code != SIZE_MAX && code >= unit->code_count) return CXPD_INVALID;
    if (!unit->file) {
        /* archive member: the library's own listing */
        if (code == SIZE_MAX) cxpd_text_append(out, unit->dis, unit->dis_size);
        else if (unit->dis_begin[code] != SIZE_MAX && unit->dis_end[code] != SIZE_MAX && unit->dis_end[code] >= unit->dis_begin[code])
            cxpd_text_append(out, unit->dis + unit->dis_begin[code], unit->dis_end[code] - unit->dis_begin[code]);
        else cxpd_text_printf(out, "# %s: no listing section found\n", unit->codes[code].qualname);
        map_sync(map, out, UINT64_MAX);
        return out->failed ? CXPD_NO_MEMORY : CXPD_OK;
    }
    if (code != SIZE_MAX) disassemble_code(input, index, code, out, map);
    else
        for (i = 0; i < unit->code_count; ++i) disassemble_code(input, index, i, out, map);
    map_sync(map, out, UINT64_MAX);
    return out->failed ? CXPD_NO_MEMORY : CXPD_OK;
}

cxpd_status cxpd_disassemble(cxpd_input *input, size_t index, size_t code, cxpd_text *out)
{
    return disassemble(input, index, code, out, NULL);
}

cxpd_status cxpd_disassemble_map(cxpd_input *input, size_t index, size_t code, cxpd_text *out, uint64_t **addresses, size_t *lines)
{
    dis_map map;
    cxpd_status status;
    if (!addresses || !lines) return CXPD_INVALID;
    *addresses = NULL;
    *lines = 0;
    memset(&map, 0, sizeof(map));
    status = disassemble(input, index, code, out, &map);
    if (map.failed) {
        free(map.items);
        return status == CXPD_OK ? CXPD_NO_MEMORY : status;
    }
    *addresses = map.items;
    *lines = map.count;
    return status;
}

/* -------------------------------------------------------------- describe */

static void describe_flags(uint32_t flags, cxpd_text *out)
{
    static const struct {
        uint32_t bit;
        const char *name;
    } names[] = {{0x0001u, "OPTIMIZED"},  {0x0002u, "NEWLOCALS"},        {0x0004u, "VARARGS"},         {0x0008u, "VARKEYWORDS"},
                 {0x0010u, "NESTED"},     {0x0020u, "GENERATOR"},        {0x0040u, "NOFREE"},          {0x0080u, "COROUTINE"},
                 {0x0100u, "ITERABLE_COROUTINE"}, {0x0200u, "ASYNC_GENERATOR"}, {0x04000000u, "HAS_DOCSTRING"}, {0x08000000u, "METHOD"}};
    size_t i;
    int first = 1;
    cxpd_text_printf(out, "0x%08X", (unsigned)flags);
    for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (flags & names[i].bit) {
            cxpd_text_printf(out, "%s%s", first ? " (" : ", ", names[i].name);
            first = 0;
        }
    if (!first) cxpd_text_puts(out, ")");
}

static void describe_unit(cxpd_input *input, cxpd_unit *unit, cxpd_text *out)
{
    char release[16];
    cxpd_text_printf(out, "Input\t%s (%s)\n", input->path, cxpd_kind_name(input->kind));
    cxpd_text_printf(out, "Unit\t%s\n", unit->name);
    if (unit->path) cxpd_text_printf(out, "Path\t%s\n", unit->path);
    if (unit->file_size || unit->data) cxpd_text_printf(out, "Size\t%" PRIu64 " bytes\n", unit->file_size ? unit->file_size : (uint64_t)unit->size);
    if (unit->magic) cxpd_text_printf(out, "Magic\t%u (0x%04X)\n", (unsigned)unit->magic, (unsigned)unit->magic);
    else cxpd_text_puts(out, "Magic\tnot reported for this member\n");
    cxpd_text_printf(out, "Python\t%s\n", cxpd_release_text(unit->release, release, sizeof(release)));
    if (unit->header.valid) {
        cxpd_text_printf(out, "Header size\t%u\n", (unsigned)unit->header.header_size);
        cxpd_text_printf(out, "Header flags\t0x%X%s%s\n", (unsigned)unit->header.flags, unit->header.hash_based ? " (hash-based" : "",
                         unit->header.hash_based ? (unit->header.check_source ? ", check source)" : ", unchecked)") : "");
        if (unit->header.hash_based) cxpd_text_printf(out, "Source hash\t0x%016" PRIX64 "\n", unit->header.source_hash);
        else {
            time_t seconds = (time_t)unit->header.mtime;
            struct tm *when = gmtime(&seconds);
            char date[64] = "";
            if (when) strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S UTC", when);
            cxpd_text_printf(out, "Source mtime\t%u%s%s\n", (unsigned)unit->header.mtime, date[0] ? " = " : "", date);
        }
        if (!unit->header.hash_based && unit->header.header_size >= 12) cxpd_text_printf(out, "Source size\t%u\n", (unsigned)unit->header.source_size);
    } else if (input->kind == CXPD_INPUT_MARSHAL) cxpd_text_puts(out, "Header\tnone (bare marshal)\n");
    else if (input->kind == CXPD_INPUT_ARCHIVE)
        cxpd_text_puts(out, "Header\tnot available for archive members (the library exposes no member bytes)\n");
    cxpd_text_printf(out, "Code objects\t%zu\n", unit->code_count);
    if (unit->file && unit->code_count) {
        char filename[CXPD_NAME_MAX];
        xxbyte_python_code_text(unit->file, 0, 2, filename, sizeof(filename));
        cxpd_text_printf(out, "Module filename\t%s\n", filename);
    }
    if (unit->load_failed) cxpd_text_printf(out, "Load error\t%s\n", unit->error);
    if (unit->decompiled) {
        cxpd_text_printf(out, "Decompile\t%s; %zu structured, %zu fallback, %zu failed code objects\n", cxpd_outcome_name(unit->outcome), unit->structured,
                         unit->fallback, unit->failed);
        if (unit->diagnostic[0]) cxpd_text_printf(out, "Diagnostic\t%s\n", unit->diagnostic);
    } else cxpd_text_puts(out, "Decompile\tnot yet decompiled\n");
    if (unit->symbols_status == CXPD_SYM_OK) cxpd_text_printf(out, "Symbols\t%zu (xxsymbols .pyc provider)\n", unit->symbol_count);
    else cxpd_text_printf(out, "Symbols\t%s: %s\n", cxpd_sym_status_name(unit->symbols_status), unit->symbols_error);
}

/* The xxsymbols record of a code object. */
static void describe_symbol(cxpd_input *input, size_t unit_index, size_t index, cxpd_text *out)
{
    cxpd_unit *unit = &input->units[unit_index];
    size_t symbol;
    const cxpd_symbol *s;
    if (unit->symbols_status != CXPD_SYM_OK) {
        cxpd_text_printf(out, "Symbol\t%s: %s\n", cxpd_sym_status_name(unit->symbols_status), unit->symbols_error);
        return;
    }
    symbol = cxpd_symbol_for_code(input, unit_index, index);
    if (symbol == SIZE_MAX) {
        cxpd_text_puts(out, "Symbol\tNOT_FOUND: xxsymbols has no symbol at this bytecode offset\n");
        return;
    }
    s = &unit->symbol_list[symbol];
    cxpd_text_printf(out, "Symbol\t%s (xxsymbols #%zu)\n", s->qualname, symbol);
    cxpd_text_printf(out, "Symbol range\t0x%" PRIX64 "-0x%" PRIX64 "\n", s->address, s->address + s->size);
    cxpd_text_printf(out, "Symbol size\t%" PRIu64 "\n", s->size);
    cxpd_text_printf(out, "Symbol file\t%s\n", s->file);
    cxpd_text_printf(out, "Symbol line rows\t%zu\n", s->line_rows);
    if (s->code != index)
        cxpd_text_printf(out, "Symbol note\tshares its bytecode with code #%zu (a marshal reference); xxsymbols keeps one symbol per address, so this object's own line table is not in xxsymbols\n",
                         s->code);
}

static const char *kind_text(uint8_t kind, char *buffer, size_t size)
{
    buffer[0] = 0;
    snprintf(buffer, size, "0x%02X", kind);
    if (kind & 0x80u) strncat(buffer, " free", size - strlen(buffer) - 1);
    if (kind & 0x40u) strncat(buffer, " cell", size - strlen(buffer) - 1);
    if (kind & 0x20u) strncat(buffer, " local", size - strlen(buffer) - 1);
    if (kind & 0x10u) strncat(buffer, " hidden", size - strlen(buffer) - 1);
    if (kind & 0x0Eu) strncat(buffer, " argument", size - strlen(buffer) - 1);
    return buffer;
}

static void describe_code(cxpd_input *input, size_t unit_index, size_t index, cxpd_text *out)
{
    cxpd_unit *unit = &input->units[unit_index];
    const cxpd_code *code = &unit->codes[index];
    xxbyte_python_code_object object;
    char text[4096], filename[CXPD_NAME_MAX];
    size_t i, count;
    cxpd_text_printf(out, "Qualified name\t%s\n", code->qualname);
    cxpd_text_printf(out, "Name\t%s\n", code->name);
    cxpd_text_printf(out, "Index\t%zu\n", code->index);
    if (code->parent != CXPD_NO_PARENT) cxpd_text_printf(out, "Parent\t#%zu %s\n", code->parent, unit->codes[code->parent].qualname);
    cxpd_text_printf(out, "Depth\t%zu\n", code->depth);
    if (code->first_line >= 0) cxpd_text_printf(out, "First line\t%d\n", (int)code->first_line);
    if (code->code_size != CXPD_UNKNOWN) cxpd_text_printf(out, "Bytecode size\t%u\n", (unsigned)code->code_size);
    if (code->outcome >= 0)
        cxpd_text_printf(out, "Decompile\t%s%s%s\n",
                         code->outcome == XXDECOMPILER_CODE_STRUCTURED ? "structured" : code->outcome == XXDECOMPILER_CODE_FALLBACK ? "fallback" : "failed",
                         code->reason[0] ? ": " : "", code->reason);
    describe_symbol(input, unit_index, index, out);
    if (!unit->file) {
        cxpd_text_puts(out, "Fields\tbyte-level fields are not available for archive members (no member byte access in the library)\n");
        return;
    }
    memset(&object, 0, sizeof(object));
    xxbyte_python_get_code(unit->file, index, &object);
    xxbyte_python_code_text(unit->file, index, 2, filename, sizeof(filename));
    cxpd_text_printf(out, "Filename\t%s\n", filename);
    cxpd_text_printf(out, "Object offset\t0x%X\n", (unsigned)object.offset);
    cxpd_text_printf(out, "Bytecode offset\t0x%X\n", (unsigned)object.code_offset);
    cxpd_text_printf(out, "argcount\t%d\n", (int)object.argcount);
    if (unit->release >= XXBYTE_PYTHON_MODE(3, 8)) cxpd_text_printf(out, "posonlyargcount\t%d\n", (int)object.posonlyargcount);
    if (unit->release >= XXBYTE_PYTHON_MODE(3, 0)) cxpd_text_printf(out, "kwonlyargcount\t%d\n", (int)object.kwonlyargcount);
    if (unit->release < XXBYTE_PYTHON_MODE(3, 11)) cxpd_text_printf(out, "nlocals\t%d\n", (int)object.nlocals);
    cxpd_text_printf(out, "stacksize\t%d\n", (int)object.stacksize);
    cxpd_text_puts(out, "flags\t");
    describe_flags(object.flags, out);
    cxpd_text_puts(out, "\n");
    cxpd_text_printf(out, "Constants\t%u\n", (unsigned)object.const_count);
    for (i = 0; i < object.const_count; ++i) {
        xxbyte_python_const_repr(unit->file, index, (int64_t)i, text, sizeof(text));
        cxpd_text_printf(out, "  co_consts[%zu]\t%s\n", i, text);
    }
    cxpd_text_printf(out, "Names\t%u\n", (unsigned)object.name_count);
    for (i = 0; i < object.name_count; ++i) {
        xxbyte_python_name_text(unit->file, index, XXBYTE_INDEX_NAME, (int64_t)i, text, sizeof(text));
        cxpd_text_printf(out, "  co_names[%zu]\t%s\n", i, text);
    }
    if (unit->release >= XXBYTE_PYTHON_MODE(3, 11)) {
        xxbyte_python_object kinds_object = 0;
        const uint8_t *kinds = NULL;
        size_t kind_count = 0;
        if (xxbyte_python_code_member(unit->file, index, XXBYTE_PYTHON_CODE_LOCALSPLUS_KINDS, &kinds_object) == XXBYTE_STATUS_OK && kinds_object) {
            xxbyte_python_object_desc desc;
            if (xxbyte_python_object_info(unit->file, kinds_object, &desc) == XXBYTE_STATUS_OK && desc.count &&
                xxbyte_python_string_bytes(unit->file, kinds_object, 0, desc.count, &kinds) == XXBYTE_STATUS_OK)
                kind_count = desc.count;
        }
        cxpd_text_printf(out, "Locals plus\t%u\n", (unsigned)object.fast_count);
        for (i = 0; i < object.fast_count; ++i) {
            char kind[64] = "";
            xxbyte_python_name_text(unit->file, index, XXBYTE_INDEX_LOCAL, (int64_t)i, text, sizeof(text));
            if (kinds && i < kind_count) kind_text(kinds[i], kind, sizeof(kind));
            cxpd_text_printf(out, "  co_localsplusnames[%zu]\t%s%s%s\n", i, text, kind[0] ? "  " : "", kind);
        }
    } else {
        cxpd_text_printf(out, "Varnames\t%u\n", (unsigned)object.local_count);
        for (i = 0; i < object.local_count; ++i) {
            xxbyte_python_name_text(unit->file, index, XXBYTE_INDEX_LOCAL, (int64_t)i, text, sizeof(text));
            cxpd_text_printf(out, "  co_varnames[%zu]\t%s\n", i, text);
        }
        cxpd_text_printf(out, "Cellvars\t%u\n", (unsigned)object.cell_count);
        cxpd_text_printf(out, "Freevars\t%u\n", (unsigned)object.free_count);
        for (i = 0; i < (size_t)object.cell_count + object.free_count; ++i) {
            xxbyte_python_name_text(unit->file, index, XXBYTE_INDEX_FREE, (int64_t)i, text, sizeof(text));
            cxpd_text_printf(out, "  %s[%zu]\t%s\n", i < object.cell_count ? "co_cellvars" : "co_freevars", i < object.cell_count ? i : i - object.cell_count, text);
        }
    }
    {
        xxbyte_python_position *positions = positions_of(unit->file, index, &count);
        cxpd_text_printf(out, "Line table\t%zu rows (%u encoded bytes)\n", count, (unsigned)object.line_table_size);
        for (i = 0; i < count; ++i) {
            const xxbyte_python_position *p = &positions[i];
            if (p->line < 0) cxpd_text_printf(out, "  line[%zu]\t%u-%u  no line\n", i, (unsigned)p->start, (unsigned)p->end);
            else if (p->column >= 0)
                cxpd_text_printf(out, "  line[%zu]\t%u-%u  line %d..%d, columns %d..%d\n", i, (unsigned)p->start, (unsigned)p->end, (int)p->line, (int)p->end_line,
                                 (int)p->column, (int)p->end_column);
            else cxpd_text_printf(out, "  line[%zu]\t%u-%u  line %d\n", i, (unsigned)p->start, (unsigned)p->end, (int)p->line);
        }
        free(positions);
    }
    if (unit->release >= XXBYTE_PYTHON_MODE(3, 11)) {
        xxbyte_python_exception_entry *entries = exception_table(unit->file, index, &count);
        cxpd_text_printf(out, "Exception table\t%zu entries (%u encoded bytes)\n", count, (unsigned)object.exception_table_size);
        for (i = 0; i < count; ++i)
            cxpd_text_printf(out, "  exception[%zu]\t%u to %u -> %u [%u]%s\n", i, (unsigned)entries[i].start, (unsigned)entries[i].end, (unsigned)entries[i].target,
                             (unsigned)entries[i].depth, entries[i].lasti ? " lasti" : "");
        free(entries);
    }
}

cxpd_status cxpd_describe(cxpd_input *input, size_t index, size_t code, cxpd_text *out)
{
    cxpd_unit *unit;
    char error[256];
    if (!input || index >= input->count || !out) return CXPD_INVALID;
    (void)cxpd_unit_load(input, index, error, sizeof(error));
    unit = &input->units[index];
    (void)cxpd_symbols_load(input, index, NULL, 0);
    if (code == SIZE_MAX) describe_unit(input, unit, out);
    else if (code < unit->code_count) describe_code(input, index, code, out);
    else return CXPD_INVALID;
    return out->failed ? CXPD_NO_MEMORY : CXPD_OK;
}

/* ---------------------------------------------------------- source lines */

static size_t indentation(const char *line, size_t length)
{
    size_t i = 0;
    while (i < length && (line[i] == ' ' || line[i] == '\t')) ++i;
    return i;
}

static int defines(const char *line, size_t length, const char *name)
{
    size_t i = indentation(line, length), n = strlen(name);
    const char *rest = line + i;
    size_t left = length - i;
    static const char *const keywords[] = {"def ", "async def ", "class "};
    size_t k;
    for (k = 0; k < 3; ++k) {
        size_t kw = strlen(keywords[k]);
        if (left > kw + n && !memcmp(rest, keywords[k], kw) && !memcmp(rest + kw, name, n)) {
            char after = rest[kw + n];
            if (after == '(' || after == ':' || after == '[' || after == ' ') return 1;
        }
    }
    return 0;
}

long cxpd_source_line(const cxpd_input *input, size_t index, size_t code)
{
    const cxpd_unit *unit;
    size_t chain[64], depth = 0, c, k;
    const char *source;
    long found = 0, line_number = 0;
    size_t position = 0, current_indent = 0;
    int top = 1;
    if (!input || index >= input->count) return -1;
    unit = &input->units[index];
    source = unit->source;
    if (!source || code >= unit->code_count) return -1;
    if (code == 0) return 0;
    if (unit->model) {
        long known = cxpd__model_code_line(unit->model, code);
        if (known != -2) return known;
    }
    for (c = code; c != CXPD_NO_PARENT && c != 0 && c < unit->code_count && depth < 64; c = unit->codes[c].parent) chain[depth++] = c;
    /* walk from the outermost definition inwards */
    for (k = depth; k-- > 0;) {
        const char *name = unit->codes[chain[k]].name;
        int matched = 0;
        if (!name[0] || name[0] == '<') break; /* lambdas, comprehensions: keep the enclosing line */
        while (position < unit->source_size) {
            const char *line = source + position, *end = (const char *)memchr(line, '\n', unit->source_size - position);
            size_t length = end ? (size_t)(end - line) : unit->source_size - position;
            size_t indent = indentation(line, length);
            int blank = indent == length || line[indent] == '#';
            long this_line = line_number;
            position += length + (end ? 1 : 0);
            ++line_number;
            if (blank) continue;
            if (!top && this_line > found && indent <= current_indent) break; /* left the enclosing block */
            if ((top || indent > current_indent) && defines(line, length, name)) {
                found = this_line;
                current_indent = indent;
                matched = 1;
                break;
            }
        }
        if (!matched) return k + 1 == depth ? -1 : found;
        top = 0;
    }
    return found;
}

/* Zero-based start and length of a zero-based source line, 0 past the end. */
static int source_line_at(const cxpd_unit *unit, long number, size_t *start, size_t *length)
{
    size_t position = 0;
    long line = 0;
    while (position < unit->source_size) {
        const char *text = unit->source + position, *end = (const char *)memchr(text, '\n', unit->source_size - position);
        size_t n = end ? (size_t)(end - text) : unit->source_size - position;
        if (line == number) {
            *start = position;
            *length = n;
            return 1;
        }
        position += n + (end ? 1 : 0);
        ++line;
    }
    return 0;
}

static int is_descendant(const cxpd_unit *unit, size_t code, size_t ancestor)
{
    size_t steps = 0;
    while (code != CXPD_NO_PARENT && code < unit->code_count && steps++ < 256) {
        if (code == ancestor) return 1;
        code = unit->codes[code].parent;
    }
    return 0;
}

long cxpd_source_line_of_original(const cxpd_input *input, size_t index, size_t code, uint32_t line)
{
    const cxpd_unit *unit;
    size_t k, best = SIZE_MAX, start, length, indent;
    long anchor = -1, block_first, block_last, predicted, number;
    int32_t best_first = -1;
    if (!input || index >= input->count) return -1;
    unit = &input->units[index];
    if (!unit->source || code >= unit->code_count || !line) return -1;
    /* the nearest preceding definition of the object or of one nested in it */
    for (k = 0; k < unit->code_count; ++k) {
        long found;
        const cxpd_code *candidate = &unit->codes[k];
        if (candidate->first_line < 0 || (uint32_t)candidate->first_line > line || candidate->first_line < best_first) continue;
        if (!is_descendant(unit, k, code)) continue;
        if (k && (!candidate->name[0] || candidate->name[0] == '<')) continue; /* lambdas, comprehensions: no own line */
        found = k ? cxpd_source_line(input, index, k) : 0;
        if (found < 0) continue;
        best = k;
        best_first = candidate->first_line;
        anchor = found;
    }
    if (best == SIZE_MAX) return -1;
    /* co_firstlineno is the first decorator's line */
    while (best && anchor > 0 && source_line_at(unit, anchor - 1, &start, &length)) {
        const char *text = unit->source + start;
        size_t own;
        size_t def_start, def_length;
        if (!source_line_at(unit, anchor, &def_start, &def_length)) break;
        own = indentation(unit->source + def_start, def_length);
        indent = indentation(text, length);
        if (indent != own || indent >= length || text[indent] != '@') break;
        --anchor;
    }
    predicted = anchor + (long)(line - (uint32_t)best_first);
    /* stay inside the selected object's own definition block */
    block_first = code ? cxpd_source_line(input, index, code) : 0;
    if (block_first < 0) return anchor;
    block_last = block_first;
    if (code && source_line_at(unit, block_first, &start, &length)) {
        size_t depth = indentation(unit->source + start, length);
        for (number = block_first + 1; source_line_at(unit, number, &start, &length); ++number) {
            indent = indentation(unit->source + start, length);
            if (indent == length) continue;
            if (indent <= depth) break;
            block_last = number;
        }
    } else
        for (number = 0; source_line_at(unit, number, &start, &length); ++number) block_last = number;
    if (predicted < block_first) predicted = block_first;
    if (predicted > block_last) predicted = block_last;
    return predicted;
}

/* ---------------------------------------------------------------- output */

static int reserved_name(const char *s, size_t n)
{
    char key[16];
    size_t k = 0;
    while (k < n && s[k] != '.' && k < sizeof(key) - 1) {
        key[k] = (char)toupper((unsigned char)s[k]);
        ++k;
    }
    key[k] = 0;
    return !strcmp(key, "CON") || !strcmp(key, "PRN") || !strcmp(key, "AUX") || !strcmp(key, "NUL") || !strcmp(key, "CONIN$") || !strcmp(key, "CONOUT$") ||
           !strcmp(key, "CLOCK$") || (k == 4 && (!memcmp(key, "COM", 3) || !memcmp(key, "LPT", 3)) && key[3] >= '1' && key[3] <= '9');
}

/* Safe relative output name: tree components kept, traversal refused,
 * unusual bytes percent-encoded; .pyc/.pyc.marshal become .py. */
static int output_name(const char *input, char *out, size_t capacity)
{
    size_t used = 0;
    const char *p = input;
    if (!*p || *p == '/' || *p == '\\') return 0;
    while (*p) {
        const char *end = p;
        size_t n, i;
        int device;
        while (*end && *end != '/' && *end != '\\') ++end;
        n = (size_t)(end - p);
        if (!n || (n == 1 && *p == '.') || (n == 2 && p[0] == '.' && p[1] == '.') || p[n - 1] == '.' || p[n - 1] == ' ') return 0;
        device = reserved_name(p, n);
        for (i = 0; i < n; ++i) {
            unsigned char c = (unsigned char)p[i];
            if (c == ':' || c < 32) return 0;
            if (used + 5 >= capacity) return 0;
            if (c >= 127 || c == '%' || strchr("<>\"|?*", c) || (device && i == 0)) {
                static const char hex[] = "0123456789abcdef";
                out[used++] = '%';
                out[used++] = hex[c >> 4];
                out[used++] = hex[c & 15];
            } else out[used++] = (char)c;
        }
        if (*end) {
            out[used++] = '/';
            p = end + 1;
        } else p = end;
    }
    out[used] = 0;
    if (suffix(out, ".pyc.marshal")) out[used - 9] = 0;
    else if (suffix(out, ".pyc") || suffix(out, ".pyo")) out[used - 1] = 0;
    else if (!suffix(out, ".py")) {
        if (used + 4 >= capacity) return 0;
        memcpy(out + used, ".py", 4);
    }
    return 1;
}

static int same_path(const char *a, const char *b)
{
    while (*a && *b)
        if (tolower((unsigned char)*a++) != tolower((unsigned char)*b++)) return 0;
    return !*a && !*b;
}

/* Every existing component below the chosen root must be a plain folder (no
 * links or reparse points); the target must not be a folder. */
static int safe_destination(const char *root, const char *path)
{
    char copy[CXPD_PATH_MAX];
    size_t n = strlen(path), start = strlen(root), i;
    if (n >= sizeof(copy)) return 0;
    memcpy(copy, path, n + 1);
    for (i = start + 1; i <= n; ++i)
        if (copy[i] == '/' || copy[i] == '\\' || !copy[i]) {
            char saved = copy[i];
            int kind;
            copy[i] = 0;
            kind = path_kind(copy);
            copy[i] = saved;
            if (kind == 3 || (i < n && kind == 1) || (i == n && kind == 2)) return 0;
        }
    return xx_store_create_dirs_a(path, false);
}

cxpd_status cxpd_write_file(const char *path, const char *data, size_t size)
{
    xx_io_device *file;
    int ok;
    if (!xx_store_create_dirs_a(path, false)) return CXPD_INPUT_ERROR;
    file = xx_io_file_open(path, "wb");
    if (!file) return CXPD_INPUT_ERROR;
    ok = !size || xx_io_write(file, data, size) == (ssize_t)size;
    if (xx_io_close(file)) ok = 0;
    return ok ? CXPD_OK : CXPD_INPUT_ERROR;
}

void cxpd_write_reset(cxpd_input *input)
{
    size_t i;
    if (!input) return;
    for (i = 0; i < input->written_count; ++i) free(input->written[i]);
    input->written_count = 0;
}

cxpd_status cxpd_write_source(cxpd_input *input, size_t index, const char *directory, char *written, size_t written_size, char *error, size_t error_size)
{
    cxpd_unit *unit;
    char relative[CXPD_PATH_MAX], path[CXPD_PATH_MAX];
    size_t i, root_length;
    cxpd_status status;
    if (written && written_size) written[0] = 0;
    if (error && error_size) error[0] = 0;
    if (!input || index >= input->count || !directory || !*directory) return CXPD_INVALID;
    unit = &input->units[index];
    if (!unit->decompiled) (void)cxpd_unit_decompile(input, index, 0);
    if (!unit->source) {
        put_error(error, error_size, "%s: no source: %s", unit->name, unit->diagnostic[0] ? unit->diagnostic : "decompile failed");
        return CXPD_INPUT_ERROR;
    }
    if (!output_name(input->kind == CXPD_INPUT_DIRECTORY || input->kind == CXPD_INPUT_ARCHIVE ? unit->name : base_name(unit->name), relative, sizeof(relative))) {
        put_error(error, error_size, "%s: unsafe output member path", unit->name);
        return CXPD_INPUT_ERROR;
    }
    for (i = 0; i < input->written_count; ++i)
        if (same_path(relative, input->written[i])) {
            put_error(error, error_size, "%s: output path collision (%s)", unit->name, relative);
            return CXPD_INPUT_ERROR;
        }
    root_length = strlen(directory);
    while (root_length > 1 && (directory[root_length - 1] == '/' || directory[root_length - 1] == '\\')) --root_length;
    if (root_length + strlen(relative) + 2 > sizeof(path)) {
        put_error(error, error_size, "%s: output path too long", unit->name);
        return CXPD_INPUT_ERROR;
    }
    memcpy(path, directory, root_length);
    path[root_length] = 0;
    {
        char root[CXPD_PATH_MAX];
        memcpy(root, path, root_length + 1);
        path[root_length] = '/';
        memcpy(path + root_length + 1, relative, strlen(relative) + 1);
        if (!xx_store_create_dirs_a(root, true) || !safe_destination(root, path)) {
            put_error(error, error_size, "%s: unsafe or unavailable output path %s", unit->name, path);
            return CXPD_INPUT_ERROR;
        }
    }
    status = cxpd_write_file(path, unit->source, unit->source_size);
    if (status != CXPD_OK) {
        put_error(error, error_size, "%s: cannot write %s", unit->name, path);
        return status;
    }
    if (input->written_count == input->written_capacity) {
        size_t capacity = input->written_capacity ? input->written_capacity * 2 : 32;
        char **grown = (char **)realloc(input->written, capacity * sizeof(char *));
        if (!grown) return CXPD_NO_MEMORY;
        input->written = grown;
        input->written_capacity = capacity;
    }
    input->written[input->written_count] = copy_string(relative);
    if (!input->written[input->written_count]) return CXPD_NO_MEMORY;
    ++input->written_count;
    if (written && written_size) snprintf(written, written_size, "%s", relative);
    return CXPD_OK;
}

/* ------------------------------------------------------ elements support */

static char **name_list(xxbyte_python_file *file, size_t index, uint32_t kind, size_t first, size_t count, const uint8_t *kinds, size_t kind_count,
                        uint8_t want, uint8_t reject, size_t *out_count)
{
    char **list = (char **)calloc(count ? count : 1, sizeof(char *));
    char text[CXPD_NAME_MAX];
    size_t i, n = 0;
    if (!list) return NULL;
    for (i = 0; i < count; ++i) {
        if (kinds) {
            uint8_t k = first + i < kind_count ? kinds[first + i] : 0;
            if (want && !(k & want)) continue;
            if (reject && (k & reject)) continue;
        }
        xxbyte_python_name_text(file, index, kind, (int64_t)(first + i), text, sizeof(text));
        if (!(list[n] = copy_string(text))) break;
        ++n;
    }
    *out_count = n;
    return list;
}

static void free_names(char **list, size_t count)
{
    size_t i;
    if (!list) return;
    for (i = 0; i < count; ++i) free(list[i]);
    free(list);
}

void cxpd__facts_free(cxpd_facts *facts, size_t count)
{
    size_t i;
    if (!facts) return;
    for (i = 0; i < count; ++i) {
        free(facts[i].qualname);
        free_names(facts[i].locals, facts[i].local_count);
        free_names(facts[i].cells, facts[i].cell_count);
        free_names(facts[i].frees, facts[i].free_count);
        free_names(facts[i].names, facts[i].name_count);
    }
    free(facts);
}

/* CPython 3.11+ locals-plus kinds */
#define CXPD_FAST_LOCAL 0x20u
#define CXPD_FAST_CELL 0x40u
#define CXPD_FAST_FREE 0x80u

cxpd_status cxpd__unit_facts(cxpd_input *input, size_t index, cxpd_facts **out, size_t *out_count)
{
    cxpd_unit *unit;
    cxpd_facts *facts;
    size_t i;
    char error[256];
    *out = NULL;
    *out_count = 0;
    if (!input || index >= input->count) return CXPD_INVALID;
    unit = &input->units[index];
    if (cxpd_unit_load(input, index, error, sizeof(error)) != CXPD_OK || !unit->code_count) return CXPD_INPUT_ERROR;
    facts = (cxpd_facts *)calloc(unit->code_count, sizeof(*facts));
    if (!facts) return CXPD_NO_MEMORY;
    for (i = 0; i < unit->code_count; ++i) {
        cxpd_facts *f = &facts[i];
        xxbyte_python_code_object object;
        f->code = i;
        f->qualname = copy_string(unit->codes[i].qualname);
        f->flags = unit->codes[i].flags;
        if (!unit->file) continue; /* archive members: names only */
        memset(&object, 0, sizeof(object));
        if (xxbyte_python_get_code(unit->file, i, &object) != XXBYTE_STATUS_OK) continue;
        f->argcount = object.argcount;
        f->posonly = object.posonlyargcount;
        f->kwonly = object.kwonlyargcount;
        f->names = name_list(unit->file, i, XXBYTE_INDEX_NAME, 0, object.name_count, NULL, 0, 0, 0, &f->name_count);
        if (unit->release >= XXBYTE_PYTHON_MODE(3, 11)) {
            xxbyte_python_object kinds_object = 0;
            const uint8_t *kinds = NULL;
            size_t kind_count = 0;
            if (xxbyte_python_code_member(unit->file, i, XXBYTE_PYTHON_CODE_LOCALSPLUS_KINDS, &kinds_object) == XXBYTE_STATUS_OK && kinds_object) {
                xxbyte_python_object_desc desc;
                if (xxbyte_python_object_info(unit->file, kinds_object, &desc) == XXBYTE_STATUS_OK && desc.count &&
                    xxbyte_python_string_bytes(unit->file, kinds_object, 0, desc.count, &kinds) == XXBYTE_STATUS_OK)
                    kind_count = desc.count;
            }
            if (!kinds) continue;
            f->locals = name_list(unit->file, i, XXBYTE_INDEX_LOCAL, 0, object.fast_count, kinds, kind_count, CXPD_FAST_LOCAL, CXPD_FAST_FREE, &f->local_count);
            f->cells = name_list(unit->file, i, XXBYTE_INDEX_LOCAL, 0, object.fast_count, kinds, kind_count, CXPD_FAST_CELL, 0, &f->cell_count);
            f->frees = name_list(unit->file, i, XXBYTE_INDEX_LOCAL, 0, object.fast_count, kinds, kind_count, CXPD_FAST_FREE, 0, &f->free_count);
        } else {
            f->locals = name_list(unit->file, i, XXBYTE_INDEX_LOCAL, 0, object.local_count, NULL, 0, 0, 0, &f->local_count);
            f->cells = name_list(unit->file, i, XXBYTE_INDEX_FREE, 0, object.cell_count, NULL, 0, 0, 0, &f->cell_count);
            f->frees = name_list(unit->file, i, XXBYTE_INDEX_FREE, object.cell_count, object.free_count, NULL, 0, 0, 0, &f->free_count);
        }
    }
    *out = facts;
    *out_count = unit->code_count;
    return CXPD_OK;
}

void **cxpd__unit_model(cxpd_input *input, size_t index)
{
    return input && index < input->count ? &input->units[index].model : NULL;
}

void cxpd__unit_set_source(cxpd_input *input, size_t index, char *source, size_t size)
{
    cxpd_unit *unit = &input->units[index];
    if (!unit->original_source) {
        unit->original_source = unit->source;
        unit->original_size = unit->source_size;
    } else free(unit->source);
    unit->source = source;
    unit->source_size = size;
    ++unit->edits;
}

const char *cxpd__unit_original_source(const cxpd_input *input, size_t index, size_t *size)
{
    const cxpd_unit *unit = &input->units[index];
    if (unit->original_source) {
        *size = unit->original_size;
        return unit->original_source;
    }
    *size = unit->source_size;
    return unit->source;
}

int cxpd_unit_edited(const cxpd_input *input, size_t index)
{
    return input && index < input->count && input->units[index].edits != 0;
}

size_t cxpd_unit_edit_count(const cxpd_input *input, size_t index)
{
    return input && index < input->count ? input->units[index].edits : 0;
}

cxpd_status cxpd_unit_revert(cxpd_input *input, size_t index)
{
    cxpd_unit *unit;
    if (!input || index >= input->count) return CXPD_INVALID;
    unit = &input->units[index];
    if (!unit->original_source) return CXPD_OK;
    free(unit->source);
    unit->source = unit->original_source;
    unit->source_size = unit->original_size;
    unit->original_source = NULL;
    unit->original_size = 0;
    unit->edits = 0;
    cxpd__model_free(unit->model);
    unit->model = NULL;
    return CXPD_OK;
}

const uint8_t *cxpd__unit_bytes(cxpd_input *input, size_t index, size_t *size, int *marshal)
{
    cxpd_unit *unit;
    char error[256];
    *size = 0;
    *marshal = 0;
    if (!input || index >= input->count || input->kind == CXPD_INPUT_ARCHIVE) return NULL;
    unit = &input->units[index];
    if (!read_unit_bytes(unit, error, sizeof(error))) return NULL;
    *size = unit->size;
    *marshal = input->kind == CXPD_INPUT_MARSHAL;
    return unit->data;
}

static xxdecompiler_mode il_mode(uint32_t release)
{
    switch (release) {
        case XXBYTE_PYTHON_MODE(2, 7): return XXDECOMPILER_MODE_PYTHON_27;
        case XXBYTE_PYTHON_MODE(3, 6): return XXDECOMPILER_MODE_PYTHON_36;
        case XXBYTE_PYTHON_MODE(3, 7): return XXDECOMPILER_MODE_PYTHON_37;
        case XXBYTE_PYTHON_MODE(3, 8): return XXDECOMPILER_MODE_PYTHON_38;
        case XXBYTE_PYTHON_MODE(3, 9): return XXDECOMPILER_MODE_PYTHON_39;
        case XXBYTE_PYTHON_MODE(3, 10): return XXDECOMPILER_MODE_PYTHON_310;
        case XXBYTE_PYTHON_MODE(3, 11): return XXDECOMPILER_MODE_PYTHON_311;
        case XXBYTE_PYTHON_MODE(3, 12): return XXDECOMPILER_MODE_PYTHON_312;
        case XXBYTE_PYTHON_MODE(3, 13): return XXDECOMPILER_MODE_PYTHON_313;
        case XXBYTE_PYTHON_MODE(3, 14): return XXDECOMPILER_MODE_PYTHON_314;
        default: return XXDECOMPILER_MODE_INVALID;
    }
}

static const char *il_kind_name(xxdecompiler_il_node_kind kind)
{
    switch (kind) {
        case XXDECOMPILER_IL_NODE_BLANK: return "BLANK";
        case XXDECOMPILER_IL_NODE_COMMENT: return "COMMENT";
        case XXDECOMPILER_IL_NODE_DIRECTIVE: return "DIRECTIVE";
        case XXDECOMPILER_IL_NODE_LABEL: return "LABEL";
        case XXDECOMPILER_IL_NODE_STATEMENT: return "STMT";
        case XXDECOMPILER_IL_NODE_BLOCK_OPEN: return "OPEN";
        case XXDECOMPILER_IL_NODE_BLOCK_CLOSE: return "CLOSE";
        default: return "?";
    }
}

cxpd_status cxpd_unit_il(cxpd_input *input, size_t index, cxpd_text *out)
{
    cxpd_unit *unit;
    xxdecompiler_options options;
    xxdecompiler_result result;
    xxdecompiler_il *il = NULL;
    xxdecompiler_status status;
    xxdecompiler_mode mode;
    const uint8_t *bytes;
    uint8_t *whole = NULL;
    size_t size = 0, i, n;
    int marshal = 0;
    char error[256], release[16];
    if (!input || index >= input->count) return CXPD_INVALID;
    unit = &input->units[index];
    (void)cxpd_unit_load(input, index, error, sizeof(error));
    cxpd_release_text(unit->release, release, sizeof(release));
    mode = il_mode(unit->release);
    if (input->kind == CXPD_INPUT_ARCHIVE) {
        cxpd_text_puts(out, "# IL is not available for archive members: the library gives no member bytes.\n");
        return CXPD_INPUT_ERROR;
    }
    if (mode == XXDECOMPILER_MODE_INVALID || !xxdecompiler_mode_enabled(mode)) {
        cxpd_text_printf(out, "# IL: no xxdecompiler mode for Python %s.\n", release);
        return CXPD_INPUT_ERROR;
    }
    bytes = cxpd__unit_bytes(input, index, &size, &marshal);
    if (!bytes) {
        cxpd_text_puts(out, "# IL: the unit's bytes cannot be read.\n");
        return CXPD_INPUT_ERROR;
    }
    if (marshal) {
        /* a .pyc header in front of the bare code object (3.7+ layout) */
        size_t header = unit->release >= XXBYTE_PYTHON_MODE(3, 7) ? 16 : unit->release >= XXBYTE_PYTHON_MODE(3, 3) ? 12 : 8;
        whole = (uint8_t *)calloc(size + header, 1);
        if (!whole) return CXPD_NO_MEMORY;
        whole[0] = (uint8_t)(unit->magic & 0xFF);
        whole[1] = (uint8_t)(unit->magic >> 8);
        whole[2] = '\r';
        whole[3] = '\n';
        memcpy(whole + header, bytes, size);
        bytes = whole;
        size += header;
    }
    memset(&options, 0, sizeof(options));
    memset(&result, 0, sizeof(result));
    status = xxdecompiler_decompile_to_il(bytes, size, mode, &options, &il, &result);
    free(whole);
    if (status != XXDECOMPILER_OK || !il) {
        cxpd_text_printf(out, "# IL (%s): %s%s%s\n", xxdecompiler_mode_name(mode), xxdecompiler_status_string(status != XXDECOMPILER_OK ? status : result.status),
                         result.diagnostic[0] ? ": " : "", result.diagnostic);
        xxdecompiler_result_free(&result);
        return CXPD_INPUT_ERROR;
    }
    n = xxdecompiler_il_function_count(il);
    cxpd_text_printf(out, "# xxdecompiler IL, mode %s, %zu function%s, %s\n", xxdecompiler_mode_name(mode), n, n == 1 ? "" : "s",
                     xxdecompiler_il_complete(il) ? "complete" : "incomplete");
    for (i = 0; i < n; ++i) {
        const xxdecompiler_il_function *f = xxdecompiler_il_function_at(il, i);
        size_t k;
        cxpd_text_printf(out, "\n# function %s%s%s: %s%s%s, %zu nodes\n", f->owner ? f->owner : "", f->owner ? "." : "", f->name ? f->name : "?",
                         xxdecompiler_status_string(f->status), f->complete ? ", complete" : "", f->diagnostic[0] ? "" : "", f->node_count);
        if (f->diagnostic[0]) cxpd_text_printf(out, "# diagnostic: %s\n", f->diagnostic);
        for (k = 0; k < f->node_count; ++k) {
            const xxdecompiler_il_node *node = &f->nodes[k];
            cxpd_text_printf(out, "%-9s%c%3u| %.*s\n", il_kind_name(node->kind), (node->flags & XXDECOMPILER_IL_NODE_FLAG_FALLBACK) ? 'F' : ' ', (unsigned)node->indent,
                             (int)node->text_size, node->text ? node->text : "");
        }
    }
    xxdecompiler_il_free(il);
    xxdecompiler_result_free(&result);
    return CXPD_OK;
}

cxpd_status cxpd_unit_xxbyte_listing(cxpd_input *input, size_t index, cxpd_text *out)
{
    const uint8_t *bytes;
    size_t size = 0;
    int marshal = 0;
    xx_buf_t buf;
    xxbyte_status status;
    if (!input || index >= input->count) return CXPD_INVALID;
    if (input->kind == CXPD_INPUT_ARCHIVE) return cxpd_disassemble(input, index, SIZE_MAX, out);
    bytes = cxpd__unit_bytes(input, index, &size, &marshal);
    if (!bytes || marshal) return cxpd_disassemble(input, index, SIZE_MAX, out);
    xx_buf_init(&buf);
    status = xxbyte_disasm_file(XXBYTE_FAMILY_PYTHON, XXBYTE_MODE_AUTO, bytes, size, 0, &buf);
    cxpd_text_printf(out, "# xxbyte_disasm_file (%s)\n", xxbyte_status_string(status));
    if (buf.data) cxpd_text_append(out, buf.data, buf.size);
    xx_buf_free(&buf);
    return status == XXBYTE_STATUS_OK ? CXPD_OK : CXPD_INPUT_ERROR;
}
