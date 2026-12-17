/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* Element model of a unit's Python source (see elements.h): a tokenizer
 * (indentation, brackets, strings with PEP 701 f-strings), a statement walker
 * that records every name occurrence with its scope and role, a resolver that
 * binds occurrences to elements by Python's scope rules (checked against the
 * code objects' own names), stable GUIDs, and checked, verified text edits. */
#include "elements.h"
#include "core_private.h"

#include <xxbyte/xxbyte_python.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =============================================================== helpers */

#define NONE ((size_t)-1)

static void *grow(void *data, size_t *capacity, size_t need, size_t item)
{
    size_t cap = *capacity ? *capacity : 16;
    void *bigger;
    if (need <= *capacity) return data;
    while (cap < need) cap *= 2;
    bigger = realloc(data, cap * item);
    if (!bigger) return NULL;
    *capacity = cap;
    return bigger;
}

#define PUSH(vec, count, cap, value, fail)                                                   \
    do {                                                                                     \
        void *grown_ = grow((vec), &(cap), (count) + 1, sizeof(*(vec)));                     \
        if (!grown_) { fail; }                                                                \
        (vec) = grown_;                                                                      \
        (vec)[(count)++] = (value);                                                          \
    } while (0)

static char *dup_n(const char *text, size_t size)
{
    char *copy = (char *)malloc(size + 1);
    if (!copy) return NULL;
    memcpy(copy, text, size);
    copy[size] = 0;
    return copy;
}

static char *dup_s(const char *text)
{
    return text ? dup_n(text, strlen(text)) : NULL;
}

static void msg(cxpd_text *out, const char *level, const char *format, ...)
{
    va_list args;
    if (!out) return;
    cxpd_text_printf(out, "%s: ", level);
    va_start(args, format);
    cxpd_text_vprintf(out, format, args);
    va_end(args);
    cxpd_text_puts(out, "\n");
}

/* ============================================================= tokenizer */

enum { TK_NAME = 1, TK_NUMBER, TK_STRING, TK_OP, TK_NEWLINE, TK_INDENT, TK_DEDENT, TK_END };

typedef struct tok {
    uint8_t type;
    uint8_t fstring;   /* f-/t-string with embedded expressions */
    size_t off, len;
    size_t sub, subn;  /* embedded expression tokens in model->sub (TK_END separated) */
} tok;

typedef struct toklist {
    tok *v;
    size_t n, cap;
} toklist;

typedef struct span {
    size_t off, len;
} span;

static const char *const k_ops[] = {"**=", "//=", ">>=", "<<=", "...", "->", ":=", "**", "//", ">>", "<<", "<=", ">=", "==", "!=", "+=", "-=", "*=", "/=", "%=",
                                    "&=", "|=", "^=", "@=", "<>", NULL};

static int id_start(unsigned char c)
{
    return c == '_' || isalpha(c) || c >= 0x80;
}

static int id_char(unsigned char c)
{
    return c == '_' || isalnum(c) || c >= 0x80;
}

typedef struct model model;
static int tokenize(model *m, size_t begin, size_t end, int top, toklist *out);

/* A string prefix (r, b, u, f, t, rb, fr, ...) followed by a quote at i:
 * returns its length, NONE when i does not start a string. */
static size_t string_prefix(const char *s, size_t i, size_t end, int *is_f)
{
    size_t n = 0;
    *is_f = 0;
    while (n < 2 && i + n < end && strchr("rRbBuUfFtT", s[i + n]) && s[i + n]) {
        if (s[i + n] == 'f' || s[i + n] == 'F' || s[i + n] == 't' || s[i + n] == 'T') *is_f = 1;
        ++n;
    }
    if (i + n < end && (s[i + n] == '\'' || s[i + n] == '"')) return n;
    return NONE;
}

typedef struct regions {
    span *v;
    size_t n, cap;
    int failed;
} regions;

static size_t scan_string(const char *s, size_t q, size_t end, int f, regions *expr);

/* An f-string replacement field from p (just after '{'): records the
 * expression part (and nested fields of the format spec); returns the
 * position after the closing '}'. */
static size_t scan_field(const char *s, size_t p, size_t end, regions *expr)
{
    size_t start = p, stop = NONE;
    int depth = 0;
    while (p < end) {
        char c = s[p];
        if (c == '\'' || c == '"') {
            size_t back = p, letters = 0;
            int nested_f = 0;
            while (back > start && letters < 2 && isalpha((unsigned char)s[back - 1])) --back, ++letters;
            if (letters && (back == start || !id_char((unsigned char)s[back - 1]))) {
                size_t k;
                for (k = back; k < p; ++k)
                    if (strchr("fFtT", s[k])) nested_f = 1;
            }
            p = scan_string(s, p, end, nested_f, NULL);
            continue;
        }
        if (c == '(' || c == '[' || c == '{') ++depth;
        else if (c == ')' || c == ']') --depth;
        else if (c == '}') {
            if (depth == 0) {
                if (stop == NONE) stop = p;
                if (expr && stop > start) PUSH(expr->v, expr->n, expr->cap, ((span){start, stop - start}), expr->failed = 1);
                return p + 1;
            }
            --depth;
        } else if (depth == 0 && stop == NONE && c == '!' && p + 1 < end && s[p + 1] != '=') {
            stop = p;
        } else if (depth == 0 && c == ':') {
            if (stop == NONE) stop = p;
            /* format spec: literal text with nested fields up to the '}' */
            ++p;
            while (p < end && s[p] != '}') {
                if (s[p] == '{') p = scan_field(s, p + 1, end, expr);
                else ++p;
            }
            continue;
        } else if (depth == 0 && stop == NONE && c == '=' && p + 1 < end && s[p + 1] != '=' && p > start && !strchr("=!<>", s[p - 1])) {
            /* self-documenting "{x=}" */
            size_t k = p + 1;
            while (k < end && (s[k] == ' ' || s[k] == '\t')) ++k;
            if (k < end && (s[k] == '}' || s[k] == '!' || s[k] == ':')) stop = p;
        }
        ++p;
    }
    return end;
}

/* The string whose opening quote is at q; returns the position after it. */
static size_t scan_string(const char *s, size_t q, size_t end, int f, regions *expr)
{
    char quote = s[q];
    int triple = q + 2 < end && s[q + 1] == quote && s[q + 2] == quote;
    size_t p = q + (triple ? 3 : 1);
    while (p < end) {
        char c = s[p];
        if (!triple && c == '\n') return p;
        if (c == '\\') {
            p += 2;
            continue;
        }
        if (c == quote && (!triple || (p + 2 < end && s[p + 1] == quote && s[p + 2] == quote))) return p + (triple ? 3 : 1);
        if (f && c == '{') {
            if (p + 1 < end && s[p + 1] == '{') {
                p += 2;
                continue;
            }
            p = scan_field(s, p + 1, end, expr);
            continue;
        }
        ++p;
    }
    return end;
}

typedef struct comment {
    size_t off, len;
} comment;

struct model; /* below */

/* ================================================================ model */

enum { SC_MODULE = 0, SC_CLASS, SC_FUNCTION, SC_LAMBDA, SC_COMP };
enum { P_NORMAL = 0, P_VARARGS, P_VARKW, P_SLASH, P_STAR };
enum { B_NONE = 0, B_PARAM, B_DEF, B_CLASS, B_IMPORT, B_ASSIGN, B_TYPEPARAM, B_ANON };

typedef struct param {
    int kind;
    int posonly, kwonly;
    span name, ann, def; /* len 0: none */
    span whole;          /* the parameter's text ("/", "*", "*args: T", "a: int = 1") */
    size_t occ;          /* the parameter's occurrence */
} param;

typedef struct scope {
    int kind;
    size_t parent;
    size_t elem;
    char *name;      /* original-text name ("<lambda>", "<listcomp>") */
    size_t ordinal;  /* anonymous scopes: index among same-kind siblings */
    size_t def_occ;  /* occurrence of the def/class name or the anonymous keyword */
    size_t facts;    /* index in model->facts, NONE */
    int async, decorated, is_lambda_sig;
    param *params;
    size_t param_count, param_cap;
    span sig;        /* bytes between the parentheses (lambda: between "lambda" and ":") */
    int has_sig;
    span ret;        /* return annotation expression */
    size_t ret_arrow_off, header_colon_off, rparen_end;
    struct { size_t off, len; int global; } *decls;
    size_t decl_count, decl_cap;
    size_t *bound;   /* elements bound here */
    size_t bound_count, bound_cap;
    uint32_t line;
} scope;

enum {
    OCC_BARE_IMPORT = 1,  /* "import x" / "from m import x": rename adds " as new" */
    OCC_DOTTED = 2,       /* "import a.b" without "as" */
    OCC_SIMPLE = 4,       /* sole target of "name = value" */
    OCC_ANNOTATED = 8,    /* "name: T [= value]" */
    OCC_WALRUS = 16,
    OCC_SUB = 32,         /* token from an f-string expression */
    OCC_CALL = 64,        /* a load directly followed by "(" */
    OCC_IMPORT_AS = 128   /* "import x as NAME" / "from m import x as NAME": ann holds x */
};

typedef struct occ {
    size_t off, len;
    uint8_t role;
    uint8_t how;       /* binding kind for binding occurrences */
    uint16_t flags;
    size_t scope;
    size_t callee;     /* KEYWORD: occurrence of the called name, NONE */
    size_t elem;       /* resolved element */
    span ann;          /* OCC_ANNOTATED: annotation expression */
    size_t stmt_off;   /* start of the statement's first token */
    size_t call_open;  /* OCC_CALL: token index of "(" in model->toks */
    size_t owner;      /* scope this occurrence opens (def/class name, lambda/for keyword), NONE */
} occ;

typedef struct ielem {
    cxpd_elem pub;
    char *name_s, *orig_s, *path_s, *type_s, *default_s;
    cxpd_elem_ref *refs;
    size_t ref_cap;
    struct refmeta { uint16_t flags; size_t scope; } *meta; /* per reference: OCC_* flags, scope index */
    size_t meta_cap;
    size_t bind_scope;   /* scope that binds it (module for builtins) */
    size_t own_scope;    /* scope element: its (first) scope, NONE */
    size_t first_occ;
    int how;
    int anon_kind;
} ielem;

typedef struct ref_index {
    size_t off, end, elem, ref;
} ref_index;

struct model {
    const char *src;
    size_t size;
    uint32_t release;
    int py2;
    char unit_key[512];
    size_t *line_starts;
    size_t line_count, line_cap;
    toklist toks, sub;
    comment *comments;
    size_t comment_count, comment_cap;
    span *attrs; /* attribute names (obj.NAME) */
    size_t attr_count, attr_cap;
    scope *scopes;
    size_t scope_count, scope_cap;
    occ *occs;
    size_t occ_count, occ_cap;
    ielem *elems;
    size_t elem_count, elem_cap;
    ref_index *index;
    size_t index_count;
    cxpd_facts *facts;
    size_t fact_count;
    long *code_lines;
    size_t code_count;
    span *fallback_lines; /* [first, last] one-based line ranges */
    size_t fallback_count, fallback_cap;
    size_t verified, mismatched;
    int failed;
    char error[256];
};

/* line/column of a byte offset */
static void line_col(const model *m, size_t off, uint32_t *line, uint32_t *col)
{
    size_t lo = 0, hi = m->line_count;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (m->line_starts[mid] <= off) lo = mid;
        else hi = mid;
    }
    *line = (uint32_t)lo + 1;
    *col = (uint32_t)(off - m->line_starts[lo]);
}

static int tok_is(const model *m, const tok *t, const char *text)
{
    size_t n = strlen(text);
    return t->len == n && !memcmp(m->src + t->off, text, n);
}




/* --------------------------------------------------------------- keywords */

static const char *const k_keywords[] = {"False", "None", "True", "and", "as", "assert", "async", "await", "break", "class", "continue", "def", "del", "elif", "else",
                                         "except", "finally", "for", "from", "global", "if", "import", "in", "is", "lambda", "nonlocal", "not", "or", "pass", "raise",
                                         "return", "try", "while", "with", "yield", NULL};

static int is_keyword_text(const char *s, size_t n, int py2)
{
    size_t i;
    for (i = 0; k_keywords[i]; ++i)
        if (strlen(k_keywords[i]) == n && !memcmp(k_keywords[i], s, n)) return 1;
    if (py2 && ((n == 5 && !memcmp(s, "print", 5)) || (n == 4 && !memcmp(s, "exec", 4)))) return 1;
    return 0;
}

static int is_kw(const model *m, const tok *t)
{
    return t->type == TK_NAME && is_keyword_text(m->src + t->off, t->len, 0);
}

static const char *const k_builtins[] = {
    "ArithmeticError", "AssertionError", "AttributeError", "BaseException", "BaseExceptionGroup", "BlockingIOError", "BrokenPipeError", "BufferError",
    "BytesWarning", "ChildProcessError", "ConnectionAbortedError", "ConnectionError", "ConnectionRefusedError", "ConnectionResetError", "DeprecationWarning",
    "EOFError", "Ellipsis", "EncodingWarning", "EnvironmentError", "Exception", "ExceptionGroup", "FileExistsError", "FileNotFoundError", "FloatingPointError",
    "FutureWarning", "GeneratorExit", "IOError", "ImportError", "ImportWarning", "IndentationError", "IndexError", "InterruptedError", "IsADirectoryError",
    "KeyError", "KeyboardInterrupt", "LookupError", "MemoryError", "ModuleNotFoundError", "NameError", "NotADirectoryError", "NotImplemented",
    "NotImplementedError", "OSError", "OverflowError", "PendingDeprecationWarning", "PermissionError", "ProcessLookupError", "PythonFinalizationError",
    "RecursionError", "ReferenceError", "ResourceWarning", "RuntimeError", "RuntimeWarning", "StandardError", "StopAsyncIteration", "StopIteration",
    "SyntaxError", "SyntaxWarning", "SystemError", "SystemExit", "TabError", "TimeoutError", "TypeError", "UnboundLocalError", "UnicodeDecodeError",
    "UnicodeEncodeError", "UnicodeError", "UnicodeTranslateError", "UnicodeWarning", "UserWarning", "ValueError", "Warning", "WindowsError",
    "ZeroDivisionError", "__annotations__", "__build_class__", "__builtins__", "__debug__", "__doc__", "__file__", "__import__", "__loader__", "__name__",
    "__package__", "__path__", "__spec__", "abs", "aiter", "all", "anext", "any", "apply", "ascii", "basestring", "bin", "bool", "breakpoint", "buffer",
    "bytearray", "bytes", "callable", "chr", "classmethod", "cmp", "coerce", "compile", "complex", "copyright", "credits", "delattr", "dict", "dir", "divmod",
    "enumerate", "eval", "exec", "execfile", "exit", "file", "filter", "float", "format", "frozenset", "getattr", "globals", "hasattr", "hash", "help", "hex",
    "id", "input", "int", "intern", "isinstance", "issubclass", "iter", "len", "license", "list", "locals", "long", "map", "max", "memoryview", "min", "next",
    "object", "oct", "open", "ord", "pow", "print", "property", "quit", "range", "raw_input", "reduce", "reload", "repr", "reversed", "round", "set", "setattr",
    "slice", "sorted", "staticmethod", "str", "sum", "super", "tuple", "type", "unichr", "unicode", "vars", "xrange", "zip", NULL};

static int is_builtin(const char *s, size_t n)
{
    size_t i;
    for (i = 0; k_builtins[i]; ++i)
        if (strlen(k_builtins[i]) == n && !memcmp(k_builtins[i], s, n)) return 1;
    return 0;
}

/* -------------------------------------------------------------- tokenize */

static int push_tok(toklist *list, tok t)
{
    void *g = grow(list->v, &list->cap, list->n + 1, sizeof(tok));
    if (!g) return 0;
    list->v = (tok *)g;
    list->v[list->n++] = t;
    return 1;
}

/* Tokenizes src[begin, end). top: the whole source (NEWLINE, INDENT and
 * DEDENT tokens, comments recorded); otherwise an f-string expression. */
static int tokenize(model *m, size_t begin, size_t end, int top, toklist *out)
{
    const char *s = m->src;
    size_t i = begin, indents[256], depth_indent = 1;
    int depth = 0, line_has_tokens = 0, at_line_start = 1;
    indents[0] = 0;
    while (i < end) {
        unsigned char c = (unsigned char)s[i];
        tok t;
        memset(&t, 0, sizeof(t));
        if (c == '\n') {
            if (top && depth == 0 && line_has_tokens) {
                t.type = TK_NEWLINE;
                t.off = i;
                t.len = 0;
                if (!push_tok(out, t)) return 0;
                line_has_tokens = 0;
            }
            if (depth == 0) at_line_start = 1;
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f') {
            ++i;
            continue;
        }
        if (c == '\\' && i + 1 < end && (s[i + 1] == '\n' || (s[i + 1] == '\r' && i + 2 < end && s[i + 2] == '\n'))) {
            i += s[i + 1] == '\r' ? 3 : 2;
            at_line_start = 0;
            continue;
        }
        if (c == '#') {
            size_t e = i;
            while (e < end && s[e] != '\n') ++e;
            if (top) {
                comment cm = {i, e - i};
                PUSH(m->comments, m->comment_count, m->comment_cap, cm, return 0);
            }
            i = e;
            continue;
        }
        /* first token of a logical line: indentation */
        if (top && at_line_start && depth == 0 && !line_has_tokens) {
            size_t ls = i, width = 0;
            while (ls > begin && s[ls - 1] != '\n') --ls;
            for (; ls < i; ++ls) width = s[ls] == '\t' ? (width / 8 + 1) * 8 : width + 1;
            if (width > indents[depth_indent - 1]) {
                if (depth_indent < 256) indents[depth_indent++] = width;
                t.type = TK_INDENT;
                t.off = i;
                if (!push_tok(out, t)) return 0;
            } else
                while (depth_indent > 1 && width < indents[depth_indent - 1]) {
                    --depth_indent;
                    t.type = TK_DEDENT;
                    t.off = i;
                    if (!push_tok(out, t)) return 0;
                }
        }
        at_line_start = 0;
        line_has_tokens = 1;
        memset(&t, 0, sizeof(t));
        t.off = i;
        {
            int is_f = 0;
            size_t prefix = id_start(c) ? string_prefix(s, i, end, &is_f) : (c == '\'' || c == '"') ? 0 : NONE;
            if (prefix != NONE) {
                regions expr = {NULL, 0, 0, 0};
                size_t e = scan_string(s, i + prefix, end, is_f, is_f ? &expr : NULL);
                t.type = TK_STRING;
                t.len = e - i;
                t.fstring = (uint8_t)is_f;
                if (expr.failed) {
                    free(expr.v);
                    return 0;
                }
                if (expr.n) {
                    /* embedded expressions: tokenized apart, then appended
                     * contiguously (nested strings add their own runs first) */
                    toklist run = {NULL, 0, 0};
                    size_t k;
                    for (k = 0; k < expr.n; ++k) {
                        tok sep;
                        if (!tokenize(m, expr.v[k].off, expr.v[k].off + expr.v[k].len, 0, &run)) {
                            free(run.v);
                            free(expr.v);
                            return 0;
                        }
                        memset(&sep, 0, sizeof(sep));
                        sep.type = TK_END;
                        sep.off = expr.v[k].off + expr.v[k].len;
                        if (!push_tok(&run, sep)) {
                            free(run.v);
                            free(expr.v);
                            return 0;
                        }
                    }
                    t.sub = m->sub.n;
                    for (k = 0; k < run.n; ++k)
                        if (!push_tok(&m->sub, run.v[k])) {
                            free(run.v);
                            free(expr.v);
                            return 0;
                        }
                    t.subn = run.n;
                    free(run.v);
                }
                free(expr.v);
                if (!push_tok(out, t)) return 0;
                i = e;
                continue;
            }
        }
        if (id_start(c)) {
            size_t e = i + 1;
            while (e < end && id_char((unsigned char)s[e])) ++e;
            t.type = TK_NAME;
            t.len = e - i;
            if (!push_tok(out, t)) return 0;
            i = e;
            continue;
        }
        if (isdigit(c) || (c == '.' && i + 1 < end && isdigit((unsigned char)s[i + 1]))) {
            size_t e = i + 1;
            int hex = c == '0' && e < end && (s[e] == 'x' || s[e] == 'X');
            while (e < end) {
                char d = s[e];
                if (isalnum((unsigned char)d) || d == '_' || d == '.') ++e;
                else if ((d == '+' || d == '-') && !hex && (s[e - 1] == 'e' || s[e - 1] == 'E')) ++e;
                else break;
            }
            t.type = TK_NUMBER;
            t.len = e - i;
            if (!push_tok(out, t)) return 0;
            i = e;
            continue;
        }
        {
            size_t k, n = 1;
            for (k = 0; k_ops[k]; ++k) {
                size_t l = strlen(k_ops[k]);
                if (i + l <= end && !memcmp(s + i, k_ops[k], l)) {
                    n = l;
                    break;
                }
            }
            if (n == 1) {
                if (c == '(' || c == '[' || c == '{') ++depth;
                else if ((c == ')' || c == ']' || c == '}') && depth > 0) --depth;
            }
            t.type = TK_OP;
            t.len = n;
            if (!push_tok(out, t)) return 0;
            i += n;
        }
    }
    if (top) {
        tok t;
        memset(&t, 0, sizeof(t));
        t.off = end;
        if (line_has_tokens) {
            t.type = TK_NEWLINE;
            if (!push_tok(out, t)) return 0;
        }
        while (depth_indent > 1) {
            --depth_indent;
            t.type = TK_DEDENT;
            if (!push_tok(out, t)) return 0;
        }
        t.type = TK_END;
        if (!push_tok(out, t)) return 0;
    }
    return 1;
}

