include_guard(GLOBAL)

include(FetchContent)
include(${CMAKE_CURRENT_LIST_DIR}/SdlCocoaClipboard.cmake)

if (POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

set(OPENYAMM_SDL3_VERSION "3.4.2")
set(OPENYAMM_SDL3_URL
    "https://github.com/libsdl-org/SDL/releases/download/release-${OPENYAMM_SDL3_VERSION}/SDL3-${OPENYAMM_SDL3_VERSION}.tar.gz"
)
set(OPENYAMM_SDL3_URL_HASH
    "SHA256=ef39a2e3f9a8a78296c40da701967dd1b0d0d6e267e483863ce70f8a03b4050c"
)

# Switch builds take their libraries from devkitPro's Switch portlibs. The wrapper pkg-config speaks for the target
# sysroot; the host pkg-config would report host libraries and must not be used here.
function(openyamm_switch_pkg_config)
    if (NOT OPENYAMM_SWITCH)
        return()
    endif()

    if (NOT DEFINED DEVKITPRO OR DEVKITPRO STREQUAL "")
        set(DEVKITPRO "$ENV{DEVKITPRO}")
    endif()

    find_program(OPENYAMM_SWITCH_PKG_CONFIG
        NAMES aarch64-none-elf-pkg-config
        HINTS "${DEVKITPRO}/portlibs/switch/bin" "${DEVKITPRO}/tools/bin"
        REQUIRED)
    set(PKG_CONFIG_EXECUTABLE "${OPENYAMM_SWITCH_PKG_CONFIG}" CACHE FILEPATH
        "pkg-config wrapper for the devkitA64 target sysroot." FORCE)
    find_package(PkgConfig REQUIRED)
endfunction()

# Makes ${target} an interface target carrying a pkg-config module's flags; pkg-config creates its own imported
# target names, which cannot be aliased to the names this project links.
function(openyamm_switch_pkg_target target module)
    openyamm_switch_pkg_config()
    string(MAKE_C_IDENTIFIER "${target}" packagePrefix)
    pkg_check_modules(OPENYAMM_SWITCH_PKG_${packagePrefix} REQUIRED ${module})

    if (NOT TARGET ${target})
        add_library(${target} INTERFACE IMPORTED GLOBAL)
    endif()

    set(modulePrefix "OPENYAMM_SWITCH_PKG_${packagePrefix}")
    target_include_directories(${target} INTERFACE ${${modulePrefix}_INCLUDE_DIRS})
    target_compile_options(${target} INTERFACE ${${modulePrefix}_CFLAGS_OTHER})
    target_link_libraries(${target} INTERFACE ${${modulePrefix}_LINK_LIBRARIES})
endfunction()

function(openyamm_switch_pkg_found module outputVariable)
    openyamm_switch_pkg_config()
    string(MAKE_C_IDENTIFIER "${module}" probePrefix)
    pkg_check_modules(OPENYAMM_SWITCH_PROBE_${probePrefix} QUIET ${module})
    set(${outputVariable} ${OPENYAMM_SWITCH_PROBE_${probePrefix}_FOUND} PARENT_SCOPE)
endfunction()

set(OPENYAMM_BGFX_VERSION "a73c12db8f502022d292cc6fb8872482997b0664")
set(OPENYAMM_BX_VERSION "0d38df86151b73b7b471a9a7db31deb5f4ce02ca")
set(OPENYAMM_BIMG_VERSION "6c13a0c8a8908243df475dfcab276554458dcd13")
set(OPENYAMM_IMGUI_VERSION "v1.92.6-docking")
set(OPENYAMM_PHYSFS_VERSION "release-3.2.0")
set(OPENYAMM_FREETYPE_VERSION "VER-2-14-2")
set(OPENYAMM_SPDLOG_VERSION "v1.16.0")
set(OPENYAMM_FMT_VERSION "12.1.0")
set(OPENYAMM_FFMPEG_VERSION "n8.0.1")
set(OPENYAMM_YAML_CPP_VERSION "0.8.0")
set(OPENYAMM_LUA_VERSION "5.4.8")
# lua.org, then its official PUC-Rio mirror (the same tarball; FetchContent tries each URL in turn under the hash).
set(OPENYAMM_LUA_URL
    "https://www.lua.org/ftp/lua-${OPENYAMM_LUA_VERSION}.tar.gz"
    "https://www.tecgraf.puc-rio.br/lua/ftp/lua-${OPENYAMM_LUA_VERSION}.tar.gz"
)
set(OPENYAMM_LUA_URL_HASH "SHA256=4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae")

function(openyamm_populate_dependency dependencyName outputSourceDirVariable)
    FetchContent_GetProperties(${dependencyName})

    if (NOT ${dependencyName}_POPULATED)
        FetchContent_Populate(${dependencyName})
    endif()

    FetchContent_GetProperties(${dependencyName})

    set(${outputSourceDirVariable} "${${dependencyName}_SOURCE_DIR}" PARENT_SCOPE)
endfunction()

function(openyamm_configure_sdl3)
    if (TARGET SDL3::SDL3)
        return()
    endif()

    if (OPENYAMM_SWITCH)
        # Upstream SDL3 has no Nintendo Switch video/input backend. devkitPro ships one as switch-sdl3; its .pc file
        # is what CMake must use, never a source build for the host.
        find_package(SDL3 CONFIG QUIET)

        if (NOT TARGET SDL3::SDL3)
            openyamm_switch_pkg_target(SDL3::SDL3 sdl3)
        endif()

        return()
    endif()

    if (OPENYAMM_USE_SYSTEM_SDL3)
        find_package(SDL3 CONFIG REQUIRED)
        return()
    endif()

    if (ANDROID)
        set(SDL_SHARED ON CACHE BOOL "" FORCE)
        set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    else()
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
    endif()

    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)

    if (DEFINED OPENYAMM_SDL3_SOURCE_DIR AND IS_DIRECTORY "${OPENYAMM_SDL3_SOURCE_DIR}")
        add_subdirectory("${OPENYAMM_SDL3_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/sdl3")
        openyamm_patch_sdl3_cocoa_clipboard()
        return()
    endif()

    FetchContent_Declare(
        sdl3
        URL ${OPENYAMM_SDL3_URL}
        URL_HASH ${OPENYAMM_SDL3_URL_HASH}
    )
    FetchContent_MakeAvailable(sdl3)
    openyamm_patch_sdl3_cocoa_clipboard()
