cmake_minimum_required(VERSION 3.21)
# release_version.txt is shared by the programs and packaging scripts.
file(READ "${CMAKE_CURRENT_LIST_DIR}/release_version.txt" _cxpkg_release_version)
# Match the entire raw file before trimming, so scripts reading its first line
# see the same version. Components use canonical decimal spelling.
if(NOT "${_cxpkg_release_version}" MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)(\r?\n)?$")
    message(FATAL_ERROR "release_version.txt must contain only MAJOR.MINOR.PATCH with an optional final newline and no leading zeros")
endif()
string(STRIP "${_cxpkg_release_version}" _cxpkg_release_version)

project(CXPythonDecompiler VERSION ${_cxpkg_release_version} DESCRIPTION "Python bytecode decompiler: console, terminal and native viewer" LANGUAGES C)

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
    # xxsymbols: PYTHON-only (below); its core needs the arena, growable arrays and threads.
    list(APPEND XXFC_EMUL_WIDGET_SOURCES src/memory/xx_arena.c src/memory/xx_mem_array.c src/threads/xx_threads.c)
    if(WIN32)
        list(APPEND XXFC_EMUL_WIDGET_SOURCES src/threads/platforms/xx_threads_windows.c)
    else()
        list(APPEND XXFC_EMUL_WIDGET_SOURCES src/threads/platforms/xx_threads_posix.c)
    endif()
    list(REMOVE_DUPLICATES XXFC_EMUL_WIDGET_SOURCES)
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
        foreach(_backend PDB DWARF SYMTAB PORTABLE_PDB UNWIND)
            set(XXSYMBOLS_WITH_${_backend} OFF)
        endforeach()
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