/* ================================================================ walker */

typedef struct walker {
    model *m;
    const tok *v; /* token array being walked (toks or sub) */
    size_t n;
    int sub;
} walker;

static size_t new_scope(model *m, int kind, size_t parent, const char *name, size_t def_occ)
{
    scope sc;
    size_t i, ordinal = 0;
    memset(&sc, 0, sizeof(sc));
    sc.kind = kind;
    sc.parent = parent;
    sc.elem = NONE;
    sc.def_occ = def_occ;
    sc.facts = NONE;
    sc.name = dup_s(name);
    sc.ret_arrow_off = sc.header_colon_off = sc.rparen_end = NONE;
    if (!sc.name) {
        m->failed = 1;
        return 0;
    }
    if (kind == SC_LAMBDA || kind == SC_COMP)
        for (i = 0; i < m->scope_count; ++i)
            if (m->scopes[i].parent == parent && m->scopes[i].kind == kind && !strcmp(m->scopes[i].name, name)) ++ordinal;
    sc.ordinal = ordinal;
    PUSH(m->scopes, m->scope_count, m->scope_cap, sc, m->failed = 1; free(sc.name); return 0);
    if (def_occ != NONE && def_occ < m->occ_count) m->occs[def_occ].owner = m->scope_count - 1;
    return m->scope_count - 1;
}

static size_t add_occ(model *m, size_t off, size_t len, int role, int how, size_t scope_index, uint16_t flags)
{
    occ o;
    memset(&o, 0, sizeof(o));
    o.off = off;
    o.len = len;
    o.role = (uint8_t)role;
    o.how = (uint8_t)how;
    o.flags = flags;
    o.scope = scope_index;
    o.callee = NONE;
    o.elem = NONE;
    o.stmt_off = off;
    o.call_open = NONE;
    o.owner = NONE;
    PUSH(m->occs, m->occ_count, m->occ_cap, o, m->failed = 1; return NONE);
    return m->occ_count - 1;
}

/* matching closer of the opener at i (or n) */
static size_t match_close(const walker *w, size_t i, size_t end)
{
    int depth = 0;
    for (; i < end; ++i) {
        const tok *t = &w->v[i];
        if (t->type != TK_OP || t->len != 1) continue;
        {
            char c = w->m->src[t->off];
            if (c == '(' || c == '[' || c == '{') ++depth;
            else if (c == ')' || c == ']' || c == '}') {
                if (--depth == 0) return i;
            }
        }
    }
    return end;
}

static int op_is(const walker *w, size_t i, const char *text)
{
    return i < w->n && w->v[i].type == TK_OP && tok_is(w->m, &w->v[i], text);
}

static int name_is(const walker *w, size_t i, const char *text)
{
    return i < w->n && w->v[i].type == TK_NAME && tok_is(w->m, &w->v[i], text);
}

static int is_opener(const walker *w, size_t i)
{
    return op_is(w, i, "(") || op_is(w, i, "[") || op_is(w, i, "{");
}

static int is_closer(const walker *w, size_t i)
{
    return op_is(w, i, ")") || op_is(w, i, "]") || op_is(w, i, "}");
}

/* token ends an atom (so a following "(" or "[" is a call/subscript) */
static int ends_atom(const walker *w, size_t i)
{
    const tok *t;
    if (i >= w->n) return 0;
    t = &w->v[i];
    if (t->type == TK_NAME) return !is_kw(w->m, t) || tok_is(w->m, t, "None") || tok_is(w->m, t, "True") || tok_is(w->m, t, "False");
    if (t->type == TK_STRING || t->type == TK_NUMBER) return 1;
    return is_closer(w, i);
}

/* next index at the same depth (relative to from) of a token satisfying
 * stop, or end */
typedef int (*stop_fn)(const walker *, size_t);

static size_t find_depth0(const walker *w, size_t from, size_t end, stop_fn stop)
{
    size_t i;
    int lambdas = 0;
    for (i = from; i < end; ++i) {
        if (is_opener(w, i)) {
            i = match_close(w, i, end);
            continue;
        }
        if (name_is(w, i, "lambda")) ++lambdas;
        if (op_is(w, i, ":") && lambdas) {
            --lambdas;
            continue;
        }
        if (stop(w, i)) return i;
    }
    return end;
}

static int stop_comma(const walker *w, size_t i)
{
    return op_is(w, i, ",");
}

static int stop_colon(const walker *w, size_t i)
{
    return op_is(w, i, ":");
}

static int stop_assign(const walker *w, size_t i)
{
    return op_is(w, i, "=");
}

static int stop_in(const walker *w, size_t i)
{
    return name_is(w, i, "in");
}

static int stop_as(const walker *w, size_t i)
{
    return name_is(w, i, "as");
}

static int stop_for_if(const walker *w, size_t i)
{
    return name_is(w, i, "for") || name_is(w, i, "if") || name_is(w, i, "async");
}

static int stop_for(const walker *w, size_t i)
{
    return name_is(w, i, "for");
}

static int stop_semicolon(const walker *w, size_t i)
{
    return op_is(w, i, ";");
}

static int is_augop(const walker *w, size_t i)
{
    static const char *const aug[] = {"+=", "-=", "*=", "/=", "//=", "%=", "**=", ">>=", "<<=", "&=", "|=", "^=", "@=", NULL};
    size_t k;
    for (k = 0; aug[k]; ++k)
        if (op_is(w, i, aug[k])) return 1;
    return 0;
}

static int stop_aug(const walker *w, size_t i)
{
    return is_augop(w, i);
}

/* nearest scope that is not a comprehension (walrus targets) */
static size_t walrus_scope(const model *m, size_t sc)
{
    while (m->scopes[sc].kind == SC_COMP && m->scopes[sc].parent != NONE) sc = m->scopes[sc].parent;
    return sc;
}

enum { MODE_LOAD = 0, MODE_STORE, MODE_DEL };

static void walk_expr(walker *w, size_t from, size_t to, size_t sc, int mode, size_t stmt_off);

static void walk_sub(model *m, const tok *t, size_t sc)
{
    walker sw;
    size_t k, start;
    if (!t->subn) return;
    sw.m = m;
    sw.v = m->sub.v + t->sub;
    sw.n = t->subn;
    sw.sub = 1;
    start = 0;
    for (k = 0; k < sw.n; ++k)
        if (sw.v[k].type == TK_END) {
            walk_expr(&sw, start, k, sc, MODE_LOAD, sw.v[start < k ? start : k].off);
            start = k + 1;
        }
}

static void parse_params(walker *w, size_t from, size_t to, size_t fn, size_t enclosing, int lambda);

/* lambda at i: returns the index after its body */
static size_t walk_lambda(walker *w, size_t i, size_t to, size_t sc)
{
    model *m = w->m;
    size_t colon = i + 1, body_end, ls;
    int depth = 0;
    /* parameters up to the ':' at this depth */
    for (; colon < to; ++colon) {
        if (is_opener(w, colon)) {
            colon = match_close(w, colon, to);
            continue;
        }
        if (op_is(w, colon, ":")) break;
    }
    ls = new_scope(m, SC_LAMBDA, sc, "<lambda>", add_occ(m, w->v[i].off, w->v[i].len, CXPD_REF_DEFINITION, B_ANON, sc, w->sub ? OCC_SUB : 0));
    if (m->failed) return to;
    m->scopes[ls].has_sig = 1;
    m->scopes[ls].is_lambda_sig = 1;
    m->scopes[ls].sig.off = w->v[i].off + w->v[i].len;
    m->scopes[ls].sig.len = (colon < to ? w->v[colon].off : w->v[to - 1].off + w->v[to - 1].len) - m->scopes[ls].sig.off;
    parse_params(w, i + 1, colon, ls, sc, 1);
    /* body: to the ',' / closer / 'for' at this depth */
    for (body_end = colon + 1; body_end < to; ++body_end) {
        if (is_opener(w, body_end)) {
            body_end = match_close(w, body_end, to);
            continue;
        }
        if (name_is(w, body_end, "lambda")) {
            ++depth;
            continue;
        }
        if (op_is(w, body_end, ":") && depth) {
            --depth;
            continue;
        }
        if (op_is(w, body_end, ",") || is_closer(w, body_end) || name_is(w, body_end, "for") || op_is(w, body_end, ";") ||
            (op_is(w, body_end, "=") && !depth))
            break;
    }
    if (colon + 1 < body_end) walk_expr(w, colon + 1, body_end, ls, MODE_LOAD, w->v[i].off);
    return body_end;
}

/* comprehension inside the brackets (open, close) whose depth-1 contents
 * hold a 'for': element, clauses; the first iterable belongs to sc. */
static void walk_comprehension(walker *w, size_t open, size_t close, size_t sc, size_t first_for)
{
    model *m = w->m;
    const char *name;
    char bracket = m->src[w->v[open].off];
    size_t cs, i, clause;
    int first = 1;
    if (bracket == '[') name = "<listcomp>";
    else if (bracket == '(') name = "<genexpr>";
    else name = find_depth0(w, open + 1, first_for, stop_colon) < first_for ? "<dictcomp>" : "<setcomp>";
    {
        size_t kw = first_for;
        if (kw > open + 1 && name_is(w, kw - 1, "async")) --kw;
        cs = new_scope(m, SC_COMP, sc, name, add_occ(m, w->v[kw].off, w->v[kw].len, CXPD_REF_DEFINITION, B_ANON, sc, w->sub ? OCC_SUB : 0));
    }
    if (m->failed) return;
    clause = first_for;
    while (clause < close) {
        size_t next;
        if (name_is(w, clause, "async")) ++clause;
        if (name_is(w, clause, "for")) {
            size_t in = find_depth0(w, clause + 1, close, stop_in);
            next = find_depth0(w, in + 1, close, stop_for_if);
            walk_expr(w, clause + 1, in, cs, MODE_STORE, w->v[clause].off);
            if (in < close) walk_expr(w, in + 1, next, first ? sc : cs, MODE_LOAD, w->v[clause].off);
            first = 0;
        } else if (name_is(w, clause, "if")) {
            next = find_depth0(w, clause + 1, close, stop_for_if);
            walk_expr(w, clause + 1, next, cs, MODE_LOAD, w->v[clause].off);
        } else
            next = clause + 1;
        clause = next;
    }
    /* the element (dict: key and value) */
    i = open + 1;
    if (i < first_for) walk_expr(w, i, first_for > open + 1 && name_is(w, first_for - 1, "async") ? first_for - 1 : first_for, cs, MODE_LOAD, w->v[open].off);
}

/* Records the names of tokens [from, to) in scope sc. */
static void walk_expr(walker *w, size_t from, size_t to, size_t sc, int mode, size_t stmt_off)
{
    model *m = w->m;
    size_t i;
    if (m->failed) return;
    for (i = from; i < to && !m->failed; ++i) {
        const tok *t = &w->v[i];
        if (t->type == TK_STRING) {
            if (t->subn) walk_sub(m, t, sc);
            continue;
        }
        if (t->type == TK_OP) {
            if (is_opener(w, i)) {
                size_t close = match_close(w, i, to), first_for;
                int trailer = i > from && ends_atom(w, i - 1);
                int call = trailer && op_is(w, i, "(");
                first_for = find_depth0(w, i + 1, close, stop_for);
                if (first_for < close && !op_is(w, i, "[")) {
                    walk_comprehension(w, i, close, sc, first_for);
                } else if (first_for < close && !trailer) {
                    walk_comprehension(w, i, close, sc, first_for);
                } else if (call) {
                    /* arguments: keyword names belong to the callee */
                    size_t a = i + 1;
                    size_t callee = NONE;
                    if (i > from && w->v[i - 1].type == TK_NAME && !(i >= 2 && op_is(w, i - 2, "."))) {
                        size_t k;
                        for (k = m->occ_count; k-- > 0;)
                            if (m->occs[k].off == w->v[i - 1].off) {
                                callee = k;
                                m->occs[k].flags |= OCC_CALL;
                                if (!w->sub) m->occs[k].call_open = (size_t)(&w->v[i] - m->toks.v);
                                break;
                            }
                    }
                    while (a < close) {
                        size_t e = find_depth0(w, a, close, stop_comma);
                        if (a + 1 < e && w->v[a].type == TK_NAME && op_is(w, a + 1, "=")) {
                            size_t o = add_occ(m, w->v[a].off, w->v[a].len, CXPD_REF_KEYWORD, B_NONE, sc, w->sub ? OCC_SUB : 0);
                            if (o != NONE) m->occs[o].callee = callee;
                            walk_expr(w, a + 2, e, sc, MODE_LOAD, stmt_off);
                        } else
                            walk_expr(w, a, e, sc, MODE_LOAD, stmt_off);
                        a = e + 1;
                    }
                } else if (trailer) {
                    walk_expr(w, i + 1, close, sc, MODE_LOAD, stmt_off);
                } else {
                    /* grouping, tuple/list display, dict/set display */
                    walk_expr(w, i + 1, close, sc, op_is(w, i, "{") ? MODE_LOAD : mode, stmt_off);
                }
                i = close;
                continue;
            }
            continue;
        }
        if (t->type != TK_NAME) continue;
        if (name_is(w, i, "lambda")) {
            i = walk_lambda(w, i, to, sc) - 1;
            continue;
        }
        if (is_kw(m, t)) continue;
        if (i > from && op_is(w, i - 1, ".")) {
            span a = {t->off, t->len};
            PUSH(m->attrs, m->attr_count, m->attr_cap, a, m->failed = 1);
            continue;
        }
        if (op_is(w, i + 1, ":=")) {
            size_t o = add_occ(m, t->off, t->len, CXPD_REF_STORE, B_ASSIGN, walrus_scope(m, sc), (uint16_t)(OCC_WALRUS | (w->sub ? OCC_SUB : 0)));
            if (o != NONE) m->occs[o].stmt_off = stmt_off;
            continue;
        }
        {
            int role = CXPD_REF_LOAD;
            if (mode != MODE_LOAD && !op_is(w, i + 1, ".") && !op_is(w, i + 1, "(") && !op_is(w, i + 1, "["))
                role = mode == MODE_DEL ? CXPD_REF_DELETE : CXPD_REF_STORE;
            {
                size_t o = add_occ(m, t->off, t->len, role, role == CXPD_REF_STORE ? B_ASSIGN : B_NONE, sc, w->sub ? OCC_SUB : 0);
                if (o != NONE) m->occs[o].stmt_off = stmt_off;
            }
        }
    }
}

/* Parameter list tokens [from, to) of function/lambda fn; annotations and
 * defaults are evaluated in enclosing. */
static void parse_params(walker *w, size_t from, size_t to, size_t fn, size_t enclosing, int lambda)
{
    model *m = w->m;
    size_t a = from;
    int kwonly = 0;
    size_t first_param = m->scopes[fn].param_count;
    while (a < to && !m->failed) {
        size_t e = find_depth0(w, a, to, stop_comma);
        param p;
        size_t k = a;
        memset(&p, 0, sizeof(p));
        p.occ = NONE;
        if (a == e) {
            a = e + 1;
            continue;
        }
        p.whole.off = w->v[a].off;
        p.whole.len = w->v[e - 1].off + w->v[e - 1].len - p.whole.off;
        if (op_is(w, k, "/")) {
            size_t q;
            p.kind = P_SLASH;
            for (q = first_param; q < m->scopes[fn].param_count; ++q) m->scopes[fn].params[q].posonly = 1;
        } else if (op_is(w, k, "*") && (k + 1 == e)) {
            p.kind = P_STAR;
            kwonly = 1;
        } else {
            if (op_is(w, k, "*")) {
                p.kind = P_VARARGS;
                kwonly = 1;
                ++k;
            } else if (op_is(w, k, "**")) {
                p.kind = P_VARKW;
                ++k;
            } else
                p.kwonly = kwonly;
            if (k < e && w->v[k].type == TK_NAME) {
                size_t colon = !lambda ? find_depth0(w, k + 1, e, stop_colon) : e;
                size_t eq = find_depth0(w, k + 1, e, stop_assign);
                p.name.off = w->v[k].off;
                p.name.len = w->v[k].len;
                p.occ = add_occ(m, w->v[k].off, w->v[k].len, CXPD_REF_DEFINITION, B_PARAM, fn, w->sub ? OCC_SUB : 0);
                if (colon < e && colon < eq) {
                    size_t ae = eq < e ? eq : e;
                    if (colon + 1 < ae) {
                        p.ann.off = w->v[colon + 1].off;
                        p.ann.len = w->v[ae - 1].off + w->v[ae - 1].len - p.ann.off;
                        walk_expr(w, colon + 1, ae, enclosing, MODE_LOAD, w->v[a].off);
                    }
                }
                if (eq < e && eq + 1 < e) {
                    p.def.off = w->v[eq + 1].off;
                    p.def.len = w->v[e - 1].off + w->v[e - 1].len - p.def.off;
                    walk_expr(w, eq + 1, e, enclosing, MODE_LOAD, w->v[a].off);
                }
            } else if (k < e && op_is(w, k, "(")) {
                /* Python 2 tuple parameters: names are stores */
                walk_expr(w, k, e, fn, MODE_STORE, w->v[a].off);
                p.name.off = w->v[k].off;
                p.name.len = 0;
            }
        }
        PUSH(m->scopes[fn].params, m->scopes[fn].param_count, m->scopes[fn].param_cap, p, m->failed = 1);
        a = e + 1;
    }
}