endfunction()

# Monocypher (BSD-2-Clause or CC0): Ed25519 checks of the updater's signed release manifests.
function(openyamm_configure_monocypher)
    if (TARGET openyamm_monocypher)
        return()
    endif()

    FetchContent_Declare(
        monocypher
        URL https://codeload.github.com/LoupVaillant/Monocypher/tar.gz/refs/tags/4.0.2
        URL_HASH SHA256=bc1ca30b1b2654e4e7daf2492c0d204200e55137f23fda6b7142fd7d523bd6b4
    )
    openyamm_populate_dependency(monocypher monocypherSourceDir)
    add_library(openyamm_monocypher STATIC
        ${monocypherSourceDir}/src/monocypher.c
        ${monocypherSourceDir}/src/optional/monocypher-ed25519.c
    )
    target_include_directories(openyamm_monocypher
        PUBLIC
            ${monocypherSourceDir}/src
            ${monocypherSourceDir}/src/optional
    )
endfunction()

# ENet 1.3.18 (MIT): the UDP transport of co-op sessions (engine/net/EnetTransport.cpp), chosen by the spike in
# tools/net_spike. Built from its sources with the checks its own build file makes.
function(openyamm_configure_enet)
    if (OPENYAMM_SWITCH)
        # Network co-op is disabled in the Switch build and engine/net/EnetTransport.cpp compiles a stub instead, so
        # ENet (and its POSIX socket layer) is not built or linked at all.
        return()
    endif()

    if (TARGET openyamm_enet)
        return()
    endif()

    FetchContent_Declare(
        enet
        URL https://codeload.github.com/lsalzman/enet/tar.gz/refs/tags/v1.3.18
        URL_HASH SHA256=28603c895f9ed24a846478180ee72c7376b39b4bb1287b73877e5eae7d96b0dd
    )
    openyamm_populate_dependency(enet enetSourceDir)
    add_library(openyamm_enet STATIC
        ${enetSourceDir}/callbacks.c
        ${enetSourceDir}/compress.c
        ${enetSourceDir}/host.c
        ${enetSourceDir}/list.c
        ${enetSourceDir}/packet.c
        ${enetSourceDir}/peer.c
        ${enetSourceDir}/protocol.c
        ${enetSourceDir}/unix.c
        ${enetSourceDir}/win32.c
    )
    target_include_directories(openyamm_enet PUBLIC ${enetSourceDir}/include)

    if (WIN32)
        target_link_libraries(openyamm_enet PUBLIC ws2_32 winmm)
    else()
        include(CheckFunctionExists)
        include(CheckStructHasMember)
        include(CheckTypeSize)

        foreach(enetFunction fcntl poll getaddrinfo getnameinfo gethostbyname_r gethostbyaddr_r inet_pton inet_ntop)
            string(TOUPPER "HAS_${enetFunction}" enetDefine)
            check_function_exists(${enetFunction} OPENYAMM_ENET_${enetDefine})

            if (OPENYAMM_ENET_${enetDefine})
                target_compile_definitions(openyamm_enet PRIVATE ${enetDefine}=1)
            endif()
        endforeach()

        check_struct_has_member("struct msghdr" "msg_flags" "sys/types.h;sys/socket.h" OPENYAMM_ENET_HAS_MSGHDR_FLAGS)

        if (OPENYAMM_ENET_HAS_MSGHDR_FLAGS)
            target_compile_definitions(openyamm_enet PRIVATE HAS_MSGHDR_FLAGS=1)
        endif()

        set(CMAKE_EXTRA_INCLUDE_FILES "sys/types.h" "sys/socket.h")
        check_type_size("socklen_t" OPENYAMM_ENET_HAS_SOCKLEN_T BUILTIN_TYPES_ONLY)
        unset(CMAKE_EXTRA_INCLUDE_FILES)

        if (OPENYAMM_ENET_HAS_SOCKLEN_T)
            target_compile_definitions(openyamm_enet PRIVATE HAS_SOCKLEN_T=1)
        endif()
    endif()