add_library(cxpythondecompiler_core STATIC src/core.c src/core.h src/elements.c src/elements.h src/core_private.h)
target_include_directories(cxpythondecompiler_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(cxpythondecompiler_core PUBLIC xxdecompiler::xxdecompiler xxsymbols::xxsymbols xxbyte::xxbyte xxfclib::xxfclib)
cxpythondecompiler_configure(cxpythondecompiler_core)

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

include(packaging/icons.cmake)

install(TARGETS ${_cxpd_frontends}
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    BUNDLE DESTINATION .)
install(FILES README.md LICENSE
    DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/CXPythonDecompiler")
foreach(_lib xxdecompiler xxbyte xxdemangle xxfclib xxsymbols)
    if(_lib STREQUAL "xxdecompiler")
        set(_cxpkg_license_dir "${XXDECOMPILER_SOURCE_DIR}")
    elseif(_lib STREQUAL "xxbyte")
        set(_cxpkg_license_dir "${XXDECOMPILER_XXBYTE_SOURCE_DIR}")
    elseif(_lib STREQUAL "xxfclib")
        set(_cxpkg_license_dir "${XXDECOMPILER_XXFCLIB_SOURCE_DIR}")
    elseif(_lib STREQUAL "xxsymbols")
        set(_cxpkg_license_dir "${XXSYMBOLS_SOURCE_DIR}")
    else()
        get_filename_component(_cxpkg_license_dir "${XXDECOMPILER_SOURCE_DIR}/../${_lib}" ABSOLUTE)
    endif()
    if(EXISTS "${_cxpkg_license_dir}/LICENSE")
        install(FILES "${_cxpkg_license_dir}/LICENSE"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/CXPythonDecompiler/licenses" RENAME ${_lib}-LICENSE)
    endif()
endforeach()
unset(_cxpkg_license_dir)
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
        # --table Markdown tables of --list/--symbols/--lines/--info against --json,
        # exit codes, truncated and damaged copies.
        if(EXISTS "${CXPYTHONDECOMPILER_PYTHON}" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/tables.py")
            add_test(NAME cxpythondecompiler.tables COMMAND "${CXPYTHONDECOMPILER_PYTHON}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/tables.py" "$<TARGET_FILE:CXPythonDecompiler>"
                "${CXPYTHONDECOMPILER_FIXTURES}" "${CMAKE_BINARY_DIR}/tests/tables")
            set_tests_properties(cxpythondecompiler.tables PROPERTIES TIMEOUT 900)
        endif()
        if(EXISTS "${CXPYTHONDECOMPILER_PYTHON}" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/elements.py")
            add_test(NAME cxpythondecompiler.elements COMMAND "${CXPYTHONDECOMPILER_PYTHON}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/elements.py" "$<TARGET_FILE:CXPythonDecompiler>"
                "${CXPYTHONDECOMPILER_FIXTURES}")
            set_tests_properties(cxpythondecompiler.elements PROPERTIES TIMEOUT 300)
        endif()
    endif()
    if(CXPYTHONDECOMPILER_BUILD_TUI)
        add_test(NAME cxpythondecompiler.tui.version COMMAND CXPythonDecompilerTUI --version)
        set_tests_properties(cxpythondecompiler.tui.version PROPERTIES PASS_REGULAR_EXPRESSION "cxpythondecompiler-tui ${PROJECT_VERSION}")
    endif()
    # The terminal viewer needs a real terminal: on POSIX hosts tui.py drives
    # it through pseudo-terminals. Windows has no automated TUI test (see README).
    if(CXPYTHONDECOMPILER_BUILD_TUI AND UNIX AND EXISTS "${CXPYTHONDECOMPILER_PYTHON}"
       AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/tui.py")
        add_test(NAME cxpythondecompiler.tui COMMAND "${CXPYTHONDECOMPILER_PYTHON}" -I -B
            "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/tui.py" "$<TARGET_FILE:CXPythonDecompilerTUI>"
            "${CXPYTHONDECOMPILER_FIXTURES}" "${CMAKE_BINARY_DIR}/tests/tui")
        set_tests_properties(cxpythondecompiler.tui PROPERTIES TIMEOUT 300)
    endif()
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
        # Every control, menu item, shortcut and dialog driven from outside, in
        # a private window station (nothing appears on the desktop).
        if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND EXISTS "${CXPYTHONDECOMPILER_PYTHON}"
           AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/gui_elements.py")
            add_test(NAME cxpythondecompiler.gui.elements COMMAND "${CXPYTHONDECOMPILER_PYTHON}" -I -B
                "${CMAKE_CURRENT_SOURCE_DIR}/private_tests/gui_elements.py" "$<TARGET_FILE:CXPythonDecompilerGUI>"
                "${CXPYTHONDECOMPILER_FIXTURES}" "${CMAKE_BINARY_DIR}/tests/gui_elements")
            set_tests_properties(cxpythondecompiler.gui.elements PROPERTIES TIMEOUT 300)
        endif()
    endif()
endif()

set(_cxpkg_xxfclib_dir "${XXDECOMPILER_XXFCLIB_SOURCE_DIR}")
# Embedded format support retains these upstream notices.
foreach(_cxpkg_notice IN ITEMS LICENSE.UNICODE LICENSE.YARA-X)
    if(EXISTS "${_cxpkg_xxfclib_dir}/${_cxpkg_notice}")
        install(FILES "${_cxpkg_xxfclib_dir}/${_cxpkg_notice}"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/CXPythonDecompiler/licenses/xxfclib")
    endif()
endforeach()
foreach(_cxpkg_notice IN ITEMS
    src/algo/bzip2/LICENSE.bzip2
    src/algo/wavpack/LICENSE
    src/algo/packmp3/COPYING
    src/algo/packmp3/COPYING.LESSER
    src/algo/packmp3/PROVENANCE.md
    src/formats/archive/xpk_compressed_file/LICENSE.ancient
    src/die_engine/audio_db/LICENSE.DIE
    src/formats/filesystem/hfsplus/LICENSE.NetBSD
    src/formats/filesystem/hfsplus/LICENSE.Unicode
    src/formats/archive/cab/xx_cab_cp932.LICENSE
    src/formats/installer/fead/ZLIB_LICENSE.txt)
    if(EXISTS "${_cxpkg_xxfclib_dir}/${_cxpkg_notice}")
        get_filename_component(_cxpkg_notice_subdir "${_cxpkg_notice}" DIRECTORY)
        install(FILES "${_cxpkg_xxfclib_dir}/${_cxpkg_notice}"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/CXPythonDecompiler/licenses/xxfclib/${_cxpkg_notice_subdir}")
    endif()
endforeach()
unset(_cxpkg_xxfclib_dir)
unset(_cxpkg_notice)
unset(_cxpkg_notice_subdir)

# Bundle the MSVC release runtime with portable Windows packages.
if(MSVC)
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION "${CMAKE_INSTALL_BINDIR}")
    set(CMAKE_INSTALL_UCRT_LIBRARIES TRUE)
    include(InstallRequiredSystemLibraries)
endif()

# ---- Packaging (CPack) ------------------------------------------------------
# Windows: portable ZIP. Linux: TGZ, DEB and (with rpmbuild) RPM. macOS:
# DragNDrop disk image and TGZ. The scripts in packaging/<OS> drive these.
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _cxpkg_processor)
if(WIN32)
    if(CMAKE_GENERATOR_PLATFORM)
        string(TOLOWER "${CMAKE_GENERATOR_PLATFORM}" _cxpkg_arch)
    elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID MATCHES "^[Aa][Rr][Mm]64$")
        set(_cxpkg_arch "arm64")
    elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID MATCHES "^[Xx]64$")
        set(_cxpkg_arch "x64")
    elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID MATCHES "^[Xx]86$")
        set(_cxpkg_arch "win32")
    elseif(_cxpkg_processor MATCHES "arm64|aarch64")
        set(_cxpkg_arch "arm64")
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(_cxpkg_arch "x64")
    else()
        set(_cxpkg_arch "win32")
    endif()
    if(_cxpkg_arch STREQUAL "x64")
        set(_cxpkg_package_suffix "win64")
    elseif(_cxpkg_arch STREQUAL "arm64")
        set(_cxpkg_package_suffix "winarm64")
    else()
        set(_cxpkg_package_suffix "win32")
    endif()
    set(CPACK_GENERATOR "ZIP")
    set(CPACK_PACKAGE_FILE_NAME
        "cxpythondecompiler_${_cxpkg_package_suffix}_portable_${PROJECT_VERSION}")
    unset(_cxpkg_arch)
    unset(_cxpkg_package_suffix)
elseif(APPLE)
    if("arm64" IN_LIST CMAKE_OSX_ARCHITECTURES AND "x86_64" IN_LIST CMAKE_OSX_ARCHITECTURES)
        set(_cxpkg_processor "universal2")
    elseif(CMAKE_OSX_ARCHITECTURES)
        string(JOIN "-" _cxpkg_processor ${CMAKE_OSX_ARCHITECTURES})
    endif()
    set(CPACK_GENERATOR "DragNDrop;TGZ")
    set(CPACK_PACKAGE_FILE_NAME
        "cxpythondecompiler_macos_${_cxpkg_processor}_${PROJECT_VERSION}")
    set(CPACK_DMG_VOLUME_NAME "CXPythonDecompiler ${PROJECT_VERSION}")
else()
    set(CPACK_GENERATOR "TGZ;DEB")
    find_program(_cxpkg_rpmbuild rpmbuild)
    if(_cxpkg_rpmbuild)
        list(APPEND CPACK_GENERATOR "RPM")
    endif()
    unset(_cxpkg_rpmbuild CACHE)
    set(CPACK_PACKAGE_FILE_NAME
        "cxpythondecompiler_linux_${_cxpkg_processor}_${PROJECT_VERSION}")
endif()
unset(_cxpkg_processor)

set(CPACK_PACKAGE_NAME "cxpythondecompiler")
set(CPACK_PACKAGE_VENDOR "hors")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "CXPythonDecompiler - Python bytecode decompiler: console, terminal and native viewer")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/horsicq")
set(CPACK_PACKAGE_CONTACT "hors <horsicq@gmail.com>")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "CXPythonDecompiler")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
if(MSVC)
    # Keep MSVC executables intact; a host GNU strip may rewrite PE headers.
    set(CPACK_STRIP_FILES OFF)
else()
    set(CPACK_STRIP_FILES ON)
endif()
set(CPACK_DEBIAN_PACKAGE_SECTION "devel")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_RPM_PACKAGE_LICENSE "MIT")
set(CPACK_RPM_PACKAGE_GROUP "Development/Tools")
set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
set(CPACK_SOURCE_GENERATOR "TGZ")
set(CPACK_SOURCE_IGNORE_FILES "/build/;/\\.git/;/release/;__pycache__")
include(CPack)