static void walk_targets(walker *w, size_t from, size_t to, size_t sc, int mode, size_t stmt_off)
{
    walk_expr(w, from, to, sc, mode, stmt_off);
}

static void add_decl(model *m, size_t sc, const tok *t, int global)
{
    scope *s = &m->scopes[sc];
    void *g = grow(s->decls, &s->decl_cap, s->decl_count + 1, sizeof(*s->decls));
    if (!g) {
        m->failed = 1;
        return;
    }
    s->decls = g;
    s->decls[s->decl_count].off = t->off;
    s->decls[s->decl_count].len = t->len;
    s->decls[s->decl_count].global = global;
    ++s->decl_count;
}

/* "x as NAME": the binding is NAME; a single imported name x is kept so a
 * rename back to x can drop the "as" */
static void import_as(model *m, walker *w, size_t a, size_t as, size_t sc)
{
    size_t o = add_occ(m, w->v[as + 1].off, w->v[as + 1].len, CXPD_REF_IMPORT, B_IMPORT, sc, 0);
    if (o != NONE && as == a + 1 && w->v[a].type == TK_NAME) {
        m->occs[o].flags |= OCC_IMPORT_AS;
        m->occs[o].ann.off = w->v[a].off;
        m->occs[o].ann.len = w->v[a].len;
    }
}

static void parse_import(walker *w, size_t from, size_t to, size_t sc)
{
    model *m = w->m;
    size_t a;
    if (name_is(w, from, "import")) {
        a = from + 1;
        while (a < to) {
            size_t e = find_depth0(w, a, to, stop_comma), as = find_depth0(w, a, e, stop_as);
            if (as < e && as + 1 < e && w->v[as + 1].type == TK_NAME)
                import_as(m, w, a, as, sc);
            else if (a < e && w->v[a].type == TK_NAME)
                (void)add_occ(m, w->v[a].off, w->v[a].len, CXPD_REF_IMPORT, B_IMPORT, sc, (uint16_t)(OCC_BARE_IMPORT | (e > a + 1 ? OCC_DOTTED : 0)));
            a = e + 1;
        }
        return;
    }
    /* from X import ... */
    for (a = from + 1; a < to && !name_is(w, a, "import"); ++a) {
    }
    if (a >= to) return;
    ++a;
    if (a < to && op_is(w, a, "(")) {
        size_t close = match_close(w, a, to);
        to = close;
        ++a;
    }
    while (a < to) {
        size_t e = find_depth0(w, a, to, stop_comma), as = find_depth0(w, a, e, stop_as);
        if (as < e && as + 1 < e && w->v[as + 1].type == TK_NAME)
            import_as(m, w, a, as, sc);
        else if (a < e && w->v[a].type == TK_NAME)
            (void)add_occ(m, w->v[a].off, w->v[a].len, CXPD_REF_IMPORT, B_IMPORT, sc, OCC_BARE_IMPORT);
        a = e + 1;
    }
}

/* match/case pattern: capture names are stores */
static void walk_pattern(walker *w, size_t from, size_t to, size_t sc, size_t stmt_off)
{
    model *m = w->m;
    size_t i;
    for (i = from; i < to; ++i) {
        const tok *t = &w->v[i];
        if (t->type == TK_STRING) continue;
        if (t->type != TK_NAME || is_kw(m, t)) continue;
        if (tok_is(m, t, "_")) continue;
        if (i > from && op_is(w, i - 1, ".")) continue;
        if (op_is(w, i + 1, ".") || op_is(w, i + 1, "(")) {
            /* a dotted value or a class pattern: loads */
            size_t o = add_occ(m, t->off, t->len, CXPD_REF_LOAD, B_NONE, sc, 0);
            if (o != NONE) m->occs[o].stmt_off = stmt_off;
            continue;
        }
        if (op_is(w, i + 1, "=") && i > from && (op_is(w, i - 1, "(") || op_is(w, i - 1, ","))) continue; /* keyword pattern */
        {
            size_t o = add_occ(m, t->off, t->len, CXPD_REF_STORE, B_ASSIGN, sc, 0);
            if (o != NONE) m->occs[o].stmt_off = stmt_off;
        }
    }
}

static void parse_simple(walker *w, size_t from, size_t to, size_t sc);

/* One simple statement [from, to). */
static void parse_small(walker *w, size_t from, size_t to, size_t sc)
{
    model *m = w->m;
    size_t stmt_off;
    if (from >= to) return;
    stmt_off = w->v[from].off;
    if (w->v[from].type == TK_NAME) {
        if (name_is(w, from, "pass") || name_is(w, from, "break") || name_is(w, from, "continue")) return;
        if (name_is(w, from, "global") || name_is(w, from, "nonlocal")) {
            size_t i;
            int global = name_is(w, from, "global");
            for (i = from + 1; i < to; ++i)
                if (w->v[i].type == TK_NAME) {
                    add_decl(m, sc, &w->v[i], global);
                    (void)add_occ(m, w->v[i].off, w->v[i].len, CXPD_REF_DECLARATION, B_NONE, sc, 0);
                }
            return;
        }
        if (name_is(w, from, "import") || name_is(w, from, "from")) {
            parse_import(w, from, to, sc);
            return;
        }
        if (name_is(w, from, "del")) {
            walk_targets(w, from + 1, to, sc, MODE_DEL, stmt_off);
            return;
        }
        if (name_is(w, from, "return") || name_is(w, from, "yield") || name_is(w, from, "raise") || name_is(w, from, "assert") || name_is(w, from, "await")) {
            walk_expr(w, from + 1, to, sc, MODE_LOAD, stmt_off);
            return;
        }
        if (m->py2 && (name_is(w, from, "print") || name_is(w, from, "exec")) && !op_is(w, from + 1, "=")) {
            walk_expr(w, from + 1, to, sc, MODE_LOAD, stmt_off);
            return;
        }
        if (name_is(w, from, "type") && from + 2 < to && w->v[from + 1].type == TK_NAME && (op_is(w, from + 2, "=") || op_is(w, from + 2, "["))) {
            size_t eq = find_depth0(w, from + 2, to, stop_assign);
            (void)add_occ(m, w->v[from + 1].off, w->v[from + 1].len, CXPD_REF_STORE, B_ASSIGN, sc, 0);
            if (eq < to) walk_expr(w, eq + 1, to, sc, MODE_LOAD, stmt_off);
            return;
        }
    }
    {
        size_t eq = find_depth0(w, from, to, stop_assign), aug = find_depth0(w, from, to, stop_aug), colon = find_depth0(w, from, to, stop_colon);
        if (aug < to && aug < eq) {
            size_t o0 = m->occ_count, k;
            walk_targets(w, from, aug, sc, MODE_STORE, stmt_off);
            /* augmented: the target is read too */
            for (k = o0; k < m->occ_count; ++k)
                if (m->occs[k].role == CXPD_REF_STORE) {
                    size_t o = add_occ(m, m->occs[k].off, m->occs[k].len, CXPD_REF_LOAD, B_NONE, sc, 0);
                    if (o != NONE) m->occs[o].stmt_off = stmt_off;
                }
            walk_expr(w, aug + 1, to, sc, MODE_LOAD, stmt_off);
            return;
        }
        if (colon < to && colon < eq) {
            /* annotated assignment: target ':' annotation ['=' value] */
            size_t o0 = m->occ_count, k, ae = eq < to ? eq : to;
            walk_targets(w, from, colon, sc, MODE_STORE, stmt_off);
            for (k = o0; k < m->occ_count; ++k)
                if (m->occs[k].role == CXPD_REF_STORE && colon == from + 1) {
                    m->occs[k].flags |= OCC_ANNOTATED;
                    if (colon + 1 < ae) {
                        m->occs[k].ann.off = w->v[colon + 1].off;
                        m->occs[k].ann.len = w->v[ae - 1].off + w->v[ae - 1].len - m->occs[k].ann.off;
                    }
                }
            walk_expr(w, colon + 1, ae, sc, MODE_LOAD, stmt_off);
            if (eq < to) walk_expr(w, eq + 1, to, sc, MODE_LOAD, stmt_off);
            return;
        }
        if (eq < to) {
            size_t a = from, value_start, segments = 0;
            /* targets: every segment before the last '=' */
            size_t last = eq, next;
            while ((next = find_depth0(w, last + 1, to, stop_assign)) < to) last = next;
            value_start = last + 1;
            while (a < value_start) {
                size_t e = find_depth0(w, a, value_start, stop_assign);
                size_t o0 = m->occ_count;
                walk_targets(w, a, e, sc, MODE_STORE, stmt_off);
                ++segments;
                if (e == a + 1 && m->occ_count == o0 + 1 && m->occs[o0].role == CXPD_REF_STORE) m->occs[o0].flags |= OCC_SIMPLE;
                a = e + 1;
            }
            walk_expr(w, value_start, to, sc, MODE_LOAD, stmt_off);
            (void)segments;
            return;
        }
    }
    walk_expr(w, from, to, sc, MODE_LOAD, stmt_off);
}

static void parse_simple(walker *w, size_t from, size_t to, size_t sc)
{
    size_t a = from;
    while (a < to) {
        size_t e = find_depth0(w, a, to, stop_semicolon);
        parse_small(w, a, e, sc);
        a = e + 1;
    }
}

static int compound_keyword(const walker *w, size_t i)
{
    static const char *const kws[] = {"if", "elif", "else", "while", "for", "try", "except", "finally", "with", "def", "class", "async", NULL};
    size_t k;
    for (k = 0; kws[k]; ++k)
        if (name_is(w, i, kws[k])) return 1;
    return 0;
}

static void parse_block(walker *w, size_t *pos, size_t sc, int until_dedent);

/* header's ':' at depth 0 of a compound statement */
static size_t header_colon(const walker *w, size_t from, size_t to)
{
    return find_depth0(w, from, to, stop_colon);
}

/* Body after the header colon: a block (NEWLINE INDENT ... DEDENT) or the
 * rest of the line. */
static void parse_body(walker *w, size_t *pos, size_t colon, size_t line_end, size_t sc)
{
    if (colon + 1 < line_end) {
        parse_simple(w, colon + 1, line_end, sc);
        *pos = line_end + 1;
        return;
    }
    *pos = line_end + 1;
    if (*pos < w->n && w->v[*pos].type == TK_INDENT) {
        ++*pos;
        parse_block(w, pos, sc, 1);
    }
}

static void parse_def(walker *w, size_t *pos, size_t from, size_t line_end, size_t sc, int decorated)
{
    model *m = w->m;
    size_t i = from, name_tok, fn, open, close, colon;
    int is_async = 0;
    if (name_is(w, i, "async")) {
        is_async = 1;
        ++i;
    }
    ++i; /* def */
    name_tok = i;
    if (name_tok >= line_end || w->v[name_tok].type != TK_NAME) {
        parse_simple(w, from, line_end, sc);
        *pos = line_end + 1;
        return;
    }
    {
        size_t o = add_occ(m, w->v[name_tok].off, w->v[name_tok].len, CXPD_REF_DEFINITION, B_DEF, sc, 0);
        char name[512];
        snprintf(name, sizeof(name), "%.*s", (int)w->v[name_tok].len, m->src + w->v[name_tok].off);
        fn = new_scope(m, SC_FUNCTION, sc, name, o);
        if (m->failed) return;
    }
    m->scopes[fn].async = is_async;
    m->scopes[fn].decorated = decorated;
    i = name_tok + 1;
    if (op_is(w, i, "[")) {
        /* PEP 695 type parameters, bound in the function */
        size_t tc = match_close(w, i, line_end), a = i + 1;
        while (a < tc) {
            size_t e = find_depth0(w, a, tc, stop_comma), k = a;
            while (k < e && (op_is(w, k, "*") || op_is(w, k, "**"))) ++k;
            if (k < e && w->v[k].type == TK_NAME) (void)add_occ(m, w->v[k].off, w->v[k].len, CXPD_REF_DEFINITION, B_TYPEPARAM, fn, 0);
            if (k + 1 < e) walk_expr(w, k + 2, e, fn, MODE_LOAD, w->v[a].off);
            a = e + 1;
        }
        i = tc + 1;
    }
    open = i;
    if (!op_is(w, open, "(")) {
        parse_simple(w, from, line_end, sc);
        *pos = line_end + 1;
        return;
    }
    close = match_close(w, open, line_end);
    m->scopes[fn].has_sig = 1;
    m->scopes[fn].sig.off = w->v[open].off + 1;
    m->scopes[fn].sig.len = (close < line_end ? w->v[close].off : w->v[open].off + 1) - m->scopes[fn].sig.off;
    m->scopes[fn].rparen_end = close < line_end ? w->v[close].off + 1 : NONE;
    parse_params(w, open + 1, close, fn, sc, 0);
    colon = header_colon(w, close + 1, line_end);
    if (op_is(w, close + 1, "->")) {
        m->scopes[fn].ret_arrow_off = w->v[close + 1].off;
        if (close + 2 < colon) {
            m->scopes[fn].ret.off = w->v[close + 2].off;
            m->scopes[fn].ret.len = w->v[colon - 1].off + w->v[colon - 1].len - m->scopes[fn].ret.off;
            walk_expr(w, close + 2, colon, sc, MODE_LOAD, w->v[from].off);
        }
    }
    m->scopes[fn].header_colon_off = colon < line_end ? w->v[colon].off : NONE;
    parse_body(w, pos, colon, line_end, fn);
}

static void parse_class(walker *w, size_t *pos, size_t from, size_t line_end, size_t sc, int decorated)
{
    model *m = w->m;
    size_t name_tok = from + 1, cs, i, colon;
    if (name_tok >= line_end || w->v[name_tok].type != TK_NAME) {
        parse_simple(w, from, line_end, sc);
        *pos = line_end + 1;
        return;
    }
    {
        size_t o = add_occ(m, w->v[name_tok].off, w->v[name_tok].len, CXPD_REF_DEFINITION, B_CLASS, sc, 0);
        char name[512];
        snprintf(name, sizeof(name), "%.*s", (int)w->v[name_tok].len, m->src + w->v[name_tok].off);
        cs = new_scope(m, SC_CLASS, sc, name, o);
        if (m->failed) return;
    }
    m->scopes[cs].decorated = decorated;
    i = name_tok + 1;
    if (op_is(w, i, "[")) {
        size_t tc = match_close(w, i, line_end), a = i + 1;
        while (a < tc) {
            size_t e = find_depth0(w, a, tc, stop_comma), k = a;
            while (k < e && (op_is(w, k, "*") || op_is(w, k, "**"))) ++k;
            if (k < e && w->v[k].type == TK_NAME) (void)add_occ(m, w->v[k].off, w->v[k].len, CXPD_REF_DEFINITION, B_TYPEPARAM, cs, 0);
            a = e + 1;
        }
        i = tc + 1;
    }
    colon = header_colon(w, i, line_end);
    if (op_is(w, i, "(")) {
        /* bases and keywords (metaclass=...) in the enclosing scope */
        size_t close = match_close(w, i, colon), a = i + 1;
        while (a < close) {
            size_t e = find_depth0(w, a, close, stop_comma);
            if (a + 1 < e && w->v[a].type == TK_NAME && op_is(w, a + 1, "=")) walk_expr(w, a + 2, e, sc, MODE_LOAD, w->v[from].off);
            else walk_expr(w, a, e, sc, MODE_LOAD, w->v[from].off);
            a = e + 1;
        }
    }
    parse_body(w, pos, colon, line_end, cs);
}

/* One statement starting at *pos (a logical line, and its body). */
static void parse_statement(walker *w, size_t *pos, size_t sc, int *decorated)
{
    model *m = w->m;
    size_t from = *pos, line_end = from;
    while (line_end < w->n && w->v[line_end].type != TK_NEWLINE && w->v[line_end].type != TK_END) ++line_end;
    if (op_is(w, from, "@")) {
        walk_expr(w, from + 1, line_end, sc, MODE_LOAD, w->v[from].off);
        *decorated = 1;
        *pos = line_end + 1;
        return;
    }
    if (name_is(w, from, "def") || (name_is(w, from, "async") && name_is(w, from + 1, "def"))) {
        parse_def(w, pos, from, line_end, sc, *decorated);
        *decorated = 0;
        return;
    }
    if (name_is(w, from, "class")) {
        parse_class(w, pos, from, line_end, sc, *decorated);
        *decorated = 0;
        return;
    }
    *decorated = 0;
    /* match / case (soft keywords): a header ending in ':' */
    if ((name_is(w, from, "match") || name_is(w, from, "case")) && from + 1 < line_end && !op_is(w, from + 1, "=") && !op_is(w, from + 1, ".") &&
        !op_is(w, from + 1, ":") && !is_augop(w, from + 1)) {
        size_t colon = header_colon(w, from + 1, line_end);
        if (colon < line_end && (colon + 1 == line_end || name_is(w, from, "case"))) {
            if (name_is(w, from, "match")) walk_expr(w, from + 1, colon, sc, MODE_LOAD, w->v[from].off);
            else {
                size_t guard = from + 1;
                while (guard < colon && !name_is(w, guard, "if")) {
                    if (is_opener(w, guard)) guard = match_close(w, guard, colon);
                    ++guard;
                }
                walk_pattern(w, from + 1, guard < colon ? guard : colon, sc, w->v[from].off);
                if (guard < colon) walk_expr(w, guard + 1, colon, sc, MODE_LOAD, w->v[from].off);
            }
            parse_body(w, pos, colon, line_end, sc);
            return;
        }
    }
    if (compound_keyword(w, from)) {
        size_t k = from, colon;
        if (name_is(w, k, "async")) ++k;
        colon = header_colon(w, k + 1, line_end);
        if (name_is(w, k, "for")) {
            size_t in = find_depth0(w, k + 1, colon, stop_in);
            walk_targets(w, k + 1, in, sc, MODE_STORE, w->v[from].off);
            if (in < colon) walk_expr(w, in + 1, colon, sc, MODE_LOAD, w->v[from].off);
        } else if (name_is(w, k, "with")) {
            size_t a = k + 1, end = colon;
            if (op_is(w, a, "(") && match_close(w, a, colon) == colon - 1 && find_depth0(w, a + 1, colon - 1, stop_as) < colon - 1) {
                ++a;
                --end;
            }
            while (a < end) {
                size_t e = find_depth0(w, a, end, stop_comma), as = find_depth0(w, a, e, stop_as);
                walk_expr(w, a, as, sc, MODE_LOAD, w->v[from].off);
                if (as < e) walk_targets(w, as + 1, e, sc, MODE_STORE, w->v[from].off);
                a = e + 1;
            }
        } else if (name_is(w, k, "except")) {
            size_t a = k + 1, as;
            if (op_is(w, a, "*")) ++a;
            as = find_depth0(w, a, colon, stop_as);
            if (as < colon) {
                walk_expr(w, a, as, sc, MODE_LOAD, w->v[from].off);
                walk_targets(w, as + 1, colon, sc, MODE_STORE, w->v[from].off);
            } else if (m->py2) {
                size_t comma = find_depth0(w, a, colon, stop_comma);
                walk_expr(w, a, comma, sc, MODE_LOAD, w->v[from].off);
                if (comma < colon) walk_targets(w, comma + 1, colon, sc, MODE_STORE, w->v[from].off);
            } else
                walk_expr(w, a, colon, sc, MODE_LOAD, w->v[from].off);
        } else
            walk_expr(w, k + 1, colon, sc, MODE_LOAD, w->v[from].off);
        parse_body(w, pos, colon, line_end, sc);
        return;
    }
    parse_simple(w, from, line_end, sc);
    *pos = line_end + 1;
}

