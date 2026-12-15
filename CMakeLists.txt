cmake_minimum_required(VERSION 3.20)
project(fbxViewer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Runtime artifacts (exe/dll/shaders/fonts) land in <repo>/bin so that folder
# is directly shippable; build/ keeps intermediates only (obj/lib/pdb).
# Per-config overrides are required with the VS generator: setting only the
# base variable makes MSVC append a Release/ subdirectory. Debug output
# stays in build/ so debug binaries never overwrite release ones.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/build")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_SOURCE_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_SOURCE_DIR}/bin")

if (MSVC)
    add_compile_options(/W3 /EHsc /utf-8)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()

# OSG is provided by vcpkg x64-windows (MSVC ABI).
set(OSG_ROOT "D:/vcpkg/installed/x64-windows" CACHE PATH "vcpkg x64-windows root")
set(OSG_INCLUDE_DIR "${OSG_ROOT}/include")
set(OSG_LIB_DIR "${OSG_ROOT}/lib")
set(OSG_BIN_DIR "${OSG_ROOT}/bin")

set(OSG_CORE_LIBS
    osg osgDB osgUtil osgViewer osgGA osgText osgShadow osgSim osgTerrain osgFX osgAnimation
    OpenThreads
)
set(OSG_LIBS "")
foreach (lib IN LISTS OSG_CORE_LIBS)
    if (EXISTS "${OSG_LIB_DIR}/${lib}.lib")
        list(APPEND OSG_LIBS "${OSG_LIB_DIR}/${lib}.lib")
    endif()
endforeach()

# Windows OpenGL system library. The SDK path is explicit because the vcpkg
# OSG build does not expose it through CMake package configs.
find_library(OPENGL32_LIBRARY opengl32
    HINTS "C:/Program Files (x86)/Windows Kits/10/Lib/10.0.26100.0/um/x64"
    REQUIRED)

# zlib: the vcpkg OSG install already ships it (same zlib1.dll the viewer
# loads), and the texture pipeline uses it to inflate optional compressed
# texture sections. Hint the OSG_ROOT instead of find_package: this project is
# configured without the vcpkg toolchain.
find_path(ZLIB_INCLUDE_DIR zlib.h HINTS "${OSG_ROOT}/include")
find_library(ZLIB_LIBRARY zlib HINTS "${OSG_ROOT}/lib")
if (NOT ZLIB_INCLUDE_DIR OR NOT ZLIB_LIBRARY)
    message(FATAL_ERROR "zlib not found under ${OSG_ROOT}; it is required for compressed texture sections")
endif()

add_library(osg_bundle INTERFACE)
target_include_directories(osg_bundle INTERFACE "${OSG_INCLUDE_DIR}")
target_link_libraries(osg_bundle INTERFACE ${OSG_LIBS} ${OPENGL32_LIBRARY})

# -----------------------------------------------------------------------------
# gl_probe: verify OSG + OpenGL 4.6 core context availability.
# -----------------------------------------------------------------------------
add_executable(gl_probe src/gl_probe/main.cpp)
target_link_libraries(gl_probe PRIVATE osg_bundle)

# -----------------------------------------------------------------------------
# fvm_core: shared custom format definitions.
# -----------------------------------------------------------------------------
add_library(fvm_core STATIC
    src/core/fvm_format.cpp
    src/core/mapped_file.cpp
)
target_include_directories(fvm_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core")

# -----------------------------------------------------------------------------
# gl_core: thin OpenGL helpers (shader compile/link, VRAM probe). Split out of
# gpu_core so the raw FBX baseline viewer does not link the render pipeline.
# -----------------------------------------------------------------------------
add_library(gl_core STATIC
    src/gpu/gl_core.cpp
)
target_include_directories(gl_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu")
target_link_libraries(gl_core PUBLIC osg_bundle)

# -----------------------------------------------------------------------------
# viewer_math: camera/projection math shared by fvm_viewer and fbx_viewer.
# Compiled once instead of once per executable.
# -----------------------------------------------------------------------------
add_library(viewer_math STATIC
    src/viewer/viewer_math.cpp
)
target_include_directories(viewer_math PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/viewer"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party")

# -----------------------------------------------------------------------------
# imgui_core: vendored ImGui + Win32/OpenGL3 backends, shared by both viewers.
# -----------------------------------------------------------------------------
add_library(imgui_core STATIC
    src/viewer/imgui_host.cpp
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_demo.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_opengl3.cpp
    third_party/imgui/backends/imgui_impl_win32.cpp
)
target_include_directories(imgui_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/viewer")
target_link_libraries(imgui_core PUBLIC osg_bundle)

# -----------------------------------------------------------------------------
# ufbx_lib: vendored FBX parser, shared by the converter and the baseline
# viewer. The C file is large (~1.2 MB), so compiling it once matters.
# -----------------------------------------------------------------------------
add_library(ufbx_lib STATIC
    third_party/ufbx/ufbx.c
)
target_include_directories(ufbx_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ufbx"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core")

# -----------------------------------------------------------------------------
# fbx2fvm: FBX -> .fvm converter.
# -----------------------------------------------------------------------------
add_executable(fbx2fvm
    src/converter/main.cpp
    src/converter/converter_mesh.cpp
    src/converter/converter_instances.cpp
    src/converter/converter_tile.cpp
    src/converter/converter_texture.cpp
    src/converter/ufbx_thread_pool.cpp
)
target_include_directories(fbx2fvm PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/converter")
target_link_libraries(fbx2fvm PRIVATE fvm_core ufbx_lib windowscodecs ole32 ${ZLIB_LIBRARY})
if (ZLIB_INCLUDE_DIR)
    target_include_directories(fbx2fvm PRIVATE "${ZLIB_INCLUDE_DIR}")
endif()
# Taskflow instantiates std::aligned_storage with extended alignment under
# MSVC, which trips a hard static_assert unless the conforming mode is opted
# into explicitly.
target_compile_definitions(fbx2fvm PRIVATE _ENABLE_EXTENDED_ALIGNED_STORAGE)

# -----------------------------------------------------------------------------
# gpu_core: GPU-driven pipeline (cull / indirect draw / picking / progressive).
# -----------------------------------------------------------------------------
add_library(gpu_core STATIC
    src/gpu/gpu_resources.cpp
    src/gpu/gpu_upload.cpp
    src/gpu/pipeline.cpp
    src/gpu/pipeline_draw.cpp
    src/gpu/pipeline_cull.cpp
    src/gpu/pipeline_readback.cpp
    src/gpu/pipeline_effects.cpp
    src/gpu/pipeline_env.cpp
    src/gpu/pipeline_residency.cpp
    src/gpu/pipeline_textures.cpp
    src/gpu/progressive_scheduler.cpp
    src/gpu/pick_target.cpp
    src/gpu/property_query.cpp
    src/gpu/env_map.cpp
)
target_include_directories(gpu_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/taskflow")
# glm is vendored under third_party/glm (see third_party/glm/VENDORED.md for
# the exact version) - the viewer headers include <glm/glm.hpp>.
# The shaders are loaded at runtime. Bake in the runtime directory so the
# viewer does not depend on the current working directory. These defines are
# applied per executable (see below): $<TARGET_FILE_DIR:gpu_core> would
# resolve to the static library's own directory (build/<config>) and leave
# the viewers looking for shaders that were never copied there.
target_link_libraries(gpu_core PUBLIC gl_core fvm_core PRIVATE ${ZLIB_LIBRARY})
if (ZLIB_INCLUDE_DIR)
    target_include_directories(gpu_core PRIVATE "${ZLIB_INCLUDE_DIR}")
endif()

# -----------------------------------------------------------------------------
# fvm_viewer: OSG viewer for .fvm with the ImGui HUD (font panel + UE-style
# statistics overlay). ImGui is vendored under third_party/imgui (core +
# win32/opengl3 backends); the UI font (SimSun) is copied next to the exe.
# -----------------------------------------------------------------------------
add_executable(fvm_viewer
    src/viewer/main.cpp
    src/viewer/cli_options.cpp
    src/viewer/viewer_app.cpp
    src/viewer/app_selection.cpp
    src/viewer/app_input.cpp
    src/viewer/app_hud.cpp
    src/viewer/app_tests.cpp
    src/viewer/viewer_util.cpp
    src/viewer/budget_controller.cpp
    src/viewer/telemetry.cpp
)
target_link_libraries(fvm_viewer PRIVATE gpu_core viewer_math imgui_core psapi)
# SimSun for the HUD: CJK labels need it, and it is a system font we ship
# as a project asset so the exe does not depend on C:\Windows\Fonts lookup.
add_custom_command(TARGET fvm_viewer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:fvm_viewer>/fonts"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/simsun.ttc"
        "$<TARGET_FILE_DIR:fvm_viewer>/fonts/simsun.ttc"
    COMMENT "Copying SimSun font for fvm_viewer"
)

# -----------------------------------------------------------------------------
# fbx_viewer: naive "FBX as loaded" baseline renderer. Loads an .fbx straight
# into one interleaved float32 VBO (24 B/vertex) and draws it with a single
# glMultiDrawArraysIndirect - no conversion, dedup, quantization or culling.
# Exists to benchmark the FVM pipeline against the plainest FBX path.
# -----------------------------------------------------------------------------
add_executable(fbx_viewer
    src/viewer/fbx_viewer.cpp
    src/viewer/fbx_bake.cpp
)
target_link_libraries(fbx_viewer PRIVATE gl_core viewer_math imgui_core ufbx_lib comdlg32)

# Runtime paths are per executable so $<TARGET_FILE_DIR> resolves to the
# folder the exe actually lands in (bin/ for Release), which is also where
# the POST_BUILD steps below copy the shaders to.
set(FVM_EXECUTABLES gl_probe fbx2fvm fvm_viewer fbx_viewer)
foreach (exe IN LISTS FVM_EXECUTABLES)
    target_compile_definitions(${exe} PRIVATE
        FVM_EXE_DIR="$<TARGET_FILE_DIR:${exe}>"
        FVM_SHADER_DIR="$<TARGET_FILE_DIR:${exe}>/shaders")
endforeach()

# Copy shaders and OSG runtime DLLs next to executables.
# CONFIGURE_DEPENDS re-globs at build time, so a newly added shader is
# picked up without a manual CMake re-run.
file(GLOB SHADER_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.glsl")
foreach (exe gl_probe fbx2fvm fvm_viewer fbx_viewer)
    add_custom_command(TARGET ${exe} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${exe}>/shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHADER_FILES} "$<TARGET_FILE_DIR:${exe}>/shaders"
        COMMENT "Copying shaders for ${exe}"
    )
endforeach()

# Minimal OSG runtime: exactly the DLLs the executables actually load
# (verified with ldd) plus zlib1 (osgDB dependency). The remaining osg*
# modules (osgShadow/osgAnimation/osgTerrain/...) are linked as import libs
# but never loaded at runtime, so they are not shipped.
set(OSG_DLLS
    "${OSG_BIN_DIR}/OpenThreads.dll"
    "${OSG_BIN_DIR}/osg.dll"
    "${OSG_BIN_DIR}/osgDB.dll"
    "${OSG_BIN_DIR}/osgGA.dll"
    "${OSG_BIN_DIR}/osgText.dll"
    "${OSG_BIN_DIR}/osgUtil.dll"
    "${OSG_BIN_DIR}/osgViewer.dll"
    "${OSG_BIN_DIR}/zlib1.dll"
)
# osgText in the vcpkg build is compiled against fontconfig, so the DLL set
# above is not self-contained on its own: fontconfig-1 pulls freetype +
# libexpat, and freetype pulls the brotli/bz2/png decompressors. Missing
# these shows up as STATUS_DLL_NOT_FOUND before main() ever runs, so add
# them (only when the vcpkg triplet actually ships them).
set(OSG_OPTIONAL_DLLS
    "${OSG_BIN_DIR}/fontconfig-1.dll"
    "${OSG_BIN_DIR}/freetype.dll"
    "${OSG_BIN_DIR}/libexpat.dll"
    "${OSG_BIN_DIR}/brotlidec.dll"
    "${OSG_BIN_DIR}/brotlicommon.dll"
    "${OSG_BIN_DIR}/bz2.dll"
    "${OSG_BIN_DIR}/libpng16.dll"
)
foreach (dll IN LISTS OSG_OPTIONAL_DLLS)
    if (EXISTS "${dll}")
        list(APPEND OSG_DLLS "${dll}")
    endif()
endforeach()
foreach (exe gl_probe fbx2fvm fvm_viewer fbx_viewer)
    add_custom_command(TARGET ${exe} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OSG_DLLS} "$<TARGET_FILE_DIR:${exe}>"
        COMMENT "Copying OSG runtime DLLs for ${exe}"
    )
endforeach()
