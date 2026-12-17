/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* Elements of a decompiled unit: every named binding of the Python source
 * (functions, classes, parameters, locals, globals, imports, class
 * attributes) and every anonymous scope (lambdas, comprehensions) gets a
 * stable GUID, its references (byte ranges of the source) and its scope.
 * Scopes follow Python's rules (LEGB, class bodies hidden from nested
 * functions, global/nonlocal, comprehension scopes, walrus targets); where a
 * code object's own names (co_varnames, co_cellvars, co_freevars, co_names)
 * are known they decide what is local, captured or global, and each element
 * says whether the bytecode agrees with the source.
 *
 * GUIDs are derived from the unit name, the scope chain and the element's
 * original name, so the same file gives the same GUIDs in every run, and an
 * element keeps its GUID through renames and other edits.
 *
 * Edits (rename, change type, function signature changes) are checked
 * first, applied to the unit's source as text edits, and verified by
 * rebuilding the model: an edit whose result does not reproduce the same
 * element with the same references is rolled back. No input code is
 * executed. Every function here is for scripting as much as for the
 * viewers: the console exposes them as command-line options. */
#ifndef CXPYTHONDECOMPILER_ELEMENTS_H
#define CXPYTHONDECOMPILER_ELEMENTS_H

#include "core.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CXPD_GUID_SIZE 37 /* "xxxxxxxx-xxxx-8xxx-xxxx-xxxxxxxxxxxx" + NUL */
#define CXPD_NO_ELEMENT ((size_t)-1)

typedef enum cxpd_elem_kind {
    CXPD_ELEM_MODULE = 0,
    CXPD_ELEM_CLASS,
    CXPD_ELEM_FUNCTION,
    CXPD_ELEM_LAMBDA,
    CXPD_ELEM_COMPREHENSION,
    CXPD_ELEM_PARAMETER,
    CXPD_ELEM_TYPE_PARAMETER,
    CXPD_ELEM_LOCAL,           /* a variable bound in a function, lambda or comprehension */
    CXPD_ELEM_GLOBAL,          /* a variable bound at module level (or through "global") */
    CXPD_ELEM_CLASS_ATTRIBUTE, /* a variable bound in a class body */
    CXPD_ELEM_IMPORT,          /* a name bound by import (any scope) */
    CXPD_ELEM_BUILTIN,         /* a builtin the source uses (not bound in the unit) */
    CXPD_ELEM_UNRESOLVED,      /* a global the source uses but never binds */
    CXPD_ELEM_KIND_COUNT
} cxpd_elem_kind;

enum {
    CXPD_ELEM_F_CELL = 1u << 0,       /* used by a nested scope (a closure cell) */
    CXPD_ELEM_F_ANNOTATED = 1u << 1,  /* has a type annotation */
    CXPD_ELEM_F_DEFAULT = 1u << 2,    /* parameter with a default */
    CXPD_ELEM_F_POSONLY = 1u << 3,    /* parameter before "/" */
    CXPD_ELEM_F_KWONLY = 1u << 4,     /* parameter after "*" or "*args" */
    CXPD_ELEM_F_VARARGS = 1u << 5,    /* *args */
    CXPD_ELEM_F_VARKW = 1u << 6,      /* **kwargs */
    CXPD_ELEM_F_ASYNC = 1u << 7,      /* async def */
    CXPD_ELEM_F_DECORATED = 1u << 8,  /* function or class with decorators */
    CXPD_ELEM_F_DECLARED = 1u << 9,   /* bound in a function through "global"/"nonlocal" */
    CXPD_ELEM_F_VERIFIED = 1u << 10,  /* the code object's names agree */
    CXPD_ELEM_F_MISMATCH = 1u << 11,  /* the code object's names disagree */
    CXPD_ELEM_F_BYTECODE = 1u << 12,  /* bound only according to the bytecode (no binding in the source) */
    CXPD_ELEM_F_FALLBACK = 1u << 13,  /* defined inside a "# FALLBACK" block */
    CXPD_ELEM_F_REDEFINED = 1u << 14  /* def/class of this name appears more than once */
};

typedef enum cxpd_ref_role {
    CXPD_REF_DEFINITION = 0, /* def/class name, parameter name, lambda/comprehension keyword */
    CXPD_REF_STORE,
    CXPD_REF_LOAD,
    CXPD_REF_DELETE,
    CXPD_REF_DECLARATION,    /* "global x" / "nonlocal x" */
    CXPD_REF_KEYWORD,        /* a keyword argument of a call: f(name=...) */
    CXPD_REF_IMPORT,         /* the name an import binds */
    CXPD_REF_ROLE_COUNT
} cxpd_ref_role;

typedef struct cxpd_elem_ref {
    size_t offset, length;  /* bytes of the unit's current source */
    uint32_t line, column;  /* one-based line, zero-based byte column */
    cxpd_ref_role role;
    size_t scope;           /* element whose scope holds the reference */
} cxpd_elem_ref;

