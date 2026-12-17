/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* Between core.c (units) and elements.c (the element model of a unit's
 * source). Not part of the public API. */
#ifndef CXPYTHONDECOMPILER_CORE_PRIVATE_H
#define CXPYTHONDECOMPILER_CORE_PRIVATE_H

#include "core.h"

/* Names of one code object as the bytecode lists them. */
typedef struct cxpd_facts {
    size_t code;
    char *qualname;
    char **locals; /* co_varnames (3.11+: locals-plus names that are not free) */
    size_t local_count;
    char **cells; /* co_cellvars (3.11+: cell kinds) */
    size_t cell_count;
    char **frees; /* co_freevars */
    size_t free_count;
    char **names; /* co_names */
    size_t name_count;
    int argcount, posonly, kwonly;
    uint32_t flags;
} cxpd_facts;

/* core.c */
cxpd_status cxpd__unit_facts(cxpd_input *input, size_t unit, cxpd_facts **facts, size_t *count);
void cxpd__facts_free(cxpd_facts *facts, size_t count);
void **cxpd__unit_model(cxpd_input *input, size_t unit);
/* Replaces the unit's source (takes ownership of source); the decompiled
 * source is kept for revert on the first edit. */
void cxpd__unit_set_source(cxpd_input *input, size_t unit, char *source, size_t size);
const char *cxpd__unit_original_source(const cxpd_input *input, size_t unit, size_t *size);
/* The unit's bytes: a whole .pyc, or a bare marshal blob (marshal set). */
const uint8_t *cxpd__unit_bytes(cxpd_input *input, size_t unit, size_t *size, int *marshal);

/* elements.c */
void cxpd__model_free(void *model);
/* Zero-based source line of a code object's definition from the model, -2
 * when the model does not know it. */
long cxpd__model_code_line(const void *model, size_t code);

#endif