endfunction()

function(openyamm_configure_lua)
    FetchContent_Declare(
        lua
        URL ${OPENYAMM_LUA_URL}
        URL_HASH ${OPENYAMM_LUA_URL_HASH}
    )

    openyamm_populate_dependency(lua luaSourceDir)

    if (NOT TARGET openyamm_lua)
        add_library(openyamm_lua STATIC
            ${luaSourceDir}/src/lapi.c
            ${luaSourceDir}/src/lauxlib.c
            ${luaSourceDir}/src/lbaselib.c
            ${luaSourceDir}/src/lcode.c
            ${luaSourceDir}/src/lcorolib.c
            ${luaSourceDir}/src/lctype.c
            ${luaSourceDir}/src/ldblib.c
            ${luaSourceDir}/src/ldebug.c
            ${luaSourceDir}/src/ldo.c
            ${luaSourceDir}/src/ldump.c
            ${luaSourceDir}/src/lfunc.c
            ${luaSourceDir}/src/lgc.c
            ${luaSourceDir}/src/linit.c
            ${luaSourceDir}/src/liolib.c
            ${luaSourceDir}/src/llex.c
            ${luaSourceDir}/src/lmathlib.c
            ${luaSourceDir}/src/lmem.c
            ${luaSourceDir}/src/loadlib.c
            ${luaSourceDir}/src/lobject.c
            ${luaSourceDir}/src/lopcodes.c
            ${luaSourceDir}/src/loslib.c
            ${luaSourceDir}/src/lparser.c
            ${luaSourceDir}/src/lstate.c
            ${luaSourceDir}/src/lstring.c
            ${luaSourceDir}/src/lstrlib.c
            ${luaSourceDir}/src/ltable.c
            ${luaSourceDir}/src/ltablib.c
            ${luaSourceDir}/src/ltm.c
            ${luaSourceDir}/src/lundump.c
            ${luaSourceDir}/src/lutf8lib.c
            ${luaSourceDir}/src/lvm.c
            ${luaSourceDir}/src/lzio.c
        )

        add_library(Lua::Lua ALIAS openyamm_lua)

        target_include_directories(openyamm_lua
            PUBLIC
                ${luaSourceDir}/src
        )

        target_compile_features(openyamm_lua PUBLIC c_std_99)

        if (IOS)
            target_compile_definitions(openyamm_lua PRIVATE LUA_USE_IOS)
        endif()

        if (UNIX)
            target_link_libraries(openyamm_lua PUBLIC m)
        endif()
    endif()

    set(OPENYAMM_LUA_TARGET openyamm_lua PARENT_SCOPE)
