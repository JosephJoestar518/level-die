# God Hand game layer (Level Die.exe) and the recompiled game code. Adapted from the Urban Reign port's src/CMakeLists.txt.

# GODHAND_ARCH: instruction set the compiler may use in the generated code (game code + VU1 AOT, the bulk of the build).
# SSE41 (default): one exe for every CPU with SSE4.1 (MSVC has no /arch:SSE4.2, so its own code stays SSE2 and the
# runtime's explicit SSE4.1 intrinsics still apply). AVX2: only to compare speed; the exe then needs an AVX2 CPU.
set(GODHAND_ARCH "SSE41" CACHE STRING "Instruction set of the generated code: SSE41 (default) or AVX2 (comparison only)")
set_property(CACHE GODHAND_ARCH PROPERTY STRINGS SSE41 AVX2)
if(GODHAND_ARCH STREQUAL "AVX2")
    set(GODHAND_ARCH_FLAG /arch:AVX2)
else()
    set(GODHAND_ARCH_FLAG "")
endif()

set(GODHAND_GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated")

# Compiles sources with clang-cl into MSVC-compatible objects (still linked by MSVC) and returns the objects in outVar.
# -ffp-contract=off keeps floating-point results exact; -fwrapv and -fno-strict-aliasing match what recompiled code expects.
set(GODHAND_RUNTIME_INCLUDE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/include")
set(GODHAND_CLANG_FLAGS /nologo /c /EHsc /O2 /MD /GS- /DNDEBUG /DWIN32 /D_WINDOWS -std:c++20 -w
    /clang:-O3 /clang:-ffp-contract=off /clang:-fwrapv /clang:-fno-strict-aliasing -mavx2
    -DGRAPHICS_API_OPENGL_33 -DPLATFORM_DESKTOP -DPS2X_ENABLE_IOP_RPC_TRACE=1 -DPS2_RUNTIME_LOGS=1
    "-I${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu"
    "-I${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/include"
    "-I${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/Kernel"
    "-I${CMAKE_BINARY_DIR}/_deps/raylib-src/src"
    "-I${CMAKE_BINARY_DIR}/_deps/raylib-src/src/external/glfw/include"
    "-I${CMAKE_SOURCE_DIR}/runtime/ps2xIOP/include"
    "-I${GODHAND_GENERATED_DIR}")
# usePch: compile with the precompiled header of godhand_clang_pch, which skips re-reading the headers for every file.
function(godhand_clang_objects outVar clangExe usePch)
    set(objects "")
    set(pchFlags "")
    set(pchDepends "")
    if(usePch)
        set(pchFlags "-I${CMAKE_CURRENT_BINARY_DIR}/clang_objects" /Yugodhand_clang_pch.h /FIgodhand_clang_pch.h
            "/Fp${CMAKE_CURRENT_BINARY_DIR}/clang_objects/godhand_clang_pch.pch")
        set(pchDepends "${CMAKE_CURRENT_BINARY_DIR}/clang_objects/godhand_clang_pch.pch")
    endif()
    foreach(source IN LISTS ARGN)
        get_filename_component(sourceName "${source}" NAME_WE)
        set(object "${CMAKE_CURRENT_BINARY_DIR}/clang_objects/${sourceName}.obj")
        add_custom_command(OUTPUT "${object}"
            COMMAND "${clangExe}" ${GODHAND_CLANG_FLAGS} ${GODHAND_CLANG_EXTRA} ${pchFlags} "/Fo${object}" "${source}"
            DEPENDS "${source}" ${pchDepends} VERBATIM)
        list(APPEND objects "${object}")
    endforeach()
    set(${outVar} ${objects} PARENT_SCOPE)
endfunction()
function(godhand_clang_pch clangExe)
    set(dir "${CMAKE_CURRENT_BINARY_DIR}/clang_objects")
    set(includes "")
    foreach(header IN ITEMS "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime_macros.h" "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime.h"
            "${GODHAND_GENERATED_DIR}/ps2_recompiled_functions.h" "${GODHAND_GENERATED_DIR}/ps2_recompiled_stubs.h"
            "${GODHAND_RUNTIME_INCLUDE}/ps2_syscalls.h" "${GODHAND_RUNTIME_INCLUDE}/ps2_stubs.h")
        string(APPEND includes "#include \"${header}\"\n")
    endforeach()
    file(WRITE "${dir}/godhand_clang_pch.h" "${includes}")
    file(WRITE "${dir}/godhand_clang_pch.cpp" "#include \"godhand_clang_pch.h\"\n")
    add_custom_command(OUTPUT "${dir}/godhand_clang_pch.pch"
        COMMAND "${clangExe}" ${GODHAND_CLANG_FLAGS} "-I${dir}" /Ycgodhand_clang_pch.h /FIgodhand_clang_pch.h
            "/Fp${dir}/godhand_clang_pch.pch" "/Fo${dir}/godhand_clang_pch.obj" "${dir}/godhand_clang_pch.cpp"
        DEPENDS "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime_macros.h" "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime.h" VERBATIM)
endfunction()
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/clang_objects")

# GODHAND_GAME_DLL=ON: the program for the public download, with no game code in it. The player's setup makes game.dll from
# their own disc (tools/gamekit) and godhand/game_library.cpp loads it.
option(GODHAND_GAME_DLL "Leave the game code out and load it from game.dll" OFF)
if(GODHAND_GAME_DLL)
    set(GODHAND_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/no_game_code")
elseif(NOT EXISTS "${GODHAND_GENERATED_DIR}/register_functions.cpp")
    if(GODHAND_BUILD_RECOMP)
        # Configure for building ps2_recomp only (build.py generate on a fresh tree): no godhand target yet.
        message(WARNING
            "Recompiled game code not found in ${GODHAND_GENERATED_DIR}; configuring without the godhand target.\n"
            "Build ps2_recomp, then run: python build.py generate")
        return()
    endif()
    message(FATAL_ERROR
        "Recompiled game code not found in ${GODHAND_GENERATED_DIR}.\n"
        "Put your own God Hand (USA) disc image in game/ and run: python build.py generate")
endif()

file(GLOB GODHAND_GENERATED_SOURCES CONFIGURE_DEPENDS "${GODHAND_GENERATED_DIR}/*.cpp")

set(GODHAND_HOST_SOURCES
    main.cpp
    godhand/button_prompt_sheets.cpp
    godhand/button_prompts.cpp
    godhand/crate_prompts.cpp
    godhand/splash.cpp
    godhand/call_profile.cpp
    godhand/call_trace.cpp
    godhand/movie_watchdog.cpp
    godhand/boss_rush.cpp
    godhand/cheats.cpp
    godhand/second_player.cpp
    godhand/engine_capture.cpp
    godhand/engine_textures.cpp
    godhand/engine_texture_pack.cpp
    godhand/netplay.cpp
    godhand/mod_menu.cpp
    godhand/lua_mods.cpp
    godhand/skin_voices.cpp
    godhand/function_hooks.cpp
    godhand/game_disc.cpp
    godhand/hang_dump.cpp
    godhand/hle_bindings.cpp
    godhand/host_window.cpp
    godhand/log.cpp
    godhand/prompt_art.cpp
    godhand/sha256.cpp
    godhand/thread_policy.cpp
)

# leveldie.ini (top level) is built into Level Die.exe as its default settings: godhand_generated/godhand/default_ini.h.
# The header is rewritten only when the text changes, so editing leveldie.ini rebuilds main.cpp alone.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/leveldie.ini")
file(READ "${CMAKE_SOURCE_DIR}/leveldie.ini" GODHAND_DEFAULT_INI)
string(LENGTH "${GODHAND_DEFAULT_INI}" GODHAND_DEFAULT_INI_LENGTH)
if(GODHAND_DEFAULT_INI_LENGTH GREATER 16000)
    message(FATAL_ERROR "leveldie.ini is ${GODHAND_DEFAULT_INI_LENGTH} bytes; MSVC string literals stop at 16380 (split it)")
endif()
if(GODHAND_DEFAULT_INI MATCHES "\\)GHINI\"")
    message(FATAL_ERROR "leveldie.ini must not contain )GHINI\" (the raw string delimiter)")
endif()
set(GODHAND_INI_HEADER "${CMAKE_CURRENT_BINARY_DIR}/godhand_generated/godhand/default_ini.h")
file(WRITE "${GODHAND_INI_HEADER}.tmp"
    "// Generated from leveldie.ini by src/CMakeLists.txt. Do not edit.\n"
    "#pragma once\n"
    "namespace godhand\n"
    "{\n"
    "    inline constexpr const char *kDefaultIni = R\"GHINI(${GODHAND_DEFAULT_INI})GHINI\";\n"
    "}\n")
file(COPY_FILE "${GODHAND_INI_HEADER}.tmp" "${GODHAND_INI_HEADER}" ONLY_IF_DIFFERENT)

# Does the runtime have ps2_host_display::setHeadless (LightVelox/PS2Recomp sotc-port 29d26f9)? The Urban Reign runtime
# (2fa53c4) does not; godhand/host_window.cpp then hides the raylib window itself.
file(STRINGS "${GODHAND_RUNTIME_INCLUDE}/runtime/ps2_display_options.h" GODHAND_SET_HEADLESS_DECL REGEX "void[ \t]+setHeadless[ \t]*\\(")
if(GODHAND_SET_HEADLESS_DECL)
    set(GODHAND_RUNTIME_HAS_SET_HEADLESS 1)
else()
    set(GODHAND_RUNTIME_HAS_SET_HEADLESS 0)
endif()
message(STATUS "God Hand: runtime setHeadless available: ${GODHAND_RUNTIME_HAS_SET_HEADLESS}")

# Reuse an already-built game code library when only host sources change (the full EE build is long).
set(GODHAND_GAME_CODE_LIBRARY "" CACHE FILEPATH "Reuse an unchanged generated EE library for host-only builds")
if(GODHAND_GAME_DLL)
    add_library(godhand_game_code INTERFACE)
elseif(GODHAND_GAME_CODE_LIBRARY)
    if(NOT EXISTS "${GODHAND_GAME_CODE_LIBRARY}")
        message(FATAL_ERROR "Cached generated EE library does not exist: ${GODHAND_GAME_CODE_LIBRARY}")
    endif()
    add_library(godhand_game_code STATIC IMPORTED)
    set_target_properties(godhand_game_code PROPERTIES IMPORTED_LOCATION "${GODHAND_GAME_CODE_LIBRARY}")
    target_include_directories(godhand_game_code INTERFACE "${GODHAND_GENERATED_DIR}")
    target_link_libraries(godhand_game_code INTERFACE ps2_runtime)
    # The huge-function sources live in a sibling library built next to it.
    get_filename_component(GODHAND_GAME_CODE_LIBRARY_DIR "${GODHAND_GAME_CODE_LIBRARY}" DIRECTORY)
    target_link_libraries(godhand_game_code INTERFACE "${GODHAND_GAME_CODE_LIBRARY_DIR}/godhand_game_code_huge.lib")
else()
    # /d2OptimizeHugeFunctions forces full optimization of functions MSVC would otherwise skip. Fine for most files, but
    # one huge function (Urban Reign: ~11k guest instructions, 2 MB of C++) ran over 40 minutes with it. Files above the
    # threshold go into godhand_game_code_huge, which keeps MSVC's default huge-function handling.
    set(GODHAND_HUGE_SOURCE_BYTES 900000 CACHE STRING "Generated files larger than this skip /d2OptimizeHugeFunctions")
    set(GODHAND_HUGE_SOURCES "")
    foreach(source IN LISTS GODHAND_GENERATED_SOURCES)
        file(SIZE "${source}" sourceBytes)
        if(sourceBytes GREATER GODHAND_HUGE_SOURCE_BYTES AND NOT source MATCHES "register_functions\\.cpp$")
            list(APPEND GODHAND_HUGE_SOURCES "${source}")
        endif()
    endforeach()
    if(GODHAND_HUGE_SOURCES)
        list(REMOVE_ITEM GODHAND_GENERATED_SOURCES ${GODHAND_HUGE_SOURCES})
    endif()
    list(LENGTH GODHAND_HUGE_SOURCES GODHAND_HUGE_COUNT)
    message(STATUS "God Hand: ${GODHAND_HUGE_COUNT} generated files over ${GODHAND_HUGE_SOURCE_BYTES} bytes go to godhand_game_code_huge")

    # An empty static library is an error in some generators: a stub source keeps it valid when no file is huge.
    set(GODHAND_HUGE_STUB "${CMAKE_CURRENT_BINARY_DIR}/godhand_generated/huge_stub.cpp")
    file(WRITE "${GODHAND_HUGE_STUB}.tmp" "// Keeps godhand_game_code_huge non-empty.\nnamespace godhand { int hugeStub() { return 0; } }\n")
    file(COPY_FILE "${GODHAND_HUGE_STUB}.tmp" "${GODHAND_HUGE_STUB}" ONLY_IF_DIFFERENT)
    add_library(godhand_game_code_huge STATIC ${GODHAND_HUGE_SOURCES} "${GODHAND_HUGE_STUB}")
    target_include_directories(godhand_game_code_huge PUBLIC "${GODHAND_GENERATED_DIR}")
    target_link_libraries(godhand_game_code_huge PUBLIC ps2_runtime)
    # Each huge file needs several GB in MSVC's pass 2; compiling them all at once runs out of heap (C1002).
    set(GODHAND_HUGE_JOBS 2 CACHE STRING "Concurrent compiles of the huge generated sources (Ninja)")
    set_property(GLOBAL APPEND PROPERTY JOB_POOLS godhand_huge=${GODHAND_HUGE_JOBS})
    set_property(TARGET godhand_game_code_huge PROPERTY JOB_POOL_COMPILE godhand_huge)
    if(MSVC)
        target_compile_options(godhand_game_code_huge PRIVATE /bigobj /fp:precise ${GODHAND_ARCH_FLAG} /GS- /W0)
        # Huge files that still compile in reasonable time with /d2OptimizeHugeFunctions (file names, ';'-separated).
        # Urban Reign listed three of its own here; God Hand's are not measured yet (TODO after the first build).
        set(GODHAND_HUGE_OPTIMIZED "" CACHE STRING "Huge generated files still compiled with /d2OptimizeHugeFunctions")
        foreach(source IN LISTS GODHAND_HUGE_SOURCES)
            get_filename_component(sourceName "${source}" NAME)
            if(sourceName IN_LIST GODHAND_HUGE_OPTIMIZED)
                set_source_files_properties("${source}" PROPERTIES COMPILE_OPTIONS "/d2OptimizeHugeFunctions")
            endif()
        endforeach()
    endif()

    # GODHAND_CODE_CLANG=<clang-cl.exe>: clang builds the game code except the start-up table and the huge files. Code
    # built by one compiler must not call a member function returning a vector built by the other: MSVC passes a hidden
    # result pointer and clang uses xmm0 (ps2xLoad128). Modules, the runtime and the huge files stay with MSVC.
    set(GODHAND_CODE_CLANG "" CACHE FILEPATH "clang-cl.exe for the recompiled game code: empty = the normal compiler")
    if(GODHAND_CODE_CLANG)
        set(GODHAND_CLANG_SOURCES ${GODHAND_GENERATED_SOURCES})
        list(FILTER GODHAND_CLANG_SOURCES EXCLUDE REGEX "register_functions\.cpp$")
        godhand_clang_pch("${GODHAND_CODE_CLANG}")
        godhand_clang_objects(GODHAND_CLANG_OBJECTS "${GODHAND_CODE_CLANG}" ON ${GODHAND_CLANG_SOURCES})
        add_library(godhand_game_code STATIC ${GODHAND_CLANG_OBJECTS} "${GODHAND_GENERATED_DIR}/register_functions.cpp")
    else()
        add_library(godhand_game_code STATIC ${GODHAND_GENERATED_SOURCES})
    endif()
    target_link_libraries(godhand_game_code PUBLIC godhand_game_code_huge)
    target_include_directories(godhand_game_code PUBLIC "${GODHAND_GENERATED_DIR}")
    target_link_libraries(godhand_game_code PUBLIC ps2_runtime)
    set_target_properties(godhand_game_code PROPERTIES UNITY_BUILD OFF)
    if(NOT GODHAND_CODE_CLANG)
        target_precompile_headers(godhand_game_code PRIVATE
            "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime_macros.h"
            "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime.h"
            "${GODHAND_GENERATED_DIR}/ps2_recompiled_functions.h"
            "${GODHAND_GENERATED_DIR}/ps2_recompiled_stubs.h"
            "${GODHAND_RUNTIME_INCLUDE}/ps2_syscalls.h"
            "${GODHAND_RUNTIME_INCLUDE}/ps2_stubs.h"
        )
    endif()
    if(MSVC)
        # No /GL here, ever: whole-program optimization over ~10k generated files blew up link time and memory (Urban
        # Reign docs/ROADMAP.md A4), and God Hand's own Release/LTCG link died in "Generating code" (STATUS_2026-10-16.md).
        target_compile_options(godhand_game_code PRIVATE /bigobj /fp:precise ${GODHAND_ARCH_FLAG} /GS- /d2OptimizeHugeFunctions /W0 /MP $<$<CONFIG:RelWithDebInfo>:/Ob2>)
        # One ~100k-line table initializer that runs once at startup: compiles in seconds without PCH/optimizer.
        set_source_files_properties("${GODHAND_GENERATED_DIR}/register_functions.cpp" PROPERTIES
            COMPILE_OPTIONS "/Od" SKIP_PRECOMPILE_HEADERS ON)
    endif()
endif()

# Recompiled SNR2 modules (God Hand's DLLs): 'python -I build.py modules <mod>' writes generated_modules/<mod>/ (the
# module's functions in namespace gh_<mod>, its header <mod>_functions.h and <mod>_pack.cpp; never
# register_functions.cpp, which would define the boot table's globals a second time). All modules go into ONE static
# library with ONE runtime-only precompiled header: every room pack is generated for the same slot base (see
# GODHAND_PORT_NOTES.md section 9), so their address-suffixed names repeat and live in per-module namespaces, and a
# per-module PCH (~160 MB each) would cost ~13 GB for 81 modules. The module headers are not in the PCH (each source
# includes its own "<mod>_functions.h" from its folder). godhand_generated/godhand/module_index.cpp lists the packs
# (and keeps the linker from dropping them).
set(GODHAND_MODULES_DIR "${CMAKE_SOURCE_DIR}/generated_modules")
if(GODHAND_GAME_DLL)
    set(GODHAND_MODULES_DIR "${GODHAND_GENERATED_DIR}")
endif()
file(GLOB GODHAND_MODULE_PACKS CONFIGURE_DEPENDS "${GODHAND_MODULES_DIR}/*/*_pack.cpp")
set(GODHAND_MODULE_SOURCES "")
set(GODHAND_MODULE_DECLS "")
set(GODHAND_MODULE_REFS "")
set(GODHAND_MODULE_COUNT 0)
foreach(modulePack IN LISTS GODHAND_MODULE_PACKS)
    get_filename_component(moduleDir "${modulePack}" DIRECTORY)
    get_filename_component(moduleName "${moduleDir}" NAME)
    if(NOT moduleName MATCHES "^[A-Za-z_][A-Za-z0-9_]*$" OR NOT modulePack MATCHES "/${moduleName}_pack\\.cpp$")
        message(FATAL_ERROR "generated_modules/${moduleName}: module folder must be a C identifier holding ${moduleName}_pack.cpp")
    endif()
    if(EXISTS "${moduleDir}/register_functions.cpp")
        message(FATAL_ERROR "${moduleDir}/register_functions.cpp would redefine the boot function table (rerun build.py modules)")
    endif()
    if(EXISTS "${moduleDir}/ps2_recompiled_functions.h" OR NOT EXISTS "${moduleDir}/${moduleName}_functions.h")
        message(FATAL_ERROR "${moduleDir} has the old module layout (rerun: python -I build.py modules --force ${moduleName})")
    endif()
    file(GLOB moduleSources CONFIGURE_DEPENDS "${moduleDir}/*.cpp")
    list(APPEND GODHAND_MODULE_SOURCES ${moduleSources})
    string(APPEND GODHAND_MODULE_DECLS "    extern const ModulePack kModulePack_${moduleName};\n")
    string(APPEND GODHAND_MODULE_REFS "&kModulePack_${moduleName}, ")
    math(EXPR GODHAND_MODULE_COUNT "${GODHAND_MODULE_COUNT} + 1")
endforeach()
set(GODHAND_MODULE_LIBRARIES "")
if(GODHAND_MODULE_SOURCES)
    add_library(godhand_modules STATIC ${GODHAND_MODULE_SOURCES})
    target_include_directories(godhand_modules PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(godhand_modules PUBLIC ps2_runtime)
    set_target_properties(godhand_modules PROPERTIES UNITY_BUILD OFF)
    target_precompile_headers(godhand_modules PRIVATE
        "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime_macros.h"
        "${GODHAND_RUNTIME_INCLUDE}/ps2_runtime.h"
        "${GODHAND_RUNTIME_INCLUDE}/ps2_syscalls.h"
        "${GODHAND_RUNTIME_INCLUDE}/ps2_stubs.h"
    )
    if(MSVC)
        # Same flags as godhand_game_code (no /GL).
        target_compile_options(godhand_modules PRIVATE /bigobj /fp:precise ${GODHAND_ARCH_FLAG} /GS- /d2OptimizeHugeFunctions /W0 /MP $<$<CONFIG:RelWithDebInfo>:/Ob2>)
    endif()
    set(GODHAND_MODULE_LIBRARIES godhand_modules)
endif()
message(STATUS "God Hand: ${GODHAND_MODULE_COUNT} recompiled SNR2 module(s) in ${GODHAND_MODULES_DIR}")
set(GODHAND_MODULE_INDEX "${CMAKE_CURRENT_BINARY_DIR}/godhand_generated/godhand/module_index.cpp")
file(WRITE "${GODHAND_MODULE_INDEX}.tmp"
    "// Generated by src/CMakeLists.txt from generated_modules/*/*_pack.cpp. Do not edit.\n"
    "#include \"godhand/module_registry.h\"\n"
    "namespace godhand\n"
    "{\n"
    "${GODHAND_MODULE_DECLS}"
    "    const ModulePack *const *modulePacks(size_t &count)\n"
    "    {\n"
    "        static const ModulePack *const packs[] = {${GODHAND_MODULE_REFS}nullptr};\n"
    "        count = ${GODHAND_MODULE_COUNT}u;\n"
    "        return packs;\n"
    "    }\n"
    "}\n")
file(COPY_FILE "${GODHAND_MODULE_INDEX}.tmp" "${GODHAND_MODULE_INDEX}" ONLY_IF_DIFFERENT)

if(GODHAND_GAME_DLL)
    set(GODHAND_MODULE_INDEX godhand/game_library.cpp)
endif()
add_executable(godhand ${GODHAND_HOST_SOURCES} "${GODHAND_MODULE_INDEX}")
if(GODHAND_GAME_DLL)
    target_include_directories(godhand PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu")
    target_compile_definitions(godhand PRIVATE GODHAND_GAME_DLL=1 GODHAND_HAS_VU1_PROGRAMS=1)
endif()
if(GODHAND_MODULE_LIBRARIES)
    target_link_libraries(godhand PRIVATE ${GODHAND_MODULE_LIBRARIES})
endif()
target_include_directories(godhand PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/godhand_generated"
    "${GODHAND_GENERATED_DIR}")
target_link_libraries(godhand PRIVATE godhand_game_code ps2_runtime)
set_target_properties(godhand PROPERTIES OUTPUT_NAME "Level Die")

# The owner's icon and splash (build/menu_art, kept out of git like the menu art): level_die.ico goes into the program as
# GLFW_ICON (the program's icon, and the window's: GLFW looks for that name), level_die_logo.png is copied beside it as
# splash.png (godhand/splash.cpp). Without the files the program builds as before.
set(GODHAND_ART_DIR "${CMAKE_SOURCE_DIR}/build/menu_art")
if(WIN32 AND EXISTS "${GODHAND_ART_DIR}/level_die.ico")
    file(TO_CMAKE_PATH "${GODHAND_ART_DIR}/level_die.ico" GODHAND_ICON_PATH)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/godhand_icon.rc" "GLFW_ICON ICON \"${GODHAND_ICON_PATH}\"
1 VERSIONINFO
FILEVERSION 1,0,0,0
PRODUCTVERSION 1,0,0,0
BEGIN
BLOCK \"StringFileInfo\"
BEGIN
BLOCK \"040904b0\"
BEGIN
VALUE \"FileDescription\", \"Level Die\"
VALUE \"ProductName\", \"Level Die\"
VALUE \"OriginalFilename\", \"Level Die.exe\"
VALUE \"FileVersion\", \"1.0\"
VALUE \"ProductVersion\", \"1.0\"
END
END
BLOCK \"VarFileInfo\"
BEGIN
VALUE \"Translation\", 0x409, 1200
END
END
")
    target_sources(godhand PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/godhand_icon.rc")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GODHAND_ART_DIR}/level_die.ico")
endif()
if(EXISTS "${GODHAND_ART_DIR}/level_die_logo.png")
    add_custom_command(TARGET godhand POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GODHAND_ART_DIR}/level_die_logo.png" "$<TARGET_FILE_DIR:godhand>/splash.png")
endif()

# Lua 5.4.7 for script mods (godhand/lua_mods.cpp), from lua.org with its published SHA-256. The interpreter and the
# standalone tools (lua.c, luac.c) are left out; the game opens only the libraries its sandbox allows.
include(FetchContent)
FetchContent_Declare(
    lua
    URL "https://www.lua.org/ftp/lua-5.4.7.tar.gz"
    URL_HASH SHA256=9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(lua)
file(GLOB GODHAND_LUA_SOURCES "${lua_SOURCE_DIR}/src/*.c")
list(REMOVE_ITEM GODHAND_LUA_SOURCES "${lua_SOURCE_DIR}/src/lua.c" "${lua_SOURCE_DIR}/src/luac.c")
if(GODHAND_LUA_SOURCES)
    add_library(lua54 STATIC ${GODHAND_LUA_SOURCES})
    target_include_directories(lua54 PUBLIC "${lua_SOURCE_DIR}/src")
    target_link_libraries(godhand PRIVATE lua54)
    target_compile_definitions(godhand PRIVATE GODHAND_HAS_LUA=1)
else()
    # build.py builds offline: a build folder without _deps/lua-src builds with script mods off instead of failing.
    message(WARNING "God Hand: Lua not found in ${lua_SOURCE_DIR}; script mods are off. Run once with GODHAND_ALLOW_DOWNLOADS=1 to fetch it.")
    target_compile_definitions(godhand PRIVATE GODHAND_HAS_LUA=0)
endif()
target_compile_definitions(godhand PRIVATE GODHAND_RUNTIME_HAS_SET_HEADLESS=${GODHAND_RUNTIME_HAS_SET_HEADLESS})

if(MSVC)
    target_compile_options(godhand PRIVATE /fp:precise /W3 /utf-8)
    target_compile_definitions(godhand PRIVATE _CRT_SECURE_NO_WARNINGS GODHAND_ARCH_NAME="${GODHAND_ARCH}")
    # /FORCE:MULTIPLE: WinAPI vs raylib CloseWindow clash. Large stack: deep guest call chains run on the host stack.
    # /LTCG in RelWithDebInfo as Urban does: ps2_runtime is compiled with /GL by EnableFastReleaseMode
    # (runtime/ps2xRuntime/cmake/ReleaseMode.cmake, CMakeLists.txt:609-611), so the link does code generation for the
    # runtime objects only. The generated game code never gets /GL (above), so it is not part of that step.
    target_link_options(godhand PRIVATE /FORCE:MULTIPLE /STACK:16777216 $<$<CONFIG:RelWithDebInfo>:/LTCG>)
    target_link_libraries(godhand PRIVATE dbghelp winmm)
    # A windowed program: double-clicked, it opens no text window (the log still goes to logs/last_run.log, or where a
    # script sends it). GODHAND_CONSOLE=ON builds the console program as before.
    option(GODHAND_CONSOLE "Level Die.exe as a console program (a text window with the log)" OFF)
    if(NOT GODHAND_CONSOLE)
        target_link_options(godhand PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
    endif()
endif()

if(GODHAND_DEBUG_UI AND TARGET rlImGui)
    target_sources(godhand PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/ps2_debug_panel.cpp")
    target_include_directories(godhand PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib")
    target_link_libraries(godhand PRIVATE rlImGui imgui)
    target_compile_definitions(godhand PRIVATE PS2X_ENABLE_DEBUG_UI=1)
endif()

# FFmpeg is off by default (GODHAND_FFMPEG); with it on, the runtime stages its DLLs next to the exe.
if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
    ps2x_stage_ffmpeg_runtime_dlls(godhand)
endif()

# VU1 microcode compiled ahead of time: 'python -I build.py vu1' rebuilds every image listed in recomp/vu1_images.txt
# from the disc (plus new ones the game saved in logs/vu1_missing) and runs vu1_recomp (GODHAND_BUILD_TOOLS=ON) into
# generated/vu1. Images not compiled stay interpreted. GENERIC (Urban, SotC).
# GODHAND_VU1_ARCH=AVX2: AVX2 for this code only (rebuilds a few files, not the game code); the exe then needs an AVX2 CPU.
set(GODHAND_VU1_ARCH "" CACHE STRING "Instruction set of the VU1 code: empty = GODHAND_ARCH, or AVX2")
# GODHAND_VU1_CLANG=<clang-cl.exe>: that compiler builds this code (MSVC-compatible objects, still linked by MSVC).
set(GODHAND_VU1_CLANG "" CACHE FILEPATH "clang-cl.exe for the VU1 code: empty = the normal compiler")
file(GLOB GODHAND_VU1_SOURCES CONFIGURE_DEPENDS "${GODHAND_GENERATED_DIR}/vu1/*.cpp")
if(GODHAND_VU1_SOURCES)
    set(GODHAND_VU1_INPUTS ${GODHAND_VU1_SOURCES})
    # GODHAND_VU1_PGO: profile-guided build of this code (needs GODHAND_VU1_CLANG). "generate" makes a training build whose
    # src/godhand/vu1_pgo_dump.cpp writes the counters; a path to the merged .profdata then builds the optimized code.
    set(GODHAND_VU1_PGO "" CACHE STRING "VU1 code profile: empty, generate, or a .profdata file")
    if(GODHAND_VU1_CLANG)
        set(GODHAND_CLANG_EXTRA "")
        if(GODHAND_VU1_PGO STREQUAL "generate")
            set(GODHAND_CLANG_EXTRA -fprofile-instr-generate)
            get_filename_component(GODHAND_CLANG_DIR "${GODHAND_VU1_CLANG}" DIRECTORY)
            file(GLOB GODHAND_CLANG_PROFILE_LIB "${GODHAND_CLANG_DIR}/../lib/clang/*/lib/windows/clang_rt.profile-x86_64.lib")
            target_sources(godhand PRIVATE godhand/vu1_pgo_dump.cpp)
            target_link_libraries(godhand PRIVATE ${GODHAND_CLANG_PROFILE_LIB})
        elseif(GODHAND_VU1_PGO)
            set(GODHAND_CLANG_EXTRA "-fprofile-instr-use=${GODHAND_VU1_PGO}")
        endif()
        # GODHAND_VU1_DEBUG_INFO: line information for GODHAND_SAMPLE_LINES.
        option(GODHAND_VU1_DEBUG_INFO "Debug info in the VU1 code" OFF)
        if(GODHAND_VU1_DEBUG_INFO)
            list(APPEND GODHAND_CLANG_EXTRA /Z7)
        endif()
        godhand_clang_objects(GODHAND_VU1_INPUTS "${GODHAND_VU1_CLANG}" OFF ${GODHAND_VU1_SOURCES})
        set(GODHAND_CLANG_EXTRA "")
    endif()
    add_library(godhand_vu1_code STATIC ${GODHAND_VU1_INPUTS})
    set_target_properties(godhand_vu1_code PROPERTIES LINKER_LANGUAGE CXX)
    target_include_directories(godhand_vu1_code PRIVATE "${CMAKE_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu")
    target_link_libraries(godhand_vu1_code PUBLIC ps2_runtime)
    target_link_libraries(godhand PRIVATE godhand_vu1_code)
    target_compile_definitions(godhand PRIVATE GODHAND_HAS_VU1_PROGRAMS=1)
    if(MSVC)
        target_compile_options(godhand_vu1_code PRIVATE /bigobj /fp:precise $<IF:$<STREQUAL:${GODHAND_VU1_ARCH},AVX2>,/arch:AVX2,${GODHAND_ARCH_FLAG}> /W0 /MP /d2OptimizeHugeFunctions $<$<CONFIG:RelWithDebInfo>:/Ob2>)
    endif()
endif()

set_target_properties(godhand PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

if(WIN32)
    target_link_libraries(godhand PRIVATE ws2_32) # godhand/netplay.cpp
endif()

# "Level Die Launcher.exe" (src/launcher): starts the launcher of a finished folder (tools/package.py) with its own Python.
if(WIN32)
    enable_language(C)
    add_executable(level_die_launcher WIN32 launcher/launcher_stub.c)
    set_target_properties(level_die_launcher PROPERTIES OUTPUT_NAME "Level Die Launcher" RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    if(MSVC)
        target_compile_options(level_die_launcher PRIVATE /MT)
        target_link_options(level_die_launcher PRIVATE /ENTRY:wWinMainCRTStartup)
    endif()
    if(EXISTS "${GODHAND_ART_DIR}/level_die.ico")
        target_sources(level_die_launcher PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/godhand_icon.rc")
    endif()
endif()