static void parse_block(walker *w, size_t *pos, size_t sc, int until_dedent)
{
    int decorated = 0;
    while (*pos < w->n && !w->m->failed) {
        int type = w->v[*pos].type;
        if (type == TK_END) return;
        if (type == TK_DEDENT) {
            ++*pos;
            if (until_dedent) return;
            continue;
        }
        if (type == TK_NEWLINE || type == TK_INDENT) {
            /* a stray INDENT (continuation of an unusual layout): nested block in the same scope */
            ++*pos;
            if (type == TK_INDENT) parse_block(w, pos, sc, 1);
            continue;
        }
        parse_statement(w, pos, sc, &decorated);
    }
}

/* ============================================================== resolver */


static size_t scope_binding(const model *m, size_t sc, const char *name, size_t len)
{
    const scope *s = &m->scopes[sc];
    size_t i;
    for (i = 0; i < s->bound_count; ++i) {
        const ielem *e = &m->elems[s->bound[i]];
        if (strlen(e->orig_s) == len && !memcmp(e->orig_s, name, len) && e->bind_scope == sc) return s->bound[i];
    }
    return NONE;
}

static int scope_declares(const model *m, size_t sc, const char *name, size_t len, int *global)
{
    const scope *s = &m->scopes[sc];
    size_t i;
    for (i = 0; i < s->decl_count; ++i)
        if (s->decls[i].len == len && !memcmp(m->src + s->decls[i].off, name, len)) {
            *global = s->decls[i].global;
            return 1;
        }
    return 0;
}

static int list_has(char **list, size_t count, const char *name, size_t len)
{
    size_t i;
    for (i = 0; i < count; ++i)
        if (strlen(list[i]) == len && !memcmp(list[i], name, len)) return 1;
    return 0;
}

static int is_function_like(int kind)
{
    return kind == SC_FUNCTION || kind == SC_LAMBDA || kind == SC_COMP;
}

static size_t new_elem(model *m, cxpd_elem_kind kind, const char *name, size_t len, size_t bind_scope, size_t first_occ, int how)
{
    ielem e;
    memset(&e, 0, sizeof(e));
    e.pub.kind = kind;
    e.pub.parent = NONE;
    e.pub.definition = NONE;
    e.pub.code = NONE;
    e.name_s = dup_n(name, len);
    e.orig_s = dup_n(name, len);
    e.bind_scope = bind_scope;
    e.own_scope = NONE;
    e.first_occ = first_occ;
    e.how = how;
    if (!e.name_s || !e.orig_s) {
        free(e.name_s);
        free(e.orig_s);
        m->failed = 1;
        return NONE;
    }
    PUSH(m->elems, m->elem_count, m->elem_cap, e, m->failed = 1; free(e.name_s); free(e.orig_s); return NONE);
    if (bind_scope != NONE) {
        scope *s = &m->scopes[bind_scope];
        void *g = grow(s->bound, &s->bound_cap, s->bound_count + 1, sizeof(size_t));
        if (!g) {
            m->failed = 1;
            return NONE;
        }
        s->bound = g;
        s->bound[s->bound_count++] = m->elem_count - 1;
        m->elems[m->elem_count - 1].pub.parent = m->scopes[bind_scope].elem;
    }
    return m->elem_count - 1;
}

static cxpd_elem_kind variable_kind(const model *m, size_t sc, int how)
{
    if (how == B_IMPORT) return CXPD_ELEM_IMPORT;
    if (how == B_PARAM) return CXPD_ELEM_PARAMETER;
    if (how == B_TYPEPARAM) return CXPD_ELEM_TYPE_PARAMETER;
    if (how == B_DEF) return CXPD_ELEM_FUNCTION;
    if (how == B_CLASS) return CXPD_ELEM_CLASS;
    switch (m->scopes[sc].kind) {
        case SC_MODULE: return CXPD_ELEM_GLOBAL;
        case SC_CLASS: return CXPD_ELEM_CLASS_ATTRIBUTE;
        default: return CXPD_ELEM_LOCAL;
    }
}

static size_t module_synthetic(model *m, const char *name, size_t len, int builtin)
{
    size_t e = scope_binding(m, 0, name, len);
    if (e != NONE) return e;
    return new_elem(m, builtin ? CXPD_ELEM_BUILTIN : CXPD_ELEM_UNRESOLVED, name, len, 0, NONE, B_NONE);
}

/* element a name in scope sc refers to (binding sc's own bindings first) */
static size_t resolve_name(model *m, size_t sc, const char *name, size_t len, int *crossed)
{
    size_t s = sc, e;
    int global = 0;
    *crossed = 0;
    if (scope_declares(m, sc, name, len, &global)) {
        if (global) {
            e = scope_binding(m, 0, name, len);
            if (e == NONE) e = new_elem(m, CXPD_ELEM_GLOBAL, name, len, 0, NONE, B_ASSIGN);
            *crossed = sc != 0;
            return e;
        }
        for (s = m->scopes[sc].parent; s != NONE; s = m->scopes[s].parent) {
            if (m->scopes[s].kind == SC_CLASS) continue;
            if (m->scopes[s].kind == SC_MODULE) break;
            if ((e = scope_binding(m, s, name, len)) != NONE) {
                *crossed = 1;
                return e;
            }
        }
        return module_synthetic(m, name, len, 0);
    }
    e = scope_binding(m, sc, name, len);
    if (e != NONE) return e;
    if (m->scopes[sc].facts != NONE && is_function_like(m->scopes[sc].kind)) {
        const cxpd_facts *f = &m->facts[m->scopes[sc].facts];
        if (list_has(f->locals, f->local_count, name, len) || list_has(f->cells, f->cell_count, name, len)) {
            e = new_elem(m, CXPD_ELEM_LOCAL, name, len, sc, NONE, B_ASSIGN);
            if (e != NONE) m->elems[e].pub.flags |= CXPD_ELEM_F_BYTECODE;
            return e;
        }
    }
    for (s = m->scopes[sc].parent; s != NONE; s = m->scopes[s].parent) {
        if (m->scopes[s].kind == SC_CLASS) continue;
        if (m->scopes[s].kind == SC_MODULE) {
            e = scope_binding(m, s, name, len);
            if (e != NONE) {
                *crossed = 1;
                return e;
            }
            break;
        }
        {
            int g2 = 0;
            if (scope_declares(m, s, name, len, &g2)) {
                /* a nested scope sees the declaration's target */
                *crossed = 1;
                return resolve_name(m, s, name, len, crossed);
            }
        }
        if ((e = scope_binding(m, s, name, len)) != NONE) {
            *crossed = 1;
            return e;
        }
    }
    *crossed = sc != 0;
    return module_synthetic(m, name, len, is_builtin(name, len));
}

static int add_ref(model *m, size_t e, const occ *o)
{
    ielem *el = &m->elems[e];
    cxpd_elem_ref r;
    void *g;
    memset(&r, 0, sizeof(r));
    r.offset = o->off;
    r.length = o->len;
    line_col(m, o->off, &r.line, &r.column);
    r.role = (cxpd_ref_role)o->role;
    r.scope = m->scopes[o->scope].elem;
    g = grow(el->refs, &el->ref_cap, el->pub.ref_count + 1, sizeof(cxpd_elem_ref));
    if (!g) return 0;
    el->refs = g;
    g = grow(el->meta, &el->meta_cap, el->pub.ref_count + 1, sizeof(*el->meta));
    if (!g) return 0;
    el->meta = g;
    el->meta[el->pub.ref_count].flags = o->flags;
    el->meta[el->pub.ref_count].scope = o->scope;
    el->refs[el->pub.ref_count++] = r;
    return 1;
}

static int cmp_occ(const void *a, const void *b)
{
    const occ *x = (const occ *)a, *y = (const occ *)b;
    if (x->off != y->off) return x->off < y->off ? -1 : 1;
    /* a definition before other roles at the same place */
    return (int)x->role - (int)y->role;
}

/* --------------------------------------------------------------- GUIDs */

static uint64_t fnv(const char *data, size_t size, uint64_t h, uint64_t prime)
{
    size_t i;
    for (i = 0; i < size; ++i) {
        h ^= (unsigned char)data[i];
        h *= prime;
    }
    return h;
}

static void make_guid(const char *key, size_t size, char *out)
{
    uint64_t a = fnv(key, size, 0xcbf29ce484222325ull, 0x100000001b3ull);
    uint64_t b = fnv(key, size, 0x84222325cbf29ce4ull ^ (uint64_t)size, 0x00000100000001B3ull * 31u + 2u);
    a ^= a >> 29;
    b ^= b >> 31;
    a *= 0xbf58476d1ce4e5b9ull;
    b *= 0x94d049bb133111ebull;
    a ^= a >> 32;
    b ^= b >> 29;
    snprintf(out, CXPD_GUID_SIZE, "%08x-%04x-8%03x-%04x-%012llx", (unsigned)(a >> 32), (unsigned)((a >> 16) & 0xFFFF), (unsigned)(a & 0xFFF),
             (unsigned)(0x8000 | ((b >> 48) & 0x3FFF)), (unsigned long long)(b & 0xFFFFFFFFFFFFull));
}

/* ============================================================== building */

static void model_free(model *m)
{
    size_t i;
    if (!m) return;
    free(m->line_starts);
    free(m->toks.v);
    free(m->sub.v);
    free(m->comments);
    free(m->attrs);
    for (i = 0; i < m->scope_count; ++i) {
        free(m->scopes[i].name);
        free(m->scopes[i].params);
        free(m->scopes[i].decls);
        free(m->scopes[i].bound);
    }
    free(m->scopes);
    free(m->occs);
    for (i = 0; i < m->elem_count; ++i) {
        ielem *e = &m->elems[i];
        free(e->name_s);
        free(e->orig_s);
        free(e->path_s);
        free(e->type_s);
        free(e->default_s);
        free(e->refs);
        free(e->meta);
    }
    free(m->elems);
    free(m->index);
    free(m->code_lines);
    free(m->fallback_lines);
    cxpd__facts_free(m->facts, m->fact_count);
    free(m);
}

void cxpd__model_free(void *model_pointer)
{
    model_free((model *)model_pointer);
}

long cxpd__model_code_line(const void *model_pointer, size_t code)
{
    const model *m = (const model *)model_pointer;
    if (!m || code >= m->code_count) return -2;
    return m->code_lines[code];
}

/* qualified name of a scope from original names, as CPython builds it */
static void scope_qualname(const model *m, size_t sc, char *out, size_t size)
{
    char parent[2048] = "";
    size_t p = m->scopes[sc].parent;
    if (sc == 0) {
        snprintf(out, size, "<module>");
        return;
    }
    if (p != NONE && p != 0) {
        scope_qualname(m, p, parent, sizeof(parent));
        if (is_function_like(m->scopes[p].kind)) snprintf(out, size, "%s.<locals>.%s", parent, m->scopes[sc].name);
        else snprintf(out, size, "%s.%s", parent, m->scopes[sc].name);
    } else
        snprintf(out, size, "%s", m->scopes[sc].name);
}

static void match_facts(model *m, const model *previous)
{
    size_t sc, f;
    unsigned char *used;
    if (!m->fact_count) return;
    if (previous && previous->scope_count == m->scope_count) {
        /* an edit that kept every scope: keep the previous match (names may have changed) */
        for (sc = 0; sc < m->scope_count && m->scopes[sc].kind == previous->scopes[sc].kind; ++sc) {
        }
        if (sc == m->scope_count) {
            for (sc = 0; sc < m->scope_count; ++sc) m->scopes[sc].facts = previous->scopes[sc].facts;
            return;
        }
    }
    used = (unsigned char *)calloc(m->fact_count, 1);
    if (!used) return;
    m->scopes[0].facts = 0;
    used[0] = 1;
    for (sc = 1; sc < m->scope_count; ++sc) {
        char q[4096];
        const char *leaf = m->scopes[sc].name;
        scope_qualname(m, sc, q, sizeof(q));
        for (f = 1; f < m->fact_count; ++f) {
            const char *fq = m->facts[f].qualname ? m->facts[f].qualname : "";
            if (used[f]) continue;
            if (!strcmp(fq, q)) break;
        }
        if (f == m->fact_count) {
            /* before 3.11 qualnames are rebuilt; fall back to the leaf name under the same parent */
            size_t parent_code = m->scopes[m->scopes[sc].parent].facts;
            for (f = 1; f < m->fact_count; ++f) {
                const char *fq = m->facts[f].qualname ? m->facts[f].qualname : "", *dot = strrchr(fq, '.');
                if (used[f]) continue;
                if (strcmp(dot ? dot + 1 : fq, leaf)) continue;
                if (parent_code != NONE && f <= parent_code) continue;
                break;
            }
        }
        if (f < m->fact_count) {
            used[f] = 1;
            m->scopes[sc].facts = f;
        }
    }
    free(used);
}

static int build_paths(model *m)
{
    size_t i;
    for (i = 0; i < m->elem_count; ++i) {
        ielem *e = &m->elems[i];
        char buf[4096];
        const char *leaf = e->name_s;
        char anon[64];
        if (e->pub.kind == CXPD_ELEM_LAMBDA || e->pub.kind == CXPD_ELEM_COMPREHENSION) {
            const scope *s = &m->scopes[e->own_scope];
            snprintf(anon, sizeof(anon), "%s#%zu", s->name, s->ordinal + 1);
            /* "<lambda>#1" -> "<lambda#1>" */
            if (s->name[0] == '<') snprintf(anon, sizeof(anon), "%.*s#%zu>", (int)strlen(s->name) - 1, s->name, s->ordinal + 1);
            leaf = anon;
        }
        if (i == 0) snprintf(buf, sizeof(buf), "<module>");
        else if (e->pub.parent == NONE || e->pub.parent == 0) snprintf(buf, sizeof(buf), "%s", leaf);
        else snprintf(buf, sizeof(buf), "%s.%s", m->elems[e->pub.parent].path_s, leaf);
        free(e->path_s);
        e->path_s = dup_s(buf);
        if (!e->path_s) return 0;
    }
    return 1;
}

typedef struct carry {
    const model *previous;
    const char *renamed_guid; /* this element now has the name renamed_to */
    const char *renamed_to;
} carry;

static int assign_guids(model *m, const carry *c)
{
    size_t i, k;
    for (i = 0; i < m->elem_count; ++i) {
        ielem *e = &m->elems[i];
        const char *parent_guid = e->pub.parent != NONE ? m->elems[e->pub.parent].pub.guid : "";
        int anon = e->pub.kind == CXPD_ELEM_LAMBDA || e->pub.kind == CXPD_ELEM_COMPREHENSION || i == 0;
        size_t ordinal = anon && e->own_scope != NONE ? m->scopes[e->own_scope].ordinal : 0;
        int found = 0;
        if (c && c->previous) {
            const model *p = c->previous;
            for (k = 0; k < p->elem_count && !found; ++k) {
                const ielem *o = &p->elems[k];
                const char *o_parent = o->pub.parent != NONE ? p->elems[o->pub.parent].pub.guid : "";
                const char *o_name = c->renamed_guid && !strcmp(o->pub.guid, c->renamed_guid) ? c->renamed_to : o->name_s;
                int o_anon = o->pub.kind == CXPD_ELEM_LAMBDA || o->pub.kind == CXPD_ELEM_COMPREHENSION || k == 0;
                if (strcmp(o_parent, parent_guid) || o_anon != anon) continue;
                if (anon) {
                    if (o->pub.kind != e->pub.kind || strcmp(o->name_s, e->name_s)) continue;
                    if ((o->own_scope != NONE ? p->scopes[o->own_scope].ordinal : 0) != ordinal) continue;
                } else if (strcmp(o_name, e->name_s))
                    continue;
                memcpy(e->pub.guid, o->pub.guid, CXPD_GUID_SIZE);
                free(e->orig_s);
                e->orig_s = dup_s(o->orig_s);
                if (!e->orig_s) return 0;
                found = 1;
            }
        }
        if (!found) {
            char key[4096];
            int n = snprintf(key, sizeof(key), "%s\x1f%s\x1f%s\x1f%s\x1f%zu", m->unit_key, parent_guid, anon ? cxpd_elem_kind_name(e->pub.kind) : "name",
                             e->orig_s, ordinal);
            make_guid(key, n > 0 ? (size_t)(n < (int)sizeof(key) ? n : (int)sizeof(key) - 1) : 0, e->pub.guid);
        }
        /* a duplicate GUID (identical scope chains) gets a suffix ordinal */
        for (k = 0; k < i; ++k)
            if (!strcmp(m->elems[k].pub.guid, e->pub.guid)) {
                char key[4096];
                int n = snprintf(key, sizeof(key), "%s\x1f%zu", e->pub.guid, i);
                make_guid(key, n > 0 ? (size_t)n : 0, e->pub.guid);
                k = (size_t)-1;
            }
    }
    return 1;
}