typedef struct cxpd_elem {
    char guid[CXPD_GUID_SIZE];
    cxpd_elem_kind kind;
    uint32_t flags;
    const char *name;          /* current name ("<lambda>", "<listcomp>" for anonymous scopes) */
    const char *original_name; /* the name the decompiler gave it */
    const char *path;          /* "outer.inner.x", "Class.method", "f.<lambda#1>.y" */
    size_t parent;             /* element of the enclosing scope, CXPD_NO_ELEMENT for the module */
    size_t index;              /* its own index */
    const cxpd_elem_ref *refs;
    size_t ref_count;
    size_t definition;         /* index in refs of the defining reference, SIZE_MAX none */
    const char *type;          /* annotation text (return annotation for functions), NULL none */
    const char *default_text;  /* parameter default, NULL none */
    size_t code;               /* code object of a scope element, SIZE_MAX none */
    uint32_t line;             /* one-based line of the definition (0 unknown) */
    size_t children;           /* elements bound in this element's scope */
} cxpd_elem;

const char *cxpd_elem_kind_name(cxpd_elem_kind kind);
const char *cxpd_ref_role_name(cxpd_ref_role role);

/* Builds the element model of a decompiled unit once (decompiles it first).
 * A unit without source has no elements. */
cxpd_status cxpd_elem_build(cxpd_input *input, size_t unit, char *error, size_t error_size);
size_t cxpd_elem_count(cxpd_input *input, size_t unit);
const cxpd_elem *cxpd_elem_at(cxpd_input *input, size_t unit, size_t element);
/* The element with this GUID, or with this path ("outer.x"), CXPD_NO_ELEMENT none. */
size_t cxpd_elem_find(cxpd_input *input, size_t unit, const char *guid_or_path);
/* The element with a reference covering a byte of the source; ref receives
 * the index of that reference (may be NULL). CXPD_NO_ELEMENT none. */
size_t cxpd_elem_at_offset(cxpd_input *input, size_t unit, size_t offset, size_t *ref);
/* Elements of the module scope (globals, functions, classes, imports,
 * builtins and unresolved names it uses) / of one scope element (its
 * parameters, locals and nested definitions). out may be NULL to count. */
size_t cxpd_elem_globals(cxpd_input *input, size_t unit, size_t *out, size_t capacity);
size_t cxpd_elem_children(cxpd_input *input, size_t unit, size_t scope, size_t *out, size_t capacity);
/* The scope element of a code object, CXPD_NO_ELEMENT none. */
size_t cxpd_elem_for_code(cxpd_input *input, size_t unit, size_t code);
/* Readable ("field\tvalue" lines) or JSON description of an element. */
cxpd_status cxpd_elem_info(cxpd_input *input, size_t unit, size_t element, int json, cxpd_text *out);
/* One line per element: GUID, kind, path, references, line. */
cxpd_status cxpd_elem_list(cxpd_input *input, size_t unit, int json, cxpd_text *out);

/* Edits. message receives "error: ..." lines for a refusal (CXPD_INVALID)
 * and "warning: ..." lines for what the edit cannot reach (other modules,
 * attribute uses, strings). Element indexes stay valid for the same GUID
 * after a successful edit only through cxpd_elem_find. */
cxpd_status cxpd_elem_rename_check(cxpd_input *input, size_t unit, size_t element, const char *name, cxpd_text *message);
cxpd_status cxpd_elem_rename(cxpd_input *input, size_t unit, size_t element, const char *name, cxpd_text *message);
/* Annotation of a parameter or variable, return annotation of a function;
 * NULL or "" removes it. */
cxpd_status cxpd_elem_set_type(cxpd_input *input, size_t unit, size_t element, const char *type, cxpd_text *message);
cxpd_status cxpd_elem_set_return_type(cxpd_input *input, size_t unit, size_t function, const char *type, cxpd_text *message);
/* Default value of a parameter; NULL or "" removes it. */
cxpd_status cxpd_elem_set_default(cxpd_input *input, size_t unit, size_t parameter, const char *value, cxpd_text *message);
/* Adds a parameter to a function (positional, or keyword-only); type and
 * default may be NULL. */
cxpd_status cxpd_elem_add_parameter(cxpd_input *input, size_t unit, size_t function, const char *name, const char *type, const char *default_value,
                                    int keyword_only, cxpd_text *message);
/* Removes an unused parameter that no call in the unit passes. */
cxpd_status cxpd_elem_remove_parameter(cxpd_input *input, size_t unit, size_t parameter, cxpd_text *message);

/* Edits made to a unit's source; revert restores the decompiled source. */
int cxpd_unit_edited(const cxpd_input *input, size_t unit);
size_t cxpd_unit_edit_count(const cxpd_input *input, size_t unit);
cxpd_status cxpd_unit_revert(cxpd_input *input, size_t unit);

/* Self-check of a unit's model: every reference covers its name in the
 * source, GUIDs are unique, scopes nest. Returns the number of problems and
 * describes them in out (may be NULL). */
size_t cxpd_elem_validate(cxpd_input *input, size_t unit, cxpd_text *out);

/* The xxdecompiler intermediate language of a unit (the classified line
 * list the Python backend renders), one node per line:
 * "KIND     |indent|text". Needs the unit's .pyc bytes. */
cxpd_status cxpd_unit_il(cxpd_input *input, size_t unit, cxpd_text *out);
/* xxbyte's own container listing of the unit (xxbyte_disasm_file). */
cxpd_status cxpd_unit_xxbyte_listing(cxpd_input *input, size_t unit, cxpd_text *out);

#ifdef __cplusplus
}
#endif
#endif
