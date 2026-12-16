cmake_minimum_required(VERSION 3.21)
project(CXPythonDecompiler VERSION 0.1.0 DESCRIPTION "Python bytecode decompiler: console, terminal and native viewer" LANGUAGES C)

include(CTest)
include(GNUInstallDirs)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

option(CXPYTHONDECOMPILER_BUILD_CONSOLE "Build the console decompiler" ON)
option(CXPYTHONDECOMPILER_BUILD_TUI "Build the terminal viewer" ON)
option(CXPYTHONDECOMPILER_BUILD_GUI "Build the native desktop viewer" ON)
if(NOT CXPYTHONDECOMPILER_BUILD_CONSOLE AND NOT CXPYTHONDECOMPILER_BUILD_TUI AND NOT CXPYTHONDECOMPILER_BUILD_GUI)
    message(FATAL_ERROR "Enable at least one CXPythonDecompiler frontend")
endif()

set(_cxpd_dependencies "${CMAKE_CURRENT_SOURCE_DIR}/../_mylibs")
if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/dep")
    set(_cxpd_dependencies "${CMAKE_CURRENT_SOURCE_DIR}/dep")
endif()
set(XXDECOMPILER_SOURCE_DIR "${_cxpd_dependencies}/xxdecompiler" CACHE PATH "xxdecompiler checkout")
set(XXDECOMPILER_XXFCLIB_SOURCE_DIR "${_cxpd_dependencies}/xxfclib" CACHE PATH "xxfclib checkout")
set(XXDECOMPILER_XXBYTE_SOURCE_DIR "${_cxpd_dependencies}/xxbyte" CACHE PATH "xxbyte checkout")
set(XXWIDGETS_SOURCE_DIR "${_cxpd_dependencies}/xxwidgets" CACHE PATH "xxwidgets checkout")
set(XXFCLIB_SOURCE_DIR "${XXDECOMPILER_XXFCLIB_SOURCE_DIR}" CACHE PATH "xxfclib checkout shared by xxdecompiler and xxwidgets")
set(XXSYMBOLS_SOURCE_DIR "${_cxpd_dependencies}/xxsymbols" CACHE PATH "xxsymbols checkout (.pyc symbols and lines)")
# xxfclib sources (relative to xxfclib) of the readers xxsymbols' query module
# links, found by linking; the bytecode profile has none of them.
set(CXPYTHONDECOMPILER_XXSYMBOLS_XXFC_SOURCES
    src/algo/zstd/xx_zstd.c
    src/algo/zstd/xx_zstd_dec.c
    src/algo/entropy/xx_entropy.c
    src/algo/entropy/platforms/xx_entropy_sse2.c
    src/algo/entropy/platforms/xx_entropy_avx2.c
    src/algo/entropy/platforms/xx_entropy_neon.c
    src/buf/xx_buf_text.c
    src/json/xx_json_writer.c
    src/list/xx_u64_set.c
    src/memory/xx_arena.c
    src/memory/xx_mem_array.c
    src/formats/executable/dwarf/xx_dwarf.c
    src/formats/executable/dwarf/xx_dwarf_loclists.c
    src/formats/executable/dwarf/xx_query_cfi.c
    src/formats/executable/dwarf/xx_query_ranges.c
    src/formats/executable/elf/xx_query_debuglink.c
    src/formats/executable/elf/xx_query_elf_symbols.c
    src/formats/executable/macho/xx_query_macho_symbols.c
    src/formats/executable/macho/xx_query_uuid.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_decode.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_portable.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_dump.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_lines.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_names.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_portable_dump.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_srcs.c
    src/formats/executable/microsoft_pdb/xx_microsoft_pdb_syms.c
    src/formats/executable/microsoft_pdb/xx_query_portable.c
    src/formats/executable/pe/xx_query_pe_unwind.c)