static int cmp_index(const void *a, const void *b)
{
    const ref_index *x = (const ref_index *)a, *y = (const ref_index *)b;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void scan_fallbacks(model *m)
{
    size_t c;
    for (c = 0; c < m->comment_count; ++c) {
        const comment *cm = &m->comments[c];
        uint32_t line, col, last;
        size_t indent, l;
        if (cm->len < 10 || memcmp(m->src + cm->off, "# FALLBACK", 10)) continue;
        line_col(m, cm->off, &line, &col);
        indent = col;
        last = line;
        for (l = line; l < m->line_count; ++l) {
            size_t ls = m->line_starts[l], le = l + 1 < m->line_count ? m->line_starts[l + 1] - 1 : m->size, k = ls;
            while (k < le && (m->src[k] == ' ' || m->src[k] == '\t')) ++k;
            if (k == le) continue;
            if (k - ls > indent || m->src[k] == '#' || (le - k >= 3 && !memcmp(m->src + k, "...", 3)) || (le - k >= 9 && !memcmp(m->src + k, "if False:", 9))) {
                last = (uint32_t)l + 1;
                continue;
            }
            break;
        }
        {
            span r = {line, last};
            PUSH(m->fallback_lines, m->fallback_count, m->fallback_cap, r, return);
        }
    }
}

static int in_fallback(const model *m, uint32_t line)
{
    size_t i;
    for (i = 0; i < m->fallback_count; ++i)
        if (line >= m->fallback_lines[i].off && line <= m->fallback_lines[i].len) return 1;
    return 0;
}

static model *build_model(const char *src, size_t size, uint32_t release, const char *unit_key, cxpd_facts *facts, size_t fact_count, const carry *c,
                          char *error, size_t error_size)
{
    model *m = (model *)calloc(1, sizeof(model));
    walker w;
    size_t i, pos = 0;
    if (!m) {
        cxpd__facts_free(facts, fact_count);
        snprintf(error, error_size, "out of memory");
        return NULL;
    }
    m->src = src;
    m->size = size;
    m->release = release;
    m->py2 = release && release < XXBYTE_PYTHON_MODE(3, 0);
    m->facts = facts;
    m->fact_count = fact_count;
    snprintf(m->unit_key, sizeof(m->unit_key), "%s", unit_key ? unit_key : "");
    /* line starts */
    PUSH(m->line_starts, m->line_count, m->line_cap, (size_t)0, goto oom);
    for (i = 0; i < size; ++i)
        if (src[i] == '\n') PUSH(m->line_starts, m->line_count, m->line_cap, i + 1, goto oom);
    if (!tokenize(m, 0, size, 1, &m->toks)) goto oom;
    /* scopes and occurrences */
    (void)new_scope(m, SC_MODULE, NONE, "<module>", NONE);
    if (m->failed) goto oom;
    w.m = m;
    w.v = m->toks.v;
    w.n = m->toks.n;
    w.sub = 0;
    parse_block(&w, &pos, 0, 0);
    if (m->failed) goto oom;
    match_facts(m, c ? c->previous : NULL);
    /* module element */
    if (new_elem(m, CXPD_ELEM_MODULE, "<module>", 8, NONE, NONE, B_NONE) == NONE) goto oom;
    m->elems[0].own_scope = 0;
    m->elems[0].pub.code = m->fact_count ? 0 : NONE;
    m->scopes[0].elem = 0;
    /* occurrences in text order; scopes find their opening occurrence again */
    qsort(m->occs, m->occ_count, sizeof(occ), cmp_occ);
    for (i = 0; i < m->occ_count; ++i)
        if (m->occs[i].owner != NONE && m->occs[i].owner < m->scope_count) m->scopes[m->occs[i].owner].def_occ = i;
    {
        /* scope elements, parents first (a scope is created before its children) */
        size_t sc;
        for (sc = 1; sc < m->scope_count && !m->failed; ++sc) {
            scope *s = &m->scopes[sc];
            occ *o;
            size_t e;
            int global = 0;
            if (s->def_occ == NONE) continue;
            o = &m->occs[s->def_occ];
            if (s->kind == SC_LAMBDA || s->kind == SC_COMP) {
                e = new_elem(m, s->kind == SC_LAMBDA ? CXPD_ELEM_LAMBDA : CXPD_ELEM_COMPREHENSION, s->name, strlen(s->name), NONE, s->def_occ, B_ANON);
                if (e == NONE) goto oom;
                s = &m->scopes[sc];
                m->elems[e].pub.parent = m->scopes[s->parent].elem;
                m->elems[e].own_scope = sc;
                m->elems[e].anon_kind = s->kind;
            } else {
                const char *name = m->src + o->off;
                if (scope_declares(m, o->scope, name, o->len, &global)) {
                    int crossed;
                    e = resolve_name(m, o->scope, name, o->len, &crossed);
                    if (e != NONE) m->elems[e].pub.flags |= CXPD_ELEM_F_DECLARED;
                } else
                    e = scope_binding(m, o->scope, name, o->len);
                if (e == NONE) {
                    e = new_elem(m, s->kind == SC_FUNCTION ? CXPD_ELEM_FUNCTION : CXPD_ELEM_CLASS, name, o->len, o->scope, s->def_occ, o->how);
                    if (e == NONE) goto oom;
                } else if (m->elems[e].own_scope != NONE)
                    m->elems[e].pub.flags |= CXPD_ELEM_F_REDEFINED;
                else
                    m->elems[e].pub.kind = s->kind == SC_FUNCTION ? CXPD_ELEM_FUNCTION : CXPD_ELEM_CLASS;
                s = &m->scopes[sc];
                if (m->elems[e].own_scope == NONE) m->elems[e].own_scope = sc;
            }
            s->elem = e;
            o = &m->occs[s->def_occ];
            o->elem = e;
            if (!add_ref(m, e, o)) goto oom;
        }
    }
    {
        /* Pass A: the other bindings, in text order */
        for (i = 0; i < m->occ_count && !m->failed; ++i) {
            occ *o = &m->occs[i];
            const char *name = m->src + o->off;
            size_t e = NONE;
            int global = 0;
            if (o->owner != NONE || o->how == B_ANON) continue;
            if (o->role == CXPD_REF_DEFINITION || o->role == CXPD_REF_STORE || o->role == CXPD_REF_IMPORT || o->role == CXPD_REF_DELETE) {
                if (scope_declares(m, o->scope, name, o->len, &global)) {
                    int crossed;
                    e = resolve_name(m, o->scope, name, o->len, &crossed);
                    if (e != NONE) m->elems[e].pub.flags |= CXPD_ELEM_F_DECLARED;
                } else {
                    e = scope_binding(m, o->scope, name, o->len);
                    if (e == NONE) {
                        e = new_elem(m, variable_kind(m, o->scope, o->how ? o->how : B_ASSIGN), name, o->len, o->scope, i, o->how);
                        if (e == NONE) goto oom;
                    } else if (o->how == B_PARAM && m->elems[e].pub.kind == CXPD_ELEM_LOCAL)
                        m->elems[e].pub.kind = CXPD_ELEM_PARAMETER;
                }
                m->occs[i].elem = e;
            }
        }
        /* Pass B: every other occurrence resolves (bindings get their refs here, in text order) */
        for (i = 0; i < m->occ_count && !m->failed; ++i) {
            occ *o = &m->occs[i];
            int crossed = 0;
            if (o->owner != NONE || o->how == B_ANON) continue;
            if (o->role == CXPD_REF_KEYWORD) continue;
            if (o->elem == NONE) o->elem = resolve_name(m, o->scope, m->src + o->off, o->len, &crossed);
            else if (m->elems[o->elem].bind_scope != o->scope) crossed = 1;
            if (o->elem == NONE) goto oom;
            if (crossed && m->elems[o->elem].bind_scope != 0 && is_function_like(m->scopes[m->elems[o->elem].bind_scope].kind))
                m->elems[o->elem].pub.flags |= CXPD_ELEM_F_CELL;
            if (!add_ref(m, o->elem, o)) goto oom;
        }
        /* Pass C: keyword arguments of direct calls go to the callee's parameter */
        for (i = 0; i < m->occ_count && !m->failed; ++i) {
            occ *o = &m->occs[i];
            size_t callee_elem = NONE, k;
            if (o->role != CXPD_REF_KEYWORD) continue;
            /* the callee: nearest preceding OCC_CALL load whose "(" encloses o */
            for (k = i; k-- > 0;) {
                occ *c2 = &m->occs[k];
                if (!(c2->flags & OCC_CALL) || c2->role != CXPD_REF_LOAD || c2->call_open == NONE) continue;
                {
                    walker cw;
                    size_t close;
                    cw.m = m;
                    cw.v = m->toks.v;
                    cw.n = m->toks.n;
                    cw.sub = 0;
                    close = match_close(&cw, c2->call_open, m->toks.n);
                    if (close < m->toks.n && m->toks.v[close].off > o->off) {
                        /* o's enclosing call: depth must be exactly one */
                        int depth = 0;
                        size_t t;
                        for (t = c2->call_open + 1; t < close && m->toks.v[t].off < o->off; ++t) {
                            if (is_opener(&cw, t)) ++depth;
                            else if (is_closer(&cw, t)) --depth;
                        }
                        if (depth == 0) callee_elem = c2->elem;
                        break;
                    }
                }
            }
            if (callee_elem != NONE && m->elems[callee_elem].pub.kind == CXPD_ELEM_FUNCTION && m->elems[callee_elem].own_scope != NONE) {
                size_t fn = m->elems[callee_elem].own_scope, p;
                for (p = 0; p < m->scopes[fn].param_count; ++p) {
                    const param *pp = &m->scopes[fn].params[p];
                    if ((pp->kind == P_NORMAL) && !pp->posonly && pp->name.len == o->len && !memcmp(m->src + pp->name.off, m->src + o->off, o->len)) {
                        size_t pe = scope_binding(m, fn, m->src + o->off, o->len);
                        if (pe != NONE) {
                            o->elem = pe;
                            if (!add_ref(m, pe, o)) goto oom;
                        }
                        break;
                    }
                }
            }
        }
    }
    if (m->failed) goto oom;
    /* parameters: flags, types, defaults */
    {
        size_t sc;
        for (sc = 0; sc < m->scope_count; ++sc) {
            scope *s = &m->scopes[sc];
            size_t p;
            for (p = 0; p < s->param_count; ++p) {
                const param *pp = &s->params[p];
                size_t e;
                if (pp->kind == P_SLASH || pp->kind == P_STAR || !pp->name.len) continue;
                e = scope_binding(m, sc, m->src + pp->name.off, pp->name.len);
                if (e == NONE) continue;
                m->elems[e].pub.kind = CXPD_ELEM_PARAMETER;
                if (pp->posonly) m->elems[e].pub.flags |= CXPD_ELEM_F_POSONLY;
                if (pp->kwonly) m->elems[e].pub.flags |= CXPD_ELEM_F_KWONLY;
                if (pp->kind == P_VARARGS) m->elems[e].pub.flags |= CXPD_ELEM_F_VARARGS;
                if (pp->kind == P_VARKW) m->elems[e].pub.flags |= CXPD_ELEM_F_VARKW;
                if (pp->ann.len) {
                    m->elems[e].pub.flags |= CXPD_ELEM_F_ANNOTATED;
                    free(m->elems[e].type_s);
                    m->elems[e].type_s = dup_n(m->src + pp->ann.off, pp->ann.len);
                }
                if (pp->def.len) {
                    m->elems[e].pub.flags |= CXPD_ELEM_F_DEFAULT;
                    free(m->elems[e].default_s);
                    m->elems[e].default_s = dup_n(m->src + pp->def.off, pp->def.len);
                }
            }
            if (s->elem != NONE && (s->kind == SC_FUNCTION || s->kind == SC_CLASS) && m->elems[s->elem].own_scope == sc) {
                ielem *fe = &m->elems[s->elem];
                if (s->async) fe->pub.flags |= CXPD_ELEM_F_ASYNC;
                if (s->decorated) fe->pub.flags |= CXPD_ELEM_F_DECORATED;
                if (s->ret.len) {
                    fe->pub.flags |= CXPD_ELEM_F_ANNOTATED;
                    free(fe->type_s);
                    fe->type_s = dup_n(m->src + s->ret.off, s->ret.len);
                }
                if (s->facts != NONE) fe->pub.code = m->facts[s->facts].code;
            } else if (s->elem != NONE && (s->kind == SC_LAMBDA || s->kind == SC_COMP) && s->facts != NONE)
                m->elems[s->elem].pub.code = m->facts[s->facts].code;
        }
    }
    /* variables: annotation of the first annotated store */
    for (i = 0; i < m->occ_count; ++i) {
        const occ *o = &m->occs[i];
        if (o->role == CXPD_REF_STORE && (o->flags & OCC_ANNOTATED) && o->elem != NONE && !m->elems[o->elem].type_s && o->ann.len) {
            m->elems[o->elem].pub.flags |= CXPD_ELEM_F_ANNOTATED;
            m->elems[o->elem].type_s = dup_n(m->src + o->ann.off, o->ann.len);
        }
    }
    /* definition lines, fallback flags */
    scan_fallbacks(m);
    for (i = 0; i < m->elem_count; ++i) {
        ielem *e = &m->elems[i];
        size_t r, k;
        /* references in text order (insertion sort: nearly sorted already) */
        for (r = 1; r < e->pub.ref_count; ++r) {
            cxpd_elem_ref ref = e->refs[r];
            struct refmeta meta = e->meta[r];
            for (k = r; k > 0 && e->refs[k - 1].offset > ref.offset; --k) {
                e->refs[k] = e->refs[k - 1];
                e->meta[k] = e->meta[k - 1];
            }
            e->refs[k] = ref;
            e->meta[k] = meta;
        }
        e->pub.definition = NONE;
        if (e->own_scope != NONE && m->scopes[e->own_scope].def_occ != NONE) {
            size_t at = m->occs[m->scopes[e->own_scope].def_occ].off;
            for (r = 0; r < e->pub.ref_count; ++r)
                if (e->refs[r].offset == at) {
                    e->pub.definition = r;
                    break;
                }
        }
        for (k = 0; k < 3 && e->pub.definition == NONE; ++k)
            for (r = 0; r < e->pub.ref_count; ++r) {
                cxpd_ref_role role = e->refs[r].role;
                if (k == 0 ? role == CXPD_REF_DEFINITION : k == 1 ? (role == CXPD_REF_STORE || role == CXPD_REF_IMPORT) : role == CXPD_REF_DECLARATION) {
                    e->pub.definition = r;
                    break;
                }
            }
        if (e->pub.definition != NONE) e->pub.line = e->refs[e->pub.definition].line;
        else if (e->pub.ref_count) e->pub.line = e->refs[0].line;
        if (e->pub.line && in_fallback(m, e->pub.line)) e->pub.flags |= CXPD_ELEM_F_FALLBACK;
    }
    /* code object -> definition line */
    if (m->fact_count) {
        m->code_lines = (long *)malloc(m->fact_count * sizeof(long));
        if (!m->code_lines) goto oom;
        m->code_count = m->fact_count;
        for (i = 0; i < m->fact_count; ++i) m->code_lines[i] = -2;
        m->code_lines[0] = 0;
        for (i = 1; i < m->scope_count; ++i) {
            const scope *s = &m->scopes[i];
            if (s->facts == NONE || s->facts >= m->code_count || s->def_occ == NONE) continue;
            if (s->kind == SC_FUNCTION || s->kind == SC_CLASS) {
                uint32_t line, col;
                line_col(m, m->occs[s->def_occ].off, &line, &col);
                m->code_lines[s->facts] = (long)line - 1;
            }
        }
    }
    /* children, names, GUIDs, paths, index */
    for (i = 0; i < m->elem_count; ++i) {
        ielem *e = &m->elems[i];
        e->pub.index = i;
        if (e->own_scope != NONE) e->pub.children = m->scopes[e->own_scope].bound_count;
        if (e->pub.kind == CXPD_ELEM_LAMBDA || e->pub.kind == CXPD_ELEM_COMPREHENSION) {
            /* elements bound in it */
            e->pub.children = m->scopes[e->own_scope].bound_count;
        }
    }
    if (!assign_guids(m, c) || !build_paths(m)) goto oom;
    /* bytecode agreement (original names: the code objects were not edited) */
    for (i = 1; i < m->elem_count; ++i) {
        ielem *e = &m->elems[i];
        size_t sc = e->bind_scope;
        const cxpd_facts *f;
        size_t len = strlen(e->orig_s);
        if (sc == NONE || m->scopes[sc].facts == NONE) continue;
        f = &m->facts[m->scopes[sc].facts];
        if (!f->locals && !f->names && !f->cells) continue;
        if (is_function_like(m->scopes[sc].kind) && m->scopes[sc].kind != SC_COMP) {
            int ok = list_has(f->locals, f->local_count, e->orig_s, len) || list_has(f->cells, f->cell_count, e->orig_s, len);
            if (e->pub.flags & CXPD_ELEM_F_DECLARED) continue;
            if (e->pub.kind == CXPD_ELEM_FUNCTION || e->pub.kind == CXPD_ELEM_CLASS || e->pub.kind == CXPD_ELEM_LOCAL || e->pub.kind == CXPD_ELEM_PARAMETER ||
                e->pub.kind == CXPD_ELEM_IMPORT) {
                e->pub.flags |= ok ? CXPD_ELEM_F_VERIFIED : CXPD_ELEM_F_MISMATCH;
                if (ok) ++m->verified;
                else ++m->mismatched;
            }
        } else if (m->scopes[sc].kind == SC_MODULE || m->scopes[sc].kind == SC_CLASS) {
            int ok = list_has(f->names, f->name_count, e->orig_s, len);
            if (e->pub.kind == CXPD_ELEM_BUILTIN || e->pub.kind == CXPD_ELEM_UNRESOLVED || e->pub.kind == CXPD_ELEM_MODULE) {
                if (ok) e->pub.flags |= CXPD_ELEM_F_VERIFIED;
                continue;
            }
            /* a module whose only stores are in functions ("global x") may not name it */
            e->pub.flags |= ok ? CXPD_ELEM_F_VERIFIED : CXPD_ELEM_F_MISMATCH;
            if (ok) ++m->verified;
            else ++m->mismatched;
        }
    }
    {
        size_t total = 0, r, n = 0;
        for (i = 0; i < m->elem_count; ++i) total += m->elems[i].pub.ref_count;
        m->index = (ref_index *)malloc((total ? total : 1) * sizeof(ref_index));
        if (!m->index) goto oom;
        for (i = 0; i < m->elem_count; ++i)
            for (r = 0; r < m->elems[i].pub.ref_count; ++r) {
                m->index[n].off = m->elems[i].refs[r].offset;
                m->index[n].end = m->elems[i].refs[r].offset + m->elems[i].refs[r].length;
                m->index[n].elem = i;
                m->index[n].ref = r;
                ++n;
            }
        m->index_count = n;
        qsort(m->index, n, sizeof(ref_index), cmp_index);
    }
    for (i = 0; i < m->elem_count; ++i) {
        ielem *e = &m->elems[i];
        e->pub.name = e->name_s;
        e->pub.original_name = e->orig_s;
        e->pub.path = e->path_s;
        e->pub.refs = e->refs;
        e->pub.type = e->type_s;
        e->pub.default_text = e->default_s;
    }
    return m;
oom:
    snprintf(error, error_size, "%s", m->error[0] ? m->error : "out of memory while building the element model");
    model_free(m);
    return NULL;
}

/* ============================================================ public API */

const char *cxpd_elem_kind_name(cxpd_elem_kind kind)
{
    static const char *const names[] = {"module", "class", "function", "lambda", "comprehension", "parameter", "type_parameter", "local", "global",
                                        "class_attribute", "import", "builtin", "unresolved"};
    return (unsigned)kind < CXPD_ELEM_KIND_COUNT ? names[kind] : "?";
}

const char *cxpd_ref_role_name(cxpd_ref_role role)
{
    static const char *const names[] = {"definition", "store", "load", "delete", "declaration", "keyword", "import"};
    return (unsigned)role < CXPD_REF_ROLE_COUNT ? names[role] : "?";
}

cxpd_status cxpd_elem_build(cxpd_input *input, size_t unit, char *error, size_t error_size)
{
    void **slot;
    const char *src;
    size_t size = 0, fact_count = 0;
    cxpd_facts *facts = NULL;
    model *m;
    char local[256];
    if (!error || !error_size) {
        error = local;
        error_size = sizeof(local);
    }
    error[0] = 0;
    if (!input || unit >= cxpd_unit_count(input)) return CXPD_INVALID;
    slot = cxpd__unit_model(input, unit);
    if (*slot) return CXPD_OK;
    (void)cxpd_unit_decompile(input, unit, 0);
    src = cxpd_unit_source(input, unit, &size);
    if (!src) {
        snprintf(error, error_size, "%s: no source", cxpd_unit_name(input, unit));
        return CXPD_INPUT_ERROR;
    }
    (void)cxpd__unit_facts(input, unit, &facts, &fact_count);
    m = build_model(src, size, cxpd_unit_release(input, unit), cxpd_unit_name(input, unit), facts, fact_count, NULL, error, error_size);
    if (!m) return CXPD_NO_MEMORY;
    *slot = m;
    return CXPD_OK;
}

static model *unit_model(cxpd_input *input, size_t unit)
{
    void **slot;
    if (!input || unit >= cxpd_unit_count(input)) return NULL;
    slot = cxpd__unit_model(input, unit);
    if (!*slot && cxpd_elem_build(input, unit, NULL, 0) != CXPD_OK) return NULL;
    return (model *)*slot;
}

size_t cxpd_elem_count(cxpd_input *input, size_t unit)
{
    model *m = unit_model(input, unit);
    return m ? m->elem_count : 0;
}

const cxpd_elem *cxpd_elem_at(cxpd_input *input, size_t unit, size_t element)
{
    model *m = unit_model(input, unit);
    return m && element < m->elem_count ? &m->elems[element].pub : NULL;
}

static size_t find_guid(const model *m, const char *guid)
{
    size_t i;
    for (i = 0; i < m->elem_count; ++i)
        if (!strcmp(m->elems[i].pub.guid, guid)) return i;
    return NONE;
}

size_t cxpd_elem_find(cxpd_input *input, size_t unit, const char *key)
{
    model *m = unit_model(input, unit);
    size_t i;
    char lower[CXPD_GUID_SIZE];
    if (!m || !key) return NONE;
    if (strlen(key) == CXPD_GUID_SIZE - 1) {
        for (i = 0; i < CXPD_GUID_SIZE; ++i) lower[i] = (char)tolower((unsigned char)key[i]);
        if ((i = find_guid(m, lower)) != NONE) return i;
    }
    for (i = 0; i < m->elem_count; ++i)
        if (!strcmp(m->elems[i].path_s, key)) return i;
    return NONE;
}

size_t cxpd_elem_at_offset(cxpd_input *input, size_t unit, size_t offset, size_t *ref)
{
    model *m = unit_model(input, unit);
    size_t lo = 0, hi;
    if (ref) *ref = NONE;
    if (!m || !m->index_count) return NONE;
    hi = m->index_count;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (m->index[mid].off <= offset) lo = mid;
        else hi = mid;
    }
    if (m->index[lo].off <= offset && offset < m->index[lo].end) {
        if (ref) *ref = m->index[lo].ref;
        return m->index[lo].elem;
    }
    return NONE;
}

