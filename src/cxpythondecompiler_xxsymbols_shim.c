/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
/* Link shim for xxsymbols over xxfclib's focused "bytecode" profile.
 *
 * xxsymbols defines xxsym_free (needed by every query consumer) in the same
 * object as its PDB ripper's file-information helper, which names the file
 * type through xx_format_get_file_type_device: xxfclib's whole content
 * detector (src/formats/detection, thousands of format readers). This program
 * reads .pyc files through the query API only (source mask PYC) and never
 * calls the ripper, so the detector is replaced here by "unknown" instead of
 * linking every format reader. CMake compiles this file only when the xxfclib
 * target lacks the real detector, so it can never shadow it. */
#include <xxfclib/formats/xx_format.h>

xx_file_type_t xx_format_get_file_type_device(xx_io_device *dev)
{
    (void)dev;
    return XX_FILE_TYPE_UNKNOWN;
}
