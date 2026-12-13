add_library(aurora_gx STATIC
        lib/gfx/clear.cpp
        lib/gfx/depth_peek.cpp
        lib/gfx/encoding.cpp
        lib/gfx/frame.cpp
        lib/gfx/pipeline_cache.cpp
        lib/gfx/recording.cpp
        lib/gfx/render_worker.cpp
        lib/gfx/resource_cache.cpp
        lib/gfx/dds_io.cpp
        lib/gfx/tex_copy_conv.cpp
        lib/gfx/tex_palette_conv.cpp
        lib/gfx/texture.cpp
        lib/gfx/texture_format.cpp
        lib/gfx/texture_convert.cpp
        lib/gfx/texture_replacement.cpp
        lib/gx/attr_fmt.cpp
        lib/gx/command_processor.cpp
        lib/gx/regs.cpp
        lib/gx/dl.cpp
        lib/gx/fifo.cpp
        lib/gx/gx.cpp
        lib/gx/texture.cpp
        lib/gx/pipeline.cpp
        lib/gx/shader.cpp
        lib/gx/shader_info.cpp
        lib/dolphin/gx/GXBump.cpp
        lib/dolphin/gx/GXCull.cpp
        lib/dolphin/gx/GXCpu2Efb.cpp
        lib/dolphin/gx/GXDispList.cpp
        lib/dolphin/gx/GXDraw.cpp
        lib/dolphin/gx/GXExtra.cpp
        lib/dolphin/gx/GXFifo.cpp
        lib/dolphin/gx/GXFrameBuffer.cpp
        lib/dolphin/gx/GXGeometry.cpp
        lib/dolphin/gx/GXGet.cpp
        lib/dolphin/gx/GXLighting.cpp
        lib/dolphin/gx/GXManage.cpp
        lib/dolphin/gx/GXPerf.cpp
        lib/dolphin/gx/GXPixel.cpp
        lib/dolphin/gx/GXTev.cpp
        lib/dolphin/gx/GXTexture.cpp
        lib/dolphin/gx/GXTransform.cpp
        lib/dolphin/gx/GXVert.cpp
        lib/dolphin/gx/GXAurora.cpp
        lib/gfx/png_io.cpp
        lib/gfx/png_io.hpp
)
add_library(aurora::gx ALIAS aurora_gx)
set_target_properties(aurora_gx PROPERTIES FOLDER "aurora")

target_link_libraries(aurora_gx PUBLIC aurora::core dawn::webgpu_dawn xxHash::xxhash)

# Starlet back end: draws the GX stream with Starlet when AURORA_RENDERER=starlet.
# Without AURORA_STARLET_DIR the hooks compile to nothing (lib/starlet_stub).
set(AURORA_STARLET_DIR "" CACHE PATH "Starlet source tree")
if (AURORA_STARLET_DIR)
    set(AURORA_STARLET_BRIDGE_DIR "${AURORA_STARLET_DIR}/integrations/aurora")
    if (NOT EXISTS "${AURORA_STARLET_BRIDGE_DIR}/starlet_backend/backend.cpp")
        message(FATAL_ERROR "AURORA_STARLET_DIR is not a Starlet checkout: ${AURORA_STARLET_DIR}")
    endif ()
    set(STARLET_GLES ON)
    add_subdirectory("${AURORA_STARLET_DIR}" "${CMAKE_BINARY_DIR}/starlet" EXCLUDE_FROM_ALL)
    set(_starlet_bridge_sources)
    foreach (_name aurora_stream backend host_memory issues overlay texture_convert)
        list(APPEND _starlet_bridge_sources "${AURORA_STARLET_BRIDGE_DIR}/starlet_backend/${_name}.cpp")
    endforeach ()
    if (AURORA_ENABLE_RMLUI)
        list(APPEND _starlet_bridge_sources "${AURORA_STARLET_BRIDGE_DIR}/starlet_backend/rmlui.cpp"
                "${AURORA_STARLET_BRIDGE_DIR}/starlet_backend/rmlui_gl.cpp"
                "${AURORA_STARLET_BRIDGE_DIR}/starlet_backend/rmlui_recording.cpp")
    endif ()
    target_sources(aurora_gx PRIVATE ${_starlet_bridge_sources})
    # The bridge reaches Aurora's internal headers through lib/.
    set_source_files_properties(${_starlet_bridge_sources} PROPERTIES
            INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/lib")
    target_link_libraries(aurora_gx PRIVATE starlet::gx_gles)
    target_compile_definitions(aurora_os PRIVATE AURORA_STARLET=1)
    target_link_libraries(aurora_os PRIVATE aurora_gx)
    option(AURORA_STARLET_BENCH "Build the environment-driven A/B bench tools for device runs" OFF)
    if (AURORA_STARLET_BENCH)
        if (NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64"))
            message(FATAL_ERROR "AURORA_STARLET_BENCH needs Linux on aarch64")
        endif ()
        target_sources(aurora_gx PRIVATE lib/starlet_bench.cpp)
    else ()
        target_sources(aurora_gx PRIVATE lib/starlet_stub/starlet_bench.cpp)
    endif ()
    # Optional sbc-port-overlay: settings menu and performance readout.
    set(STARLET_OVERLAY_DIR "" CACHE PATH "sbc-port-overlay source tree")
    if (STARLET_OVERLAY_DIR)
        set(SPO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        enable_language(C)
        add_subdirectory("${STARLET_OVERLAY_DIR}" "${CMAKE_BINARY_DIR}/spo" EXCLUDE_FROM_ALL)
        target_link_libraries(aurora_gx PRIVATE spo::static)
        set_property(SOURCE "${AURORA_STARLET_BRIDGE_DIR}/starlet_backend/overlay.cpp" APPEND PROPERTY
                COMPILE_DEFINITIONS STARLET_WITH_OVERLAY=1)
    endif ()
else ()
    set(AURORA_STARLET_BRIDGE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/lib/starlet_stub")
    target_sources(aurora_gx PRIVATE lib/starlet_stub/starlet_bench.cpp)
endif ()
target_include_directories(aurora_gx PRIVATE "${AURORA_STARLET_BRIDGE_DIR}")
target_include_directories(aurora_core PRIVATE "${AURORA_STARLET_BRIDGE_DIR}")
target_link_libraries(aurora_gx PRIVATE absl::btree absl::flat_hash_map sqlite3 Tracy::TracyClient PNG::PNG)
target_compile_definitions(aurora_gx PRIVATE WEBGPU_DAWN)

if (AURORA_ENABLE_RMLUI)
    target_sources(aurora_gx PRIVATE
        lib/rmlui/pipeline.cpp
        lib/rmlui/pipeline.hpp
    )
endif ()