size_t cxpd_elem_children(cxpd_input *input, size_t unit, size_t scope_element, size_t *out, size_t capacity)
{
    model *m = unit_model(input, unit);
    size_t i, n = 0;
    if (!m || scope_element >= m->elem_count) return 0;
    for (i = 1; i < m->elem_count; ++i)
        if (m->elems[i].pub.parent == scope_element) {
            if (out && n < capacity) out[n] = i;
            ++n;
        }
    return n;
}

size_t cxpd_elem_globals(cxpd_input *input, size_t unit, size_t *out, size_t capacity)
{
    return cxpd_elem_children(input, unit, 0, out, capacity);
}

size_t cxpd_elem_for_code(cxpd_input *input, size_t unit, size_t code)
{
    model *m = unit_model(input, unit);
    size_t i;
    if (!m) return NONE;
    if (code == 0) return 0;
    for (i = 1; i < m->elem_count; ++i)
        if (m->elems[i].pub.code == code && m->elems[i].own_scope != NONE) return i;
    return NONE;
}

static const char *const k_flag_names[] = {"cell", "annotated", "default", "positional_only", "keyword_only", "varargs", "varkw", "async", "decorated",
                                           "declared", "verified", "mismatch", "bytecode_only", "fallback", "redefined"};

static void flag_list(cxpd_text *out, uint32_t flags, int json)
{
    size_t i;
    int first = 1;
    for (i = 0; i < sizeof(k_flag_names) / sizeof(k_flag_names[0]); ++i)
        if (flags & (1u << i)) {
            if (json) {
                if (!first) cxpd_text_puts(out, ", ");
                cxpd_text_json(out, k_flag_names[i]);
            } else
                cxpd_text_printf(out, "%s%s", first ? "" : " ", k_flag_names[i]);
            first = 0;
        }
}

static const param *elem_param(const model *m, const ielem *e, size_t *fn)
{
    size_t sc = e->bind_scope, p;
    size_t at;
    if (e->pub.kind != CXPD_ELEM_PARAMETER || sc == NONE || e->pub.definition == NONE) return NULL;
    at = e->refs[e->pub.definition].offset;
    for (p = 0; p < m->scopes[sc].param_count; ++p)
        if (m->scopes[sc].params[p].name.len && m->scopes[sc].params[p].name.off == at) {
            if (fn) *fn = sc;
            return &m->scopes[sc].params[p];
        }
    return NULL;
}

static void signature_text(const model *m, const ielem *e, cxpd_text *out)
{
    const scope *s;
    if (e->own_scope == NONE) return;
    s = &m->scopes[e->own_scope];
    if (!s->has_sig) return;
    if (s->kind == SC_LAMBDA) cxpd_text_printf(out, "lambda%.*s", (int)s->sig.len, m->src + s->sig.off);
    else {
        cxpd_text_printf(out, "%sdef %s(%.*s)", s->async ? "async " : "", e->name_s, (int)s->sig.len, m->src + s->sig.off);
        if (s->ret.len) cxpd_text_printf(out, " -> %.*s", (int)s->ret.len, m->src + s->ret.off);
    }
}

cxpd_status cxpd_elem_info(cxpd_input *input, size_t unit, size_t element, int json, cxpd_text *out)
{
    model *m = unit_model(input, unit);
    const ielem *e;
    const cxpd_code *code;
    size_t i, scope_index;
    cxpd_text sig;
    if (!m || element >= m->elem_count) return CXPD_INVALID;
    e = &m->elems[element];
    code = e->pub.code != NONE ? cxpd_code_at(input, unit, e->pub.code) : NULL;
    scope_index = e->bind_scope;
    cxpd_text_init(&sig);
    signature_text(m, e, &sig);
    if (json) {
        cxpd_text_puts(out, "{\"guid\": ");
        cxpd_text_json(out, e->pub.guid);
        cxpd_text_puts(out, ", \"kind\": ");
        cxpd_text_json(out, cxpd_elem_kind_name(e->pub.kind));
        cxpd_text_puts(out, ", \"name\": ");
        cxpd_text_json(out, e->name_s);
        cxpd_text_puts(out, ", \"original_name\": ");
        cxpd_text_json(out, e->orig_s);
        cxpd_text_puts(out, ", \"path\": ");
        cxpd_text_json(out, e->path_s);
        cxpd_text_puts(out, ", \"parent\": ");
        if (e->pub.parent != NONE) cxpd_text_json(out, m->elems[e->pub.parent].pub.guid);
        else cxpd_text_puts(out, "null");
        cxpd_text_puts(out, ", \"scope\": ");
        cxpd_text_json(out, scope_index == NONE ? "" : scope_index == 0 ? "module" : m->scopes[scope_index].kind == SC_CLASS ? "class" : "function");
        cxpd_text_printf(out, ", \"line\": %u, \"flags\": [", (unsigned)e->pub.line);
        flag_list(out, e->pub.flags, 1);
        cxpd_text_puts(out, "], \"type\": ");
        if (e->type_s) cxpd_text_json(out, e->type_s);
        else cxpd_text_puts(out, "null");
        cxpd_text_puts(out, ", \"default\": ");
        if (e->default_s) cxpd_text_json(out, e->default_s);
        else cxpd_text_puts(out, "null");
        cxpd_text_puts(out, ", \"signature\": ");
        if (sig.size) cxpd_text_json(out, sig.data);
        else cxpd_text_puts(out, "null");
        if (code) {
            cxpd_text_printf(out, ", \"code\": %zu, \"qualname\": ", e->pub.code);
            cxpd_text_json(out, code->qualname);
        } else
            cxpd_text_puts(out, ", \"code\": null, \"qualname\": null");
        cxpd_text_printf(out, ", \"children\": %zu, \"references\": [", e->pub.children);
        for (i = 0; i < e->pub.ref_count; ++i) {
            const cxpd_elem_ref *r = &e->refs[i];
            cxpd_text_printf(out, "%s{\"line\": %u, \"column\": %u, \"offset\": %zu, \"length\": %zu, \"role\": ", i ? ", " : "", (unsigned)r->line,
                             (unsigned)r->column, r->offset, r->length);
            cxpd_text_json(out, cxpd_ref_role_name(r->role));
            cxpd_text_puts(out, ", \"scope\": ");
            cxpd_text_json(out, r->scope != NONE ? m->elems[r->scope].path_s : "");
            cxpd_text_puts(out, "}");
        }
        cxpd_text_puts(out, "]}\n");
    } else {
        cxpd_text_printf(out, "guid\t%s\nkind\t%s\nname\t%s\n", e->pub.guid, cxpd_elem_kind_name(e->pub.kind), e->name_s);
        if (strcmp(e->name_s, e->orig_s)) cxpd_text_printf(out, "original name\t%s\n", e->orig_s);
        cxpd_text_printf(out, "path\t%s\n", e->path_s);
        if (e->pub.parent != NONE)
            cxpd_text_printf(out, "parent\t%s %s (%s)\n", m->elems[e->pub.parent].pub.guid, m->elems[e->pub.parent].path_s,
                             cxpd_elem_kind_name(m->elems[e->pub.parent].pub.kind));
        if (e->pub.line) cxpd_text_printf(out, "line\t%u\n", (unsigned)e->pub.line);
        if (e->pub.flags) {
            cxpd_text_puts(out, "flags\t");
            flag_list(out, e->pub.flags, 0);
            cxpd_text_puts(out, "\n");
        }
        if (sig.size) cxpd_text_printf(out, "signature\t%s\n", sig.data);
        if (e->type_s) cxpd_text_printf(out, "%s\t%s\n", e->pub.kind == CXPD_ELEM_FUNCTION ? "return type" : "type", e->type_s);
        if (e->default_s) cxpd_text_printf(out, "default\t%s\n", e->default_s);
        if (code) cxpd_text_printf(out, "code object\t%zu %s (line %d)\n", e->pub.code, code->qualname, (int)code->first_line);
        if (e->own_scope != NONE) cxpd_text_printf(out, "children\t%zu\n", e->pub.children);
        cxpd_text_printf(out, "references\t%zu\n", e->pub.ref_count);
        for (i = 0; i < e->pub.ref_count; ++i) {
            const cxpd_elem_ref *r = &e->refs[i];
            cxpd_text_printf(out, "  %u:%u\t%s\tin %s\n", (unsigned)r->line, (unsigned)r->column + 1, cxpd_ref_role_name(r->role),
                             r->scope != NONE ? m->elems[r->scope].path_s : "?");
        }
    }
    cxpd_text_free(&sig);
    return CXPD_OK;
}

cxpd_status cxpd_elem_list(cxpd_input *input, size_t unit, int json, cxpd_text *out)
{
    model *m = unit_model(input, unit);
    size_t i;
    if (!m) return CXPD_INPUT_ERROR;
    if (json) cxpd_text_puts(out, "[\n");
    for (i = 0; i < m->elem_count; ++i) {
        const ielem *e = &m->elems[i];
        if (json) {
            cxpd_text_puts(out, "  {\"guid\": ");
            cxpd_text_json(out, e->pub.guid);
            cxpd_text_puts(out, ", \"kind\": ");
            cxpd_text_json(out, cxpd_elem_kind_name(e->pub.kind));
            cxpd_text_puts(out, ", \"path\": ");
            cxpd_text_json(out, e->path_s);
            cxpd_text_puts(out, ", \"parent\": ");
            if (e->pub.parent != NONE) cxpd_text_json(out, m->elems[e->pub.parent].pub.guid);
            else cxpd_text_puts(out, "null");
            cxpd_text_printf(out, ", \"references\": %zu, \"line\": %u, \"flags\": [", e->pub.ref_count, (unsigned)e->pub.line);
            flag_list(out, e->pub.flags, 1);
            cxpd_text_printf(out, "]}%s\n", i + 1 < m->elem_count ? "," : "");
        } else {
            cxpd_text_printf(out, "%s  %-15s %-40s refs=%zu line=%u", e->pub.guid, cxpd_elem_kind_name(e->pub.kind), e->path_s, e->pub.ref_count,
                             (unsigned)e->pub.line);
            if (e->type_s) cxpd_text_printf(out, " type=%s", e->type_s);
            cxpd_text_puts(out, "\n");
        }
    }
    if (json) cxpd_text_puts(out, "]\n");
    return CXPD_OK;
}

size_t cxpd_elem_validate(cxpd_input *input, size_t unit, cxpd_text *out)
{
    model *m = unit_model(input, unit);
    size_t i, r, k, problems = 0;
    if (!m) return 0;
    for (i = 0; i < m->elem_count; ++i) {
        const ielem *e = &m->elems[i];
        size_t len = strlen(e->name_s);
        if (i && (e->pub.parent == NONE || e->pub.parent >= i)) {
            ++problems;
            if (out) cxpd_text_printf(out, "%s: parent %zu is not an earlier element\n", e->path_s, e->pub.parent);
        }
        for (k = 0; k < i; ++k)
            if (!strcmp(m->elems[k].pub.guid, e->pub.guid)) {
                ++problems;
                if (out) cxpd_text_printf(out, "%s: GUID %s also used by %s\n", e->path_s, e->pub.guid, m->elems[k].path_s);
            }
        for (r = 0; r < e->pub.ref_count; ++r) {
            const cxpd_elem_ref *ref = &e->refs[r];
            int anon = e->pub.kind == CXPD_ELEM_LAMBDA || e->pub.kind == CXPD_ELEM_COMPREHENSION;
            if (ref->offset + ref->length > m->size || (!anon && (ref->length != len || memcmp(m->src + ref->offset, e->name_s, len)))) {
                ++problems;
                if (out) cxpd_text_printf(out, "%s: reference %u:%u does not cover the name\n", e->path_s, (unsigned)ref->line, (unsigned)ref->column + 1);
            }
            if (r && ref->offset < e->refs[r - 1].offset) {
                ++problems;
                if (out) cxpd_text_printf(out, "%s: references out of order\n", e->path_s);
            }
        }
    }
    for (i = 1; i < m->index_count; ++i)
        if (m->index[i].off < m->index[i - 1].end && !(m->index[i].off == m->index[i - 1].off && m->index[i].elem == m->index[i - 1].elem)) {
            ++problems;
            if (out) cxpd_text_printf(out, "overlapping references at byte %zu\n", m->index[i].off);
        }
    return problems;
}

/* ================================================================= edits */

typedef struct edit {
    size_t off, len;
    char *text;
} edit;

typedef struct edits {
    edit *v;
    size_t n, cap;
    int failed;
} edits;

static void add_edit(edits *list, size_t off, size_t len, const char *text)
{
    edit e;
    e.off = off;
    e.len = len;
    e.text = dup_s(text ? text : "");
    if (!e.text) {
        list->failed = 1;
        return;
    }
    PUSH(list->v, list->n, list->cap, e, list->failed = 1; free(e.text));
}

static void free_edits(edits *list)
{
    size_t i;
    for (i = 0; i < list->n; ++i) free(list->v[i].text);
    free(list->v);
}

static int cmp_edit(const void *a, const void *b)
{
    const edit *x = (const edit *)a, *y = (const edit *)b;
    return x->off < y->off ? -1 : x->off > y->off;
}

/* the text an edit replaced (before) and the text it put in (after) */
typedef struct changed {
    span *before, *after;
    size_t count;
} changed;

typedef int (*verify_fn)(const model *before, const model *after, const void *context, const changed *ranges, cxpd_text *message);

static size_t refs_outside(const ielem *e, const span *ranges, size_t count)
{
    size_t r, k, n = 0;
    for (r = 0; r < e->pub.ref_count; ++r) {
        size_t off = e->refs[r].offset;
        int inside = 0;
        for (k = 0; k < count && !inside; ++k)
            if (off >= ranges[k].off && off < ranges[k].off + ranges[k].len) inside = 1;
        if (!inside) ++n;
    }
    return n;
}

/* every element of before (except skip) in after with the same kind and the
 * same references; with ranges, references inside the edited text do not
 * count (an element only the edited text used may go, a new one appear) */
static int preserved(const model *before, const model *after, const char *skip, const changed *ranges, cxpd_text *message)
{
    size_t i, bad = 0;
    for (i = 0; i < before->elem_count; ++i) {
        const ielem *b = &before->elems[i];
        size_t k, want, got;
        if (skip && !strcmp(b->pub.guid, skip)) continue;
        k = find_guid(after, b->pub.guid);
        want = ranges ? refs_outside(b, ranges->before, ranges->count) : b->pub.ref_count;
        if (k == NONE && ranges && !want) continue;
        if (k == NONE) {
            if (bad++ < 4) msg(message, "error", "verification: %s (%s) is gone after the edit", b->path_s, b->pub.guid);
            continue;
        }
        if (after->elems[k].pub.kind != b->pub.kind && !(b->pub.kind == CXPD_ELEM_BUILTIN || b->pub.kind == CXPD_ELEM_UNRESOLVED)) {
            if (bad++ < 4) msg(message, "error", "verification: %s changed from %s to %s", b->path_s, cxpd_elem_kind_name(b->pub.kind),
                               cxpd_elem_kind_name(after->elems[k].pub.kind));
            continue;
        }
        got = ranges ? refs_outside(&after->elems[k], ranges->after, ranges->count) : after->elems[k].pub.ref_count;
        if (got != want) {
            if (bad++ < 4) msg(message, "error", "verification: %s has %zu references after the edit, %zu before", b->path_s, got, want);
        }
    }
    return bad == 0;
}