# xxdecompiler: only the CPython backend; it brings xxbyte (CPython decoder)
# and the static "bytecode" profile of xxfclib.
if(NOT TARGET xxdecompiler::xxdecompiler)
    foreach(backend DEX DOTNET JAVA SCRIPTS MACHINES X86 ARM)
        set(XXDECOMPILER_ENABLE_${backend} OFF CACHE BOOL "Enable ${backend} backend")
    endforeach()
    set(XXDECOMPILER_ENABLE_PYTHON ON CACHE BOOL "Enable PYTHON backend")
    set(XXDECOMPILER_BUILD_CLI OFF CACHE BOOL "Build upstream console")
    set(XXDECOMPILER_BUILD_TESTS OFF CACHE BOOL "Build upstream tests")
    set(XXDECOMPILER_INSTALL OFF CACHE BOOL "Install upstream development libraries")
    set(XXFC_STATIC_NO_CRT OFF CACHE BOOL "Use hosted C runtime")
    set(XXFC_BUILD_TESTS OFF CACHE BOOL "Build dependency tests")
    set(XXFC_BUILD_SAMPLES OFF CACHE BOOL "Build dependency samples")
    # The widget library uses the program's one xxfclib (no duplicate xx_io
    # slices). The focused xxfclib profile takes these extra runtime sources
    # through its documented widget hook, as its native_emul profile does.
    if(CXPYTHONDECOMPILER_BUILD_TUI OR CXPYTHONDECOMPILER_BUILD_GUI)
        set(XXFC_EMUL_WIDGET_SOURCES src/io/xx_io_process.c src/threads/xx_threads.c src/scan/xx_scan_color.c)
        if(WIN32)
            list(APPEND XXFC_EMUL_WIDGET_SOURCES src/threads/platforms/xx_threads_windows.c)
        else()
            list(APPEND XXFC_EMUL_WIDGET_SOURCES src/threads/platforms/xx_threads_posix.c)
        endif()
    endif()
    # xxsymbols (below) is used only through its .pyc provider, but its query
    # module links every native provider (PDB, DWARF, ELF/COFF/Mach-O symbol
    # tables, PE unwind): the focused profile takes those readers through the
    # same hook. See cxpythondecompiler_xxsymbols_shim.c for the one function
    # this list deliberately leaves out.
    list(APPEND XXFC_EMUL_WIDGET_SOURCES ${CXPYTHONDECOMPILER_XXSYMBOLS_XXFC_SOURCES})
    if(NOT TARGET xxfclib::xxfclib)
        set(XXFC_BUILD_PROFILE bytecode CACHE STRING "xxfclib profile" FORCE)
        set(BUILD_SHARED_LIBS OFF)
        add_subdirectory("${XXDECOMPILER_XXFCLIB_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/deps/xxfclib" EXCLUDE_FROM_ALL)
    endif()
    # xxdecompiler_mode.c names the default decode mode of every family, so
    # xxbyte must carry those decoders' headers even though only the CPython
    # backend is compiled (a Python-only xxdecompiler does not compile).
    if(NOT TARGET xxbyte::xxbyte)
        set(XXBYTE_FAMILIES PYTHON JAVA DOTNET DEX VB LUA LUAJIT NSIS IFPS YARV AVM2 WASM EBPF EVM EBC)
        set(XXBYTE_BUILD_CLI OFF CACHE BOOL "" FORCE)
        set(XXBYTE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(XXBYTE_INSTALL OFF CACHE BOOL "" FORCE)
        set(XXBYTE_XXFCLIB_SOURCE_DIR "${XXDECOMPILER_XXFCLIB_SOURCE_DIR}" CACHE PATH "xxfclib checkout")
        add_subdirectory("${XXDECOMPILER_XXBYTE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/deps/xxbyte" EXCLUDE_FROM_ALL)
    endif()
    add_subdirectory("${XXDECOMPILER_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/deps/xxdecompiler" EXCLUDE_FROM_ALL)
endif()

# xxsymbols: the CPython .pyc query provider (symbols = code objects, lines
# from co_positions/co_lines). It reuses this program's xxfclib and xxbyte
# targets (added above), so neither is built twice; no networking.
if(NOT TARGET xxsymbols::xxsymbols)
    if(NOT EXISTS "${XXSYMBOLS_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Set XXSYMBOLS_SOURCE_DIR to the xxsymbols checkout")
    endif()
    function(cxpythondecompiler_add_symbols)
        set(BUILD_SHARED_LIBS OFF)
        set(XXSYMBOLS_BUILD_BOTH OFF)
        set(XXSYMBOLS_BUILD_TESTS OFF)
        set(XXSYMBOLS_INSTALL OFF)
        set(XXSYMBOLS_BUILD_FRONTENDS OFF)
        set(XXSYMBOLS_OOM_TESTS OFF)
        set(XXSYMBOLS_WITH_PYTHON ON)
        set(XXSYMBOLS_WITH_NET OFF)
        set(XXSYMBOLS_XXFCLIB_TARGET xxfclib::xxfclib)
        set(XXSYMBOLS_XXFCLIB_SOURCE_DIR "${XXDECOMPILER_XXFCLIB_SOURCE_DIR}")
        set(XXSYMBOLS_XXBYTE_SOURCE_DIR "${XXDECOMPILER_XXBYTE_SOURCE_DIR}")
        add_subdirectory("${XXSYMBOLS_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/deps/xxsymbols" EXCLUDE_FROM_ALL)
    endfunction()
    cxpythondecompiler_add_symbols()
endif()

function(cxpythondecompiler_configure target)
    target_compile_features(${target} PRIVATE c_std_11)
    target_compile_definitions(${target} PRIVATE CXPYTHONDECOMPILER_VERSION="${PROJECT_VERSION}")
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        target_compile_definitions(${target} PRIVATE _FILE_OFFSET_BITS=64)
        if(UNIX)
            target_compile_definitions(${target} PRIVATE _POSIX_C_SOURCE=200809L)
        endif()
    endif()
endfunction()

add_library(cxpythondecompiler_core STATIC src/core.c src/core.h)
target_include_directories(cxpythondecompiler_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(cxpythondecompiler_core PUBLIC xxdecompiler::xxdecompiler xxsymbols::xxsymbols xxbyte::xxbyte xxfclib::xxfclib)
cxpythondecompiler_configure(cxpythondecompiler_core)
# Without xxfclib's content detector the shim stands in for the one detector
# function xxsymbols' ripper object names (see the file). It goes into the
# xxfclib archive itself, which every linker reads after xxsymbols.
get_target_property(_cxpd_xxfc xxfclib::xxfclib ALIASED_TARGET)
if(NOT _cxpd_xxfc)
    set(_cxpd_xxfc xxfclib::xxfclib)
endif()
get_target_property(_cxpd_xxfc_imported ${_cxpd_xxfc} IMPORTED)
if(NOT _cxpd_xxfc_imported)
    get_target_property(_cxpd_xxfc_sources ${_cxpd_xxfc} SOURCES)
    list(FILTER _cxpd_xxfc_sources INCLUDE REGEX "xx_format_detect_device[.]c$")
    if(NOT _cxpd_xxfc_sources)
        target_sources(${_cxpd_xxfc} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/cxpythondecompiler_xxsymbols_shim.c")
    endif()
endif()

set(_cxpd_frontends)
if(CXPYTHONDECOMPILER_BUILD_CONSOLE)
    add_executable(CXPythonDecompiler src/cli.c)
    set_target_properties(CXPythonDecompiler PROPERTIES OUTPUT_NAME cxpythondecompiler)
    target_link_libraries(CXPythonDecompiler PRIVATE cxpythondecompiler_core)
    if(WIN32)
        target_link_libraries(CXPythonDecompiler PRIVATE shell32)
    endif()
    cxpythondecompiler_configure(CXPythonDecompiler)
    list(APPEND _cxpd_frontends CXPythonDecompiler)
endif()

if(CXPYTHONDECOMPILER_BUILD_TUI OR CXPYTHONDECOMPILER_BUILD_GUI)
    if(NOT TARGET xxwidgets::xxwidgets)
        if(NOT EXISTS "${XXWIDGETS_SOURCE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR "Set XXWIDGETS_SOURCE_DIR to the xxwidgets checkout")
        endif()
        function(cxpythondecompiler_add_widgets)
            set(BUILD_SHARED_LIBS OFF)
            set(XXWIDGETS_BUILD_EXAMPLES OFF)
            set(XXWIDGETS_BUILD_TESTS OFF)
            set(XXWIDGETS_BUILD_SETTINGS OFF)
            set(XXWIDGETS_BUILD_INSPECTORS OFF)
            set(XXWIDGETS_USE_XXFCLIB_TARGET ON)
            set(XXWIDGETS_XXFCLIB_DIR "${XXFCLIB_SOURCE_DIR}")
            if(NOT CXPYTHONDECOMPILER_BUILD_GUI)
                # Its CMake 3.20 cache semantics can remove a normal binding.
                if(DEFINED CACHE{XXWIDGETS_NATIVE_BACKEND})
                    set(_saved_backend "$CACHE{XXWIDGETS_NATIVE_BACKEND}")
                    set(_had_backend ON)
                endif()
                set(XXWIDGETS_NATIVE_BACKEND none CACHE STRING "Native xxwidgets backend" FORCE)
            elseif(XXWIDGETS_NATIVE_BACKEND STREQUAL "none")
                message(FATAL_ERROR "CXPYTHONDECOMPILER_BUILD_GUI needs a native xxwidgets backend")
            endif()
            add_subdirectory("${XXWIDGETS_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/deps/xxwidgets" EXCLUDE_FROM_ALL)
            if(NOT CXPYTHONDECOMPILER_BUILD_GUI)
                if(_had_backend)
                    set(XXWIDGETS_NATIVE_BACKEND "${_saved_backend}" CACHE STRING "Native xxwidgets backend" FORCE)
                else()
                    unset(XXWIDGETS_NATIVE_BACKEND CACHE)
                endif()
            endif()
        endfunction()
        cxpythondecompiler_add_widgets()
    endif()
    add_library(cxpythondecompiler_ui STATIC src/ui.c src/ui.h)
    target_link_libraries(cxpythondecompiler_ui PUBLIC cxpythondecompiler_core xxwidgets::xxwidgets)
    if(WIN32)
        target_link_libraries(cxpythondecompiler_ui PUBLIC shell32)
    endif()
    cxpythondecompiler_configure(cxpythondecompiler_ui)
    if(CXPYTHONDECOMPILER_BUILD_TUI)
        add_executable(CXPythonDecompilerTUI src/tui.c)
        set_target_properties(CXPythonDecompilerTUI PROPERTIES OUTPUT_NAME cxpythondecompiler-tui)
        target_link_libraries(CXPythonDecompilerTUI PRIVATE cxpythondecompiler_ui)
        cxpythondecompiler_configure(CXPythonDecompilerTUI)
        list(APPEND _cxpd_frontends CXPythonDecompilerTUI)
    endif()
    if(CXPYTHONDECOMPILER_BUILD_GUI)
        add_executable(CXPythonDecompilerGUI WIN32 MACOSX_BUNDLE src/gui.c)
        set_target_properties(CXPythonDecompilerGUI PROPERTIES
            OUTPUT_NAME cxpythondecompiler-gui
            MACOSX_BUNDLE_BUNDLE_NAME CXPythonDecompiler
            MACOSX_BUNDLE_GUI_IDENTIFIER org.horsicq.CXPythonDecompiler
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")
        target_link_libraries(CXPythonDecompilerGUI PRIVATE cxpythondecompiler_ui)
        if(WIN32 AND NOT MSVC)
            target_link_options(CXPythonDecompilerGUI PRIVATE -municode) # wWinMain
        endif()
        cxpythondecompiler_configure(CXPythonDecompilerGUI)
        list(APPEND _cxpd_frontends CXPythonDecompilerGUI)
    endif()
endif()

install(TARGETS ${_cxpd_frontends}
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    BUNDLE DESTINATION .)
install(FILES README.md LICENSE
    DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/CXPythonDecompiler")
foreach(_lib xxdecompiler xxbyte xxdemangle xxfclib xxsymbols)
    if(EXISTS "${_cxpd_dependencies}/${_lib}/LICENSE")
        install(FILES "${_cxpd_dependencies}/${_lib}/LICENSE"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/CXPythonDecompiler/licenses" RENAME ${_lib}-LICENSE)
    endif()
endforeach()
if(CXPYTHONDECOMPILER_BUILD_TUI OR CXPYTHONDECOMPILER_BUILD_GUI)
    install(FILES "${XXWIDGETS_SOURCE_DIR}/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/CXPythonDecompiler/licenses" RENAME xxwidgets-LICENSE)
endif()

if(BUILD_TESTING)
    set(CXPYTHONDECOMPILER_FIXTURES "${XXDECOMPILER_SOURCE_DIR}/tests/python/fixtures/compiled"
        CACHE PATH "Real compiled .pyc fixtures (py310..py313)")
    set(CXPYTHONDECOMPILER_PYTHON "C:/Python313/python.exe" CACHE FILEPATH "Python for the console and GUI test scripts")
    if(NOT EXISTS "${CXPYTHONDECOMPILER_PYTHON}")
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            set(CXPYTHONDECOMPILER_PYTHON "${Python3_EXECUTABLE}" CACHE FILEPATH "" FORCE)
        endif()
    endif()
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/test_core.c")
        add_executable(cxpythondecompiler_core_tests private_tests/test_core.c)
        target_link_libraries(cxpythondecompiler_core_tests PRIVATE cxpythondecompiler_core)
        cxpythondecompiler_configure(cxpythondecompiler_core_tests)
        add_test(NAME cxpythondecompiler.core COMMAND cxpythondecompiler_core_tests "${CXPYTHONDECOMPILER_FIXTURES}")
        set_tests_properties(cxpythondecompiler.core PROPERTIES WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/tests" TIMEOUT 120)
    endif()
    if(CXPYTHONDECOMPILER_BUILD_CONSOLE)
        add_test(NAME cxpythondecompiler.help COMMAND CXPythonDecompiler --help)
        set_tests_properties(cxpythondecompiler.help PROPERTIES PASS_REGULAR_EXPRESSION "Usage: cxpythondecompiler")
        add_test(NAME cxpythondecompiler.version COMMAND CXPythonDecompiler --version)
        set_tests_properties(cxpythondecompiler.version PROPERTIES PASS_REGULAR_EXPRESSION "cxpythondecompiler ${PROJECT_VERSION}")
        add_test(NAME cxpythondecompiler.usage COMMAND CXPythonDecompiler --no-such-option)
        set_tests_properties(cxpythondecompiler.usage PROPERTIES WILL_FAIL ON)
        if(EXISTS "${CXPYTHONDECOMPILER_PYTHON}" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/cli.py")
            add_test(NAME cxpythondecompiler.cli COMMAND "${CXPYTHONDECOMPILER_PYTHON}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/cli.py" "$<TARGET_FILE:CXPythonDecompiler>"
                "${CXPYTHONDECOMPILER_FIXTURES}" "${CMAKE_BINARY_DIR}/tests/cli")
            set_tests_properties(cxpythondecompiler.cli PROPERTIES TIMEOUT 300)
        endif()
    endif()
    if(CXPYTHONDECOMPILER_BUILD_TUI)
        add_test(NAME cxpythondecompiler.tui.version COMMAND CXPythonDecompilerTUI --version)
        set_tests_properties(cxpythondecompiler.tui.version PROPERTIES PASS_REGULAR_EXPRESSION "cxpythondecompiler-tui ${PROJECT_VERSION}")
    endif()
    # The terminal viewer needs a real terminal; it is exercised by hand and,
    # on POSIX hosts, could be driven through a pseudo-terminal. No Windows
    # sibling has an automated TUI test either (see README).
    if(CXPYTHONDECOMPILER_BUILD_GUI AND (APPLE OR WIN32 OR DEFINED ENV{DISPLAY}))
        if(EXISTS "${CXPYTHONDECOMPILER_PYTHON}" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/gui.py")
            add_test(NAME cxpythondecompiler.gui COMMAND "${CXPYTHONDECOMPILER_PYTHON}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/gui.py" "$<TARGET_FILE:CXPythonDecompilerGUI>"
                "${CXPYTHONDECOMPILER_FIXTURES}" "${CMAKE_BINARY_DIR}/tests/gui")
        elseif(EXISTS "${CXPYTHONDECOMPILER_FIXTURES}/py313/definitions/closure.pyc")
            add_test(NAME cxpythondecompiler.gui COMMAND CXPythonDecompilerGUI --smoke-test
                "${CXPYTHONDECOMPILER_FIXTURES}/py313/definitions/closure.pyc")
        endif()
        if(TEST cxpythondecompiler.gui)
            set_tests_properties(cxpythondecompiler.gui PROPERTIES TIMEOUT 120)
        endif()
    endif()
endif()
