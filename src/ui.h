/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXPYTHONDECOMPILER_UI_H
#define CXPYTHONDECOMPILER_UI_H
#include <xxwidgets/xxwidgets.h>
/* The viewer window shared by the native GUI and the terminal UI. */
int cxpythondecompiler_ui_run(int argc, char **argv, xxwidgets_backend backend);
#ifdef _WIN32
int cxpythondecompiler_ui_windows_arguments(int *argc, char ***argv);
void cxpythondecompiler_ui_free_arguments(int argc, char **argv);
#endif
#endif