static cxpd_status apply(cxpd_input *input, size_t unit, model *m, edits *list, const carry *c, verify_fn verify, const void *context, cxpd_text *message)
{
    size_t i, size, at = 0, pos = 0, fact_count = 0;
    char *text, error[256];
    cxpd_facts *facts = NULL;
    carry cc;
    model *n;
    if (list->failed) return CXPD_NO_MEMORY;
    if (!list->n) {
        msg(message, "error", "nothing to change");
        return CXPD_INVALID;
    }
    qsort(list->v, list->n, sizeof(edit), cmp_edit);
    size = m->size;
    for (i = 0; i < list->n; ++i) {
        if (i && list->v[i].off < list->v[i - 1].off + list->v[i - 1].len) {
            msg(message, "error", "overlapping edits at byte %zu", list->v[i].off);
            return CXPD_INVALID;
        }
        size = size - list->v[i].len + strlen(list->v[i].text);
    }
    text = (char *)malloc(size + 1);
    if (!text) return CXPD_NO_MEMORY;
    for (i = 0; i < list->n; ++i) {
        size_t t = strlen(list->v[i].text);
        memcpy(text + at, m->src + pos, list->v[i].off - pos);
        at += list->v[i].off - pos;
        memcpy(text + at, list->v[i].text, t);
        at += t;
        pos = list->v[i].off + list->v[i].len;
    }
    memcpy(text + at, m->src + pos, m->size - pos);
    at += m->size - pos;
    text[at] = 0;
    (void)cxpd__unit_facts(input, unit, &facts, &fact_count);
    memset(&cc, 0, sizeof(cc));
    if (c) cc = *c;
    cc.previous = m;
    n = build_model(text, at, m->release, m->unit_key, facts, fact_count, &cc, error, sizeof(error));
    if (!n) {
        free(text);
        msg(message, "error", "%s", error);
        return CXPD_NO_MEMORY;
    }
    {
        changed ranges;
        size_t shift = 0;
        int ok;
        ranges.count = list->n;
        ranges.before = (span *)calloc(list->n, sizeof(span));
        ranges.after = (span *)calloc(list->n, sizeof(span));
        if (!ranges.before || !ranges.after) {
            free(ranges.before);
            free(ranges.after);
            model_free(n);
            free(text);
            return CXPD_NO_MEMORY;
        }
        for (i = 0; i < list->n; ++i) {
            size_t t = strlen(list->v[i].text);
            ranges.before[i].off = list->v[i].off;
            ranges.before[i].len = list->v[i].len ? list->v[i].len : 0;
            ranges.after[i].off = list->v[i].off + shift;
            ranges.after[i].len = t;
            shift += t;
            shift -= list->v[i].len;
        }
        ok = verify(m, n, context, &ranges, message);
        free(ranges.before);
        free(ranges.after);
        if (!ok) {
            model_free(n);
            free(text);
            msg(message, "error", "the edit was rolled back");
            return CXPD_INVALID;
        }
    }
    if (0) {
        model_free(n);
        free(text);
        msg(message, "error", "the edit was rolled back");
        return CXPD_INVALID;
    }
    cxpd__unit_set_source(input, unit, text, at);
    model_free(m);
    *cxpd__unit_model(input, unit) = n;
    return CXPD_OK;
}

static const occ *find_occ(const model *m, size_t off, int role);

/* ------------------------------------------------------------- checks */

static int valid_identifier(const char *name, int py2)
{
    size_t i, n = name ? strlen(name) : 0;
    if (!n || !id_start((unsigned char)name[0])) return 0;
    for (i = 1; i < n; ++i)
        if (!id_char((unsigned char)name[i])) return 0;
    if (py2)
        for (i = 0; i < n; ++i)
            if ((unsigned char)name[i] >= 0x80) return 0;
    return !is_keyword_text(name, n, py2) && !(n == 5 && !memcmp(name, "__debug__", 5));
}

static size_t bound_named(const model *m, size_t sc, const char *name)
{
    const scope *s = &m->scopes[sc];
    size_t i;
    for (i = 0; i < s->bound_count; ++i)
        if (m->elems[s->bound[i]].bind_scope == sc && !strcmp(m->elems[s->bound[i]].name_s, name)) return s->bound[i];
    return NONE;
}

static int declares_named(const model *m, size_t sc, const char *name)
{
    int global;
    return scope_declares(m, sc, name, strlen(name), &global);
}

static int is_ancestor(const model *m, size_t ancestor, size_t sc)
{
    for (; sc != NONE; sc = m->scopes[sc].parent)
        if (sc == ancestor) return 1;
    return 0;
}

/* would a name looked up from scope from, passing scope through, see a
 * binding of through (class bodies are seen only from themselves)? */
static int lookup_passes(const model *m, size_t from, size_t through)
{
    size_t x;
    if (!is_ancestor(m, through, from)) return 0;
    for (x = from; x != NONE; x = m->scopes[x].parent) {
        if (x == through) return x == from || m->scopes[x].kind != SC_CLASS;
    }
    return 0;
}

static int bound_or_declared(const model *m, size_t sc, const char *name)
{
    return bound_named(m, sc, name) != NONE || declares_named(m, sc, name);
}

/* Problems with giving element e the name name (also used for a new
 * parameter, e NONE, bound in scope binder). Returns the error count. */
static size_t capture_check(const model *m, size_t e, size_t binder, const char *name, cxpd_text *message)
{
    size_t errors = 0, i, r;
    /* 1. the binding scope already has the name */
    {
        size_t other = bound_named(m, binder, name);
        if (other != NONE && other != e) {
            ++errors;
            msg(message, "error", "%s already has %s %s (line %u)", m->scopes[binder].elem != NONE ? m->elems[m->scopes[binder].elem].path_s : "the scope",
                cxpd_elem_kind_name(m->elems[other].pub.kind), name, (unsigned)m->elems[other].pub.line);
        } else if (declares_named(m, binder, name)) {
            ++errors;
            msg(message, "error", "the scope declares %s global or nonlocal", name);
        }
    }
    /* 2. a reference of e would find another binding of the new name first */
    if (e != NONE) {
        const ielem *el = &m->elems[e];
        for (r = 0; r < el->pub.ref_count && errors < 8; ++r) {
            size_t x, from = el->meta[r].scope;
            for (x = from; x != NONE && x != binder; x = m->scopes[x].parent) {
                if ((x == from || m->scopes[x].kind != SC_CLASS) && bound_or_declared(m, x, name)) {
                    ++errors;
                    msg(message, "error", "line %u: %s would refer to the %s already bound in %s", (unsigned)el->refs[r].line, name,
                        bound_named(m, x, name) != NONE ? cxpd_elem_kind_name(m->elems[bound_named(m, x, name)].pub.kind) : "name",
                        m->scopes[x].elem != NONE ? m->elems[m->scopes[x].elem].path_s : "?");
                    break;
                }
            }
        }
    }
    /* 3. an existing use of the new name would be captured by the binder */
    for (i = 0; i < m->elem_count && errors < 8; ++i) {
        const ielem *o = &m->elems[i];
        if (i == e || strcmp(o->name_s, name) || o->bind_scope == binder) continue;
        if (o->bind_scope != NONE && !is_ancestor(m, o->bind_scope, binder)) continue;
        for (r = 0; r < o->pub.ref_count; ++r) {
            if (lookup_passes(m, o->meta[r].scope, binder)) {
                ++errors;
                msg(message, "error", "line %u: the %s %s used here would refer to the renamed element instead", (unsigned)o->refs[r].line,
                    cxpd_elem_kind_name(o->pub.kind), name);
                break;
            }
        }
    }
    return errors;
}

static size_t attribute_uses(const model *m, const char *name)
{
    size_t i, n = 0, len = strlen(name);
    for (i = 0; i < m->attr_count; ++i)
        if (m->attrs[i].len == len && !memcmp(m->src + m->attrs[i].off, name, len)) ++n;
    return n;
}

static size_t string_mentions(const model *m, const char *name)
{
    size_t i, n = 0, len = strlen(name);
    for (i = 0; i < m->toks.n; ++i) {
        const tok *t = &m->toks.v[i];
        size_t k;
        if (t->type != TK_STRING || t->len < len) continue;
        for (k = t->off; k + len <= t->off + t->len; ++k)
            if (!memcmp(m->src + k, name, len) && (k == t->off || !id_char((unsigned char)m->src[k - 1])) &&
                (k + len == t->off + t->len || !id_char((unsigned char)m->src[k + len]))) {
                ++n;
                break;
            }
    }
    return n;
}

static size_t rename_problems(const model *m, size_t element, const char *name, cxpd_text *message)
{
    const ielem *e;
    size_t errors = 0, r, n;
    if (element >= m->elem_count) {
        msg(message, "error", "no such element");
        return 1;
    }
    e = &m->elems[element];
    switch (e->pub.kind) {
        case CXPD_ELEM_MODULE:
        case CXPD_ELEM_LAMBDA:
        case CXPD_ELEM_COMPREHENSION:
            msg(message, "error", "a %s has no name to rename", cxpd_elem_kind_name(e->pub.kind));
            return 1;
        case CXPD_ELEM_BUILTIN:
        case CXPD_ELEM_UNRESOLVED:
            msg(message, "error", "%s is not defined in this unit (%s); it cannot be renamed here", e->name_s, cxpd_elem_kind_name(e->pub.kind));
            return 1;
        default: break;
    }
    if (!valid_identifier(name, m->py2)) {
        msg(message, "error", "\"%s\" is not a valid Python identifier", name ? name : "");
        return 1;
    }
    if (!strcmp(name, e->name_s)) {
        msg(message, "error", "the element is already called %s", name);
        return 1;
    }
    if (e->pub.flags & CXPD_ELEM_F_BYTECODE) {
        msg(message, "error", "%s is bound only according to the bytecode; the source has no binding to rename", e->name_s);
        return 1;
    }
    for (r = 0; r < e->pub.ref_count; ++r)
        if ((e->meta[r].flags & OCC_DOTTED)) {
            msg(message, "error", "line %u: \"import %s.…\" binds the package; renaming it would change what is bound", (unsigned)e->refs[r].line, e->name_s);
            ++errors;
        }
    if (e->bind_scope != NONE) errors += capture_check(m, element, e->bind_scope, name, message);
    if (errors) return errors;
    /* what the rename cannot reach */
    if (e->bind_scope == 0 && e->pub.kind != CXPD_ELEM_IMPORT) msg(message, "warning", "%s is module-level: other modules using it are not updated", e->name_s);
    if (e->bind_scope != NONE && m->scopes[e->bind_scope].kind == SC_CLASS) {
        n = attribute_uses(m, e->name_s);
        msg(message, "warning", "%s is a class member: %zu attribute use%s (.%s) %s not renamed", e->name_s, n, n == 1 ? "" : "s", e->name_s,
            n == 1 ? "is" : "are");
    } else if ((n = attribute_uses(m, e->name_s)) != 0)
        msg(message, "warning", "%zu attribute use%s .%s (another object's member) %s not renamed", n, n == 1 ? "" : "s", e->name_s, n == 1 ? "is" : "are");
    if (e->pub.kind == CXPD_ELEM_PARAMETER && !(e->pub.flags & (CXPD_ELEM_F_POSONLY | CXPD_ELEM_F_VARARGS | CXPD_ELEM_F_VARKW)))
        msg(message, "warning", "callers outside this unit that pass %s by keyword are not updated", e->name_s);
    if ((n = string_mentions(m, e->name_s)) != 0) msg(message, "warning", "%zu string%s mention%s %s and %s not changed", n, n == 1 ? "" : "s", n == 1 ? "s" : "",
                                                     e->name_s, n == 1 ? "is" : "are");
    if (is_builtin(name, strlen(name))) msg(message, "warning", "%s is also a builtin; the renamed element hides it", name);
    if (e->pub.flags & CXPD_ELEM_F_FALLBACK) msg(message, "warning", "%s is defined inside a fallback block", e->name_s);
    if (e->pub.kind == CXPD_ELEM_CLASS && e->own_scope != NONE) {
        size_t i;
        for (i = 0; i < m->elem_count; ++i) {
            const char *nm = m->elems[i].name_s;
            size_t len = strlen(nm);
            if (m->elems[i].bind_scope == e->own_scope && len > 2 && nm[0] == '_' && nm[1] == '_' && !(nm[len - 1] == '_' && nm[len - 2] == '_')) {
                msg(message, "warning", "the class has private names (%s); Python mangles them with the class name, so their mangled names change", nm);
                break;
            }
        }
    }
    return 0;
}

cxpd_status cxpd_elem_rename_check(cxpd_input *input, size_t unit, size_t element, const char *name, cxpd_text *message)
{
    model *m = unit_model(input, unit);
    if (!m) {
        msg(message, "error", "the unit has no source");
        return CXPD_INPUT_ERROR;
    }
    return rename_problems(m, element, name, message) ? CXPD_INVALID : CXPD_OK;
}

typedef struct rename_ctx {
    const char *guid, *name;
} rename_ctx;

static int verify_rename(const model *before, const model *after, const void *context, const changed *ranges, cxpd_text *message)
{
    const rename_ctx *c = (const rename_ctx *)context;
    size_t k = find_guid(after, c->guid);
    if (k == NONE || strcmp(after->elems[k].name_s, c->name)) {
        msg(message, "error", "verification: the renamed element was not found under its new name");
        return 0;
    }
    if (after->elem_count != before->elem_count) {
        msg(message, "error", "verification: %zu elements after the edit, %zu before", after->elem_count, before->elem_count);
        return 0;
    }
    (void)ranges;
    return preserved(before, after, NULL, NULL, message);
}

cxpd_status cxpd_elem_rename(cxpd_input *input, size_t unit, size_t element, const char *name, cxpd_text *message)
{
    model *m = unit_model(input, unit);
    const ielem *e;
    edits list = {NULL, 0, 0, 0};
    carry c;
    rename_ctx ctx;
    char guid[CXPD_GUID_SIZE];
    size_t r;
    cxpd_status status;
    if (!m) {
        msg(message, "error", "the unit has no source");
        return CXPD_INPUT_ERROR;
    }
    if (rename_problems(m, element, name, message)) return CXPD_INVALID;
    e = &m->elems[element];
    memcpy(guid, e->pub.guid, sizeof(guid));
    for (r = 0; r < e->pub.ref_count; ++r) {
        const occ *o = (e->meta[r].flags & OCC_IMPORT_AS) ? find_occ(m, e->refs[r].offset, CXPD_REF_IMPORT) : NULL;
        if (r && e->refs[r].offset == e->refs[r - 1].offset) continue; /* "x += 1": one place, two roles */
        if (e->meta[r].flags & OCC_BARE_IMPORT) {
            char text[1024];
            snprintf(text, sizeof(text), "%s as %s", e->name_s, name);
            add_edit(&list, e->refs[r].offset, e->refs[r].length, text);
        } else if (o && o->ann.len == strlen(name) && !memcmp(m->src + o->ann.off, name, o->ann.len))
            add_edit(&list, o->ann.off, e->refs[r].offset + e->refs[r].length - o->ann.off, name); /* "x as y" -> "x" */
        else
            add_edit(&list, e->refs[r].offset, e->refs[r].length, name);
    }
    memset(&c, 0, sizeof(c));
    c.renamed_guid = guid;
    c.renamed_to = name;
    ctx.guid = guid;
    ctx.name = name;
    status = apply(input, unit, m, &list, &c, verify_rename, &ctx, message);
    free_edits(&list);
    return status;
}

/* ------------------------------------------------------------ types */

static int valid_expression(const model *m, const char *text, cxpd_text *message)
{
    size_t i, n = strlen(text);
    int depth = 0;
    char quote = 0;
    if (m->py2) {
        msg(message, "error", "Python 2 source has no annotations");
        return 0;
    }
    for (i = 0; i < n && isspace((unsigned char)text[i]); ++i) {
    }
    if (i == n) {
        msg(message, "error", "empty expression");
        return 0;
    }
    for (i = 0; i < n; ++i) {
        char ch = text[i];
        if (quote) {
            if (ch == '\\') ++i;
            else if (ch == quote) quote = 0;
            continue;
        }
        if (ch == '\n' || ch == '\r' || ch == '#' || ch == ';') {
            msg(message, "error", "the expression must be one line without comments or ';'");
            return 0;
        }
        if (ch == '\'' || ch == '"') quote = ch;
        else if (ch == '(' || ch == '[' || ch == '{') ++depth;
        else if (ch == ')' || ch == ']' || ch == '}') {
            if (--depth < 0) break;
        }
    }
    if (depth || quote) {
        msg(message, "error", "unbalanced brackets or quotes in \"%s\"", text);
        return 0;
    }
    if (strstr(text, "lambda") || strstr(text, ":=") || strstr(text, " for ")) {
        msg(message, "error", "the expression may not contain lambda, := or comprehensions");
        return 0;
    }
    return 1;
}

typedef struct type_ctx {
    const char *guid, *type, *def;
    int is_return, is_default;
} type_ctx;

static void trim_copy(const char *text, char *out, size_t size)
{
    size_t b = 0, e = text ? strlen(text) : 0;
    while (b < e && isspace((unsigned char)text[b])) ++b;
    while (e > b && isspace((unsigned char)text[e - 1])) --e;
    snprintf(out, size, "%.*s", (int)(e - b), text ? text + b : "");
}

static int verify_type(const model *before, const model *after, const void *context, const changed *ranges, cxpd_text *message)
{
    const type_ctx *c = (const type_ctx *)context;
    size_t k = find_guid(after, c->guid);
    const char *got;
    if (k == NONE) {
        msg(message, "error", "verification: the element is gone after the edit");
        return 0;
    }
    got = c->is_default ? after->elems[k].default_s : after->elems[k].type_s;
    if (c->type[0] ? !got || strcmp(got, c->type) : got != NULL) {
        msg(message, "error", "verification: the %s reads back as \"%s\"", c->is_default ? "default" : "type", got ? got : "(none)");
        return 0;
    }
    return preserved(before, after, NULL, ranges, message);
}

static const occ *find_occ(const model *m, size_t off, int role)
{
    size_t lo = 0, hi = m->occ_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (m->occs[mid].off < off) lo = mid + 1;
        else hi = mid;
    }
    for (; lo < m->occ_count && m->occs[lo].off == off; ++lo)
        if (m->occs[lo].role == role) return &m->occs[lo];
    return NULL;
}