endfunction()

function(openyamm_configure_fmt)
    set(FMT_DOC OFF CACHE BOOL "" FORCE)
    set(FMT_TEST OFF CACHE BOOL "" FORCE)
    set(FMT_INSTALL OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        fmt
        GIT_REPOSITORY https://github.com/fmtlib/fmt.git
        GIT_TAG ${OPENYAMM_FMT_VERSION}
        GIT_SHALLOW TRUE
    )

    FetchContent_MakeAvailable(fmt)
endfunction()

function(openyamm_configure_spdlog)
    set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_EXAMPLE_HO OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_TESTS_HO OFF CACHE BOOL "" FORCE)
    set(SPDLOG_BUILD_WARNINGS OFF CACHE BOOL "" FORCE)
    set(SPDLOG_FMT_EXTERNAL ON CACHE BOOL "" FORCE)
    set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        spdlog
        GIT_REPOSITORY https://github.com/gabime/spdlog.git
        GIT_TAG ${OPENYAMM_SPDLOG_VERSION}
        GIT_SHALLOW TRUE
    )

    FetchContent_MakeAvailable(spdlog)
endfunction()

function(openyamm_configure_freetype)
    if (OPENYAMM_SWITCH)
        # switch-freetype is the portlib the rest of the Switch stack links; the source build has no Switch-specific
        # configuration and pulls zlib/brotli that the portlib already resolves.
        openyamm_switch_pkg_found(freetype2 OPENYAMM_SWITCH_HAVE_FREETYPE)

        if (OPENYAMM_SWITCH_HAVE_FREETYPE)
            openyamm_switch_pkg_target(freetype freetype2)
            return()
        endif()
    endif()

    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)

    FetchContent_Declare(
        freetype
        GIT_REPOSITORY https://github.com/freetype/freetype.git
        GIT_TAG ${OPENYAMM_FREETYPE_VERSION}
        GIT_SHALLOW TRUE
    )

    FetchContent_MakeAvailable(freetype)
endfunction()

function(openyamm_configure_physfs)
    if (OPENYAMM_SWITCH)
        # PhysicsFS 3.2.0 has no Switch platform layer, so a source build fails at configure time. devkitPro ships a
        # Switch package whose platform layer uses libnx's devoptab.
        openyamm_switch_pkg_target(physfs-static physfs)
        return()
    endif()

    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(PHYSFS_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(PHYSFS_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(PHYSFS_BUILD_TEST OFF CACHE BOOL "" FORCE)
    set(PHYSFS_INSTALL OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        physfs
        GIT_REPOSITORY https://github.com/icculus/physfs.git
        GIT_TAG ${OPENYAMM_PHYSFS_VERSION}
        GIT_SHALLOW TRUE
    )

    FetchContent_MakeAvailable(physfs)
endfunction()

function(openyamm_configure_yaml_cpp)
    set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_INSTALL OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        yaml-cpp
        GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
        GIT_TAG ${OPENYAMM_YAML_CPP_VERSION}
        GIT_SHALLOW TRUE
    )

    FetchContent_MakeAvailable(yaml-cpp)

    if (TARGET yaml-cpp AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(yaml-cpp PRIVATE -include cstdint)
    endif()

    if (TARGET yaml-cpp AND NOT TARGET yaml-cpp::yaml-cpp)
        add_library(yaml-cpp::yaml-cpp ALIAS yaml-cpp)
    endif()
endfunction()

function(openyamm_configure_imgui)
    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG ${OPENYAMM_IMGUI_VERSION}
        GIT_SHALLOW TRUE
    )

    openyamm_populate_dependency(imgui imguiSourceDir)

    if (NOT TARGET imgui)
        add_library(imgui STATIC
            ${imguiSourceDir}/imgui.cpp
            ${imguiSourceDir}/imgui_demo.cpp
            ${imguiSourceDir}/imgui_draw.cpp
            ${imguiSourceDir}/imgui_tables.cpp
            ${imguiSourceDir}/imgui_widgets.cpp
        )

        add_library(imgui::imgui ALIAS imgui)

        target_include_directories(imgui
            PUBLIC
                ${imguiSourceDir}
        )

        target_compile_features(imgui PUBLIC cxx_std_20)
    endif()
endfunction()

function(openyamm_fetch_bgfx_stack)
    FetchContent_Declare(
        bx
        GIT_REPOSITORY https://github.com/bkaradzic/bx.git
        GIT_TAG ${OPENYAMM_BX_VERSION}
        GIT_SHALLOW FALSE
    )

    FetchContent_Declare(
        bimg
        GIT_REPOSITORY https://github.com/bkaradzic/bimg.git
        GIT_TAG ${OPENYAMM_BIMG_VERSION}
        GIT_SHALLOW FALSE
    )

    FetchContent_Declare(
        bgfx
        GIT_REPOSITORY https://github.com/bkaradzic/bgfx.git
        GIT_TAG ${OPENYAMM_BGFX_VERSION}
        GIT_SHALLOW FALSE
    )

    openyamm_populate_dependency(bx bxSourceDir)
    openyamm_populate_dependency(bimg bimgSourceDir)
    openyamm_populate_dependency(bgfx bgfxSourceDir)

    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/BgfxGlUniformCache.cmake")
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gl-uniform-cache)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gles-unpack-row-length)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-d3d11-compressed-updates)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-metal-compressed-updates)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-anisotropy-level)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gl-msaa-depth-resolve)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gles-occlusion-query-result)
    # GLES 3.0 has no GL_SAMPLES_PASSED: glBeginQuery only accepts GL_ANY_SAMPLES_PASSED there.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gles-occlusion-query-target)
    # Switch bring-up: GL_CHECK reports a failed call as a warning instead of asserting (assert → bgfx::fatal → abort).
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gl-error-warning)
    # Switch: an allocation that fails leaves bgfx pointing at a buffer the driver cannot back, and the draw that uses
    # it is what takes the renderer down (nvc0_vertex_arrays_validate). Report the call and the size, and drop the
    # buffer's size claim so the draw submits nothing instead of reading past the end of empty storage.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-switch-alloc-guard)
    # A font atlas is uploaded as one byte of coverage per texel (R8). Swizzling it to (1, 1, 1, coverage) makes
    # sampling return what the BGRA upload it replaces returned, so no shader and no draw site has to know.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gl-coverage-swizzle)
    # Switch: an upload the driver refused stayed as an incomplete texture - black on screen, counted as resident, and
    # written again every frame by whoever owns it (nine GL errors a second in the 181 log). Give the name back, stop
    # writing to it, and bind a 1x1 stand-in, so the failure ends as one flat block and the pool keeps nothing.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gl-texture-oom-guard)
    # Switch: the stream-mask loop in submit() misses the instance data buffer - that one is a vertex buffer bound
    # with divisor 1 instead of through m_streamMask. A draw whose instance buffer failed its allocation still
    # reads it (Mesa generic_run_elts + 0x94, the 185 crash after a 6 MB glBufferData(vb) returned 0x505).
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gl-instance-buffer-oom-guard)
    # GLES: mesa hands out a glPolygonMode pointer inside an ES context, where calling it is GL_INVALID_OPERATION.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gles-polygon-mode)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-egl-opaque-window)
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-metal-ios-depth-format)
    # Switch bring-up only: prints one "[egl] ..." line per EGL step so the console's black screen can be traced to a
    # single call. Remove together with the OPENYAMM_SWITCH_TRACE option once the renderer comes up.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-egl-stage-trace)
    # Switch: the renderer thread is where Mesa compiles every GL program, and bx creates it with the platform's
    # default stack. Ask for one big enough for the GLSL frontend, and print a heartbeat from that thread so a crash
    # can be attributed to it.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-render-thread-stack)
    # Switch: the CPU heap can refuse a contiguous block. The 186 crash was bgfx::alloc() dereferencing the NULL
    # bx::alloc returned (far=0x8). Return NULL to the caller instead; copy() and makeRef() get the same check so
    # a refused request degrades to a missing upload rather than a dead render loop.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-oom-null-guard)
    # Switch: split the minutes inside one bgfx::frame() by which GL work the render thread was doing (texture
    # create/update, buffer create/update, shader compile, program link, submit, flip). Fixed eight-slot counters.
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-gl-phase-trace)
    # Switch: [glphase] per-frame snapshot boundaries, [gltex-slow] size/format/caller of slow TextureGL::create
    # calls, and [bufcaller] create/destroy totals per vertex/index buffer API call site (bgfx-frame-load-trace.patch).
    openyamm_patch_bgfx("${bgfxSourceDir}" bgfx-frame-load-trace)


    if (NOT TARGET openyamm_bgfx_headers)
        add_library(openyamm_bgfx_headers INTERFACE)

        target_include_directories(openyamm_bgfx_headers
            INTERFACE
                ${bxSourceDir}/include
                ${bimgSourceDir}/include
                ${bgfxSourceDir}/include
        )
    endif()

    set(OPENYAMM_BX_SOURCE_DIR "${bxSourceDir}" PARENT_SCOPE)
    set(OPENYAMM_BIMG_SOURCE_DIR "${bimgSourceDir}" PARENT_SCOPE)
    set(OPENYAMM_BGFX_SOURCE_DIR "${bgfxSourceDir}" PARENT_SCOPE)
endfunction()

function(openyamm_fetch_ffmpeg)
    FetchContent_Declare(
        ffmpeg
        GIT_REPOSITORY https://github.com/FFmpeg/FFmpeg.git
        GIT_TAG ${OPENYAMM_FFMPEG_VERSION}
        GIT_SHALLOW TRUE
    )

    openyamm_populate_dependency(ffmpeg ffmpegSourceDir)
    set(OPENYAMM_FFMPEG_SOURCE_DIR "${ffmpegSourceDir}" PARENT_SCOPE)
endfunction()

function(openyamm_configure_dependencies)
    openyamm_configure_sdl3()
    openyamm_configure_fmt()
    openyamm_configure_spdlog()
    openyamm_configure_freetype()
    openyamm_configure_physfs()
    openyamm_configure_yaml_cpp()
    openyamm_configure_imgui()
    openyamm_fetch_bgfx_stack()
    openyamm_fetch_ffmpeg()
endfunction()

openyamm_configure_dependencies()