static cxpd_status set_return(cxpd_input *input, size_t unit, model *m, size_t element, const char *type, cxpd_text *message)
{
    const ielem *e = &m->elems[element];
    const scope *s;
    edits list = {NULL, 0, 0, 0};
    type_ctx ctx;
    char text[2048], value[1024];
    cxpd_status status;
    if (e->pub.kind != CXPD_ELEM_FUNCTION || e->own_scope == NONE || m->scopes[e->own_scope].kind != SC_FUNCTION) {
        msg(message, "error", "%s is not a function", e->path_s);
        return CXPD_INVALID;
    }
    if (e->pub.flags & CXPD_ELEM_F_REDEFINED) msg(message, "warning", "%s is defined more than once; the first definition is changed", e->name_s);
    s = &m->scopes[e->own_scope];
    trim_copy(type, value, sizeof(value));
    if (value[0] && !valid_expression(m, value, message)) return CXPD_INVALID;
    if (s->rparen_end == NONE) {
        msg(message, "error", "the signature of %s could not be located", e->path_s);
        return CXPD_INVALID;
    }
    if (s->ret.len) {
        if (value[0]) add_edit(&list, s->ret.off, s->ret.len, value);
        else add_edit(&list, s->rparen_end, s->ret.off + s->ret.len - s->rparen_end, "");
    } else if (value[0]) {
        snprintf(text, sizeof(text), " -> %s", value);
        add_edit(&list, s->rparen_end, 0, text);
    } else {
        msg(message, "error", "%s has no return type to remove", e->path_s);
        return CXPD_INVALID;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.guid = e->pub.guid;
    ctx.type = value;
    ctx.is_return = 1;
    status = apply(input, unit, m, &list, NULL, verify_type, &ctx, message);
    free_edits(&list);
    return status;
}

cxpd_status cxpd_elem_set_return_type(cxpd_input *input, size_t unit, size_t function, const char *type, cxpd_text *message)
{
    model *m = unit_model(input, unit);
    if (!m) {
        msg(message, "error", "the unit has no source");
        return CXPD_INPUT_ERROR;
    }
    if (function >= m->elem_count) {
        msg(message, "error", "no such element");
        return CXPD_INVALID;
    }
    return set_return(input, unit, m, function, type, message);
}

cxpd_status cxpd_elem_set_type(cxpd_input *input, size_t unit, size_t element, const char *type, cxpd_text *message)
{
    model *m = unit_model(input, unit);
    const ielem *e;
    edits list = {NULL, 0, 0, 0};
    type_ctx ctx;
    char text[2048], value[1024];
    cxpd_status status;
    if (!m) {
        msg(message, "error", "the unit has no source");
        return CXPD_INPUT_ERROR;
    }
    if (element >= m->elem_count) {
        msg(message, "error", "no such element");
        return CXPD_INVALID;
    }
    e = &m->elems[element];
    if (e->pub.kind == CXPD_ELEM_FUNCTION) return set_return(input, unit, m, element, type, message);
    trim_copy(type, value, sizeof(value));
    if (value[0] && !valid_expression(m, value, message)) return CXPD_INVALID;
    if (e->pub.kind == CXPD_ELEM_PARAMETER) {
        size_t fn = NONE;
        const param *p = elem_param(m, e, &fn);
        if (!p) {
            msg(message, "error", "the parameter %s could not be located in its signature", e->path_s);
            return CXPD_INVALID;
        }
        if (m->scopes[fn].kind == SC_LAMBDA) {
            msg(message, "error", "lambda parameters cannot have annotations");
            return CXPD_INVALID;
        }
        {
            size_t name_end = p->name.off + p->name.len;
            if (p->ann.len && value[0]) add_edit(&list, p->ann.off, p->ann.len, value);
            else if (p->ann.len && p->def.len) add_edit(&list, name_end, p->def.off - name_end, "="); /* "a: T = 1" -> "a=1" */
            else if (p->ann.len) add_edit(&list, name_end, p->ann.off + p->ann.len - name_end, "");
            else if (value[0] && p->def.len) {
                snprintf(text, sizeof(text), ": %s = ", value);
                add_edit(&list, name_end, p->def.off - name_end, text);
            } else if (value[0]) {
                snprintf(text, sizeof(text), ": %s", value);
                add_edit(&list, name_end, 0, text);
            } else {
                msg(message, "error", "%s has no type to remove", e->path_s);
                return CXPD_INVALID;
            }
        }
    } else if (e->pub.kind == CXPD_ELEM_LOCAL || e->pub.kind == CXPD_ELEM_GLOBAL || e->pub.kind == CXPD_ELEM_CLASS_ATTRIBUTE) {
        size_t r, target = NONE;
        const occ *annotated = NULL;
        for (r = 0; r < e->pub.ref_count && !annotated; ++r) {
            const occ *o;
            if (e->refs[r].role != CXPD_REF_STORE || e->meta[r].scope != e->bind_scope) continue;
            o = find_occ(m, e->refs[r].offset, CXPD_REF_STORE);
            if (o && (o->flags & OCC_ANNOTATED) && o->ann.len) annotated = o;
            else if (o && (o->flags & OCC_SIMPLE) && target == NONE) target = r;
        }
        if (e->pub.flags & CXPD_ELEM_F_DECLARED) {
            msg(message, "error", "%s is declared global or nonlocal in a function; such names cannot be annotated there", e->name_s);
            return CXPD_INVALID;
        }
        if (annotated) {
            if (value[0]) add_edit(&list, annotated->ann.off, annotated->ann.len, value);
            else {
                /* "x: T = v" -> "x = v"; a bare "x: T" cannot lose its annotation */
                size_t k = annotated->ann.off + annotated->ann.len;
                while (k < m->size && (m->src[k] == ' ' || m->src[k] == '\t')) ++k;
                if (k >= m->size || m->src[k] != '=') {
                    msg(message, "error", "line %u: \"%s: %s\" is a declaration only; removing the annotation would leave no statement",
                        (unsigned)m->elems[element].pub.line, e->name_s, e->type_s ? e->type_s : "");
                    return CXPD_INVALID;
                }
                add_edit(&list, annotated->off + annotated->len, k - (annotated->off + annotated->len), " ");
            }
        } else if (value[0] && target != NONE) {
            snprintf(text, sizeof(text), ": %s", value);
            add_edit(&list, e->refs[target].offset + e->refs[target].length, 0, text);
        } else if (value[0]) {
            msg(message, "error", "%s has no simple assignment \"%s = value\" to annotate", e->path_s, e->name_s);
            return CXPD_INVALID;
        } else {
            msg(message, "error", "%s has no type to remove", e->path_s);
            return CXPD_INVALID;
        }
    } else {
        msg(message, "error", "a %s has no type to change", cxpd_elem_kind_name(e->pub.kind));
        return CXPD_INVALID;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.guid = e->pub.guid;
    ctx.type = value;
    status = apply(input, unit, m, &list, NULL, verify_type, &ctx, message);
    free_edits(&list);
    return status;
}

/* ------------------------------------------------------- signatures */

/* the parameter list text of a function with one parameter left out,
 * replaced or inserted; positions are indexes into s->params */
typedef struct sig_part {
    char *text;
    int kind; /* P_* */
    int kwonly, has_default;
} sig_part;

static void free_parts(sig_part *parts, size_t n)
{
    size_t i;
    for (i = 0; i < n; ++i) free(parts[i].text);
    free(parts);
}

static sig_part *read_parts(const model *m, const scope *s, size_t *count)
{
    sig_part *parts = (sig_part *)calloc(s->param_count + 2, sizeof(sig_part));
    size_t i;
    if (!parts) return NULL;
    for (i = 0; i < s->param_count; ++i) {
        const param *p = &s->params[i];
        parts[i].text = dup_n(m->src + p->whole.off, p->whole.len);
        parts[i].kind = p->kind;
        parts[i].kwonly = p->kwonly;
        parts[i].has_default = p->def.len != 0;
        if (!parts[i].text) {
            free_parts(parts, i);
            return NULL;
        }
    }
    *count = s->param_count;
    return parts;
}

static char *join_parts(const sig_part *parts, size_t n)
{
    cxpd_text t;
    size_t i;
    char *copy;
    cxpd_text_init(&t);
    for (i = 0; i < n; ++i) {
        if (i) cxpd_text_puts(&t, ", ");
        cxpd_text_puts(&t, parts[i].text);
    }
    copy = dup_n(t.data ? t.data : "", t.size);
    cxpd_text_free(&t);
    return copy;
}

typedef struct sig_ctx {
    const char *function_guid, *param_guid, *name;
    int adding;
} sig_ctx;

static int verify_signature(const model *before, const model *after, const void *context, const changed *ranges, cxpd_text *message)
{
    const sig_ctx *c = (const sig_ctx *)context;
    size_t f = find_guid(after, c->function_guid);
    if (f == NONE) {
        msg(message, "error", "verification: the function is gone after the edit");
        return 0;
    }
    if (c->adding) {
        size_t i, found = 0;
        for (i = 0; i < after->elem_count; ++i)
            if (after->elems[i].pub.parent == f && after->elems[i].pub.kind == CXPD_ELEM_PARAMETER && !strcmp(after->elems[i].name_s, c->name)) found = 1;
        if (!found) {
            msg(message, "error", "verification: the new parameter %s was not found", c->name);
            return 0;
        }
        return preserved(before, after, NULL, ranges, message);
    }
    if (find_guid(after, c->param_guid) != NONE) {
        msg(message, "error", "verification: the parameter is still there");
        return 0;
    }
    return preserved(before, after, c->param_guid, ranges, message);
}

static size_t call_sites(const model *m, const ielem *function)
{
    (void)m;
    size_t r, n = 0;
    for (r = 0; r < function->pub.ref_count; ++r)
        if (function->meta[r].flags & OCC_CALL) ++n;
    return n;
}

static cxpd_status replace_signature(cxpd_input *input, size_t unit, model *m, const scope *s, sig_part *parts, size_t n, sig_ctx *ctx, cxpd_text *message)
{
    edits list = {NULL, 0, 0, 0};
    char *joined = join_parts(parts, n);
    cxpd_status status;
    if (!joined) return CXPD_NO_MEMORY;
    add_edit(&list, s->sig.off, s->sig.len, joined);
    free(joined);
    status = apply(input, unit, m, &list, NULL, verify_signature, ctx, message);
    free_edits(&list);
    return status;
}

cxpd_status cxpd_elem_add_parameter(cxpd_input *input, size_t unit, size_t function, const char *name, const char *type, const char *default_value,
                                    int keyword_only, cxpd_text *message)
{
    model *m = unit_model(input, unit);
    const ielem *e;
    const scope *s;
    sig_part *parts, part;
    size_t n = 0, i, at, fn;
    char tvalue[1024], dvalue[1024], text[2600];
    sig_ctx ctx;
    cxpd_status status;
    int star = 0, defaults_before = 0;
    if (!m) {
        msg(message, "error", "the unit has no source");
        return CXPD_INPUT_ERROR;
    }
    if (function >= m->elem_count || m->elems[function].pub.kind != CXPD_ELEM_FUNCTION || m->elems[function].own_scope == NONE) {
        msg(message, "error", "the element is not a function");
        return CXPD_INVALID;
    }
    e = &m->elems[function];
    fn = e->own_scope;
    s = &m->scopes[fn];
    if (!s->has_sig || s->kind != SC_FUNCTION) {
        msg(message, "error", "the signature of %s could not be located", e->path_s);
        return CXPD_INVALID;
    }
    if (!valid_identifier(name, m->py2)) {
        msg(message, "error", "\"%s\" is not a valid Python identifier", name ? name : "");
        return CXPD_INVALID;
    }
    trim_copy(type, tvalue, sizeof(tvalue));
    trim_copy(default_value, dvalue, sizeof(dvalue));
    if (tvalue[0] && !valid_expression(m, tvalue, message)) return CXPD_INVALID;
    if (dvalue[0]) {
        int py2 = m->py2;
        m->py2 = 0;
        if (!valid_expression(m, dvalue, message)) {
            m->py2 = py2;
            return CXPD_INVALID;
        }
        m->py2 = py2;
    }
    if (keyword_only && m->py2) {
        msg(message, "error", "Python 2 has no keyword-only parameters");
        return CXPD_INVALID;
    }
    if (capture_check(m, NONE, fn, name, message)) return CXPD_INVALID;
    parts = read_parts(m, s, &n);
    if (!parts) return CXPD_NO_MEMORY;
    /* where: positional after the last positional parameter; keyword-only
     * after the last keyword-only one (adding "*" when there is none) */
    at = 0;
    for (i = 0; i < n; ++i) {
        if (parts[i].kind == P_STAR || parts[i].kind == P_VARARGS) star = 1;
        if (!keyword_only) {
            if (parts[i].kind == P_NORMAL && !parts[i].kwonly) {
                at = i + 1;
                if (parts[i].has_default) defaults_before = 1;
            } else if (parts[i].kind == P_SLASH)
                at = i + 1;
            else if (parts[i].kind == P_STAR || parts[i].kind == P_VARARGS || parts[i].kind == P_VARKW || parts[i].kwonly)
                break;
        } else if (parts[i].kind != P_VARKW)
            at = i + 1;
    }
    if (!keyword_only && defaults_before && !dvalue[0]) {
        free_parts(parts, n);
        msg(message, "error", "a parameter without a default cannot follow parameters with defaults; give a default or make it keyword-only");
        return CXPD_INVALID;
    }
    if (tvalue[0] && dvalue[0]) snprintf(text, sizeof(text), "%s: %s = %s", name, tvalue, dvalue);
    else if (tvalue[0]) snprintf(text, sizeof(text), "%s: %s", name, tvalue);
    else if (dvalue[0]) snprintf(text, sizeof(text), "%s=%s", name, dvalue);
    else snprintf(text, sizeof(text), "%s", name);
    memset(&part, 0, sizeof(part));
    part.kind = P_NORMAL;
    part.kwonly = keyword_only;
    if (keyword_only && !star) {
        /* "*, name" */
        char both[2700];
        snprintf(both, sizeof(both), "*, %s", text);
        part.text = dup_s(both);
    } else
        part.text = dup_s(text);
    if (!part.text) {
        free_parts(parts, n);
        return CXPD_NO_MEMORY;
    }
    memmove(parts + at + 1, parts + at, (n - at) * sizeof(sig_part));
    parts[at] = part;
    ++n;
    if (!keyword_only && !dvalue[0] && call_sites(m, e))
        msg(message, "warning", "%zu call%s of %s in this unit do%s not pass the new parameter", call_sites(m, e), call_sites(m, e) == 1 ? "" : "s", e->name_s,
            call_sites(m, e) == 1 ? "es" : "");
    if (e->bind_scope == 0 || (e->bind_scope != NONE && m->scopes[e->bind_scope].kind == SC_CLASS))
        if (!dvalue[0]) msg(message, "warning", "callers outside this unit are not updated");
    memset(&ctx, 0, sizeof(ctx));
    ctx.function_guid = e->pub.guid;
    ctx.name = name;
    ctx.adding = 1;
    status = replace_signature(input, unit, m, s, parts, n, &ctx, message);
    free_parts(parts, n);
    return status;
}

cxpd_status cxpd_elem_remove_parameter(cxpd_input *input, size_t unit, size_t parameter, cxpd_text *message)
{
    model *m = unit_model(input, unit);
    const ielem *e, *f;
    const param *p;
    const scope *s;
    sig_part *parts;
    size_t n = 0, i, fn = NONE, index, uses = 0, keywords = 0, r, k;
    sig_ctx ctx;
    cxpd_status status;
    if (!m) {
        msg(message, "error", "the unit has no source");
        return CXPD_INPUT_ERROR;
    }
    if (parameter >= m->elem_count || !(p = elem_param(m, &m->elems[parameter], &fn))) {
        msg(message, "error", "the element is not a parameter");
        return CXPD_INVALID;
    }
    e = &m->elems[parameter];
    s = &m->scopes[fn];
    f = s->elem != NONE ? &m->elems[s->elem] : NULL;
    if (s->kind != SC_FUNCTION || !f) {
        msg(message, "error", "only function parameters can be removed");
        return CXPD_INVALID;
    }
    for (r = 0; r < e->pub.ref_count; ++r) {
        if (r == e->pub.definition) continue;
        if (e->refs[r].role == CXPD_REF_KEYWORD) ++keywords;
        else ++uses;
    }
    if (uses) {
        msg(message, "error", "%s is used %zu time%s in the function body", e->name_s, uses, uses == 1 ? "" : "s");
        return CXPD_INVALID;
    }
    if (keywords) {
        msg(message, "error", "%zu call%s in this unit pass %s by keyword", keywords, keywords == 1 ? "" : "s", e->name_s);
        return CXPD_INVALID;
    }
    if (!(e->pub.flags & (CXPD_ELEM_F_KWONLY | CXPD_ELEM_F_VARKW)) && call_sites(m, f))
        msg(message, "warning", "%zu call%s of %s may pass it positionally and %s not updated", call_sites(m, f), call_sites(m, f) == 1 ? "" : "s", f->name_s,
            call_sites(m, f) == 1 ? "is" : "are");
    parts = read_parts(m, s, &n);
    if (!parts) return CXPD_NO_MEMORY;
    index = (size_t)(p - s->params);
    free(parts[index].text);
    memmove(parts + index, parts + index + 1, (n - index - 1) * sizeof(sig_part));
    --n;
    /* a bare "*" needs a keyword-only parameter after it; "/" a parameter before it */
    for (i = 0; i < n; ++i) {
        int drop = 0;
        if (parts[i].kind == P_STAR) {
            drop = 1;
            for (k = i + 1; k < n; ++k)
                if (parts[k].kind == P_NORMAL) drop = 0;
        } else if (parts[i].kind == P_SLASH)
            drop = i == 0;
        if (drop) {
            free(parts[i].text);
            memmove(parts + i, parts + i + 1, (n - i - 1) * sizeof(sig_part));
            --n;
            --i;
        }
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.function_guid = f->pub.guid;
    ctx.param_guid = e->pub.guid;
    status = replace_signature(input, unit, m, s, parts, n, &ctx, message);
    free_parts(parts, n);
    return status;
}

cxpd_status cxpd_elem_set_default(cxpd_input *input, size_t unit, size_t parameter, const char *value, cxpd_text *message)
{
    model *m = unit_model(input, unit);
    const ielem *e;
    const param *p;
    const scope *s;
    size_t fn = NONE, i, index;
    edits list = {NULL, 0, 0, 0};
    type_ctx ctx;
    char dvalue[1024], text[1100];
    cxpd_status status;
    if (!m) {
        msg(message, "error", "the unit has no source");
        return CXPD_INPUT_ERROR;
    }
    if (parameter >= m->elem_count || !(p = elem_param(m, &m->elems[parameter], &fn))) {
        msg(message, "error", "the element is not a parameter");
        return CXPD_INVALID;
    }
    e = &m->elems[parameter];
    s = &m->scopes[fn];
    index = (size_t)(p - s->params);
    if (p->kind != P_NORMAL) {
        msg(message, "error", "*args and **kwargs cannot have defaults");
        return CXPD_INVALID;
    }
    trim_copy(value, dvalue, sizeof(dvalue));
    if (dvalue[0]) {
        int py2 = m->py2;
        m->py2 = 0;
        if (!valid_expression(m, dvalue, message)) {
            m->py2 = py2;
            return CXPD_INVALID;
        }
        m->py2 = py2;
    }
    if (!p->kwonly) {
        /* positional defaults must be a suffix of the positional parameters */
        for (i = index + 1; i < s->param_count; ++i) {
            const param *q = &s->params[i];
            if (q->kind != P_NORMAL || q->kwonly) {
                if (q->kind == P_SLASH) continue;
                break;
            }
            if (dvalue[0] && !q->def.len) {
                msg(message, "error", "the later parameter %.*s has no default; positional defaults must come last", (int)q->name.len, m->src + q->name.off);
                return CXPD_INVALID;
            }
        }
        if (!dvalue[0])
            for (i = 0; i < index; ++i)
                if (s->params[i].kind == P_NORMAL && s->params[i].def.len) {
                    msg(message, "error", "an earlier parameter has a default; this one needs one too");
                    return CXPD_INVALID;
                }
    }
    if (p->def.len) {
        if (dvalue[0]) add_edit(&list, p->def.off, p->def.len, dvalue);
        else {
            size_t from = p->ann.len ? p->ann.off + p->ann.len : p->name.off + p->name.len;
            add_edit(&list, from, p->def.off + p->def.len - from, "");
        }
    } else if (dvalue[0]) {
        size_t at = p->ann.len ? p->ann.off + p->ann.len : p->name.off + p->name.len;
        snprintf(text, sizeof(text), p->ann.len ? " = %s" : "=%s", dvalue);
        add_edit(&list, at, 0, text);
    } else {
        msg(message, "error", "%s has no default to remove", e->path_s);
        return CXPD_INVALID;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.guid = e->pub.guid;
    ctx.type = dvalue;
    ctx.is_default = 1;
    status = apply(input, unit, m, &list, NULL, verify_type, &ctx, message);
    free_edits(&list);
    return status;
}
