cmake_minimum_required(VERSION 3.21)

project(ps2xHost LANGUAGES CXX)

# 路线 B（M0）：宿主侧的服务层。只包含 RPC 契约、模块名簿和宿主服务实现，
# 不含 IOP 解释器 / IRX 加载器 / SIF 传输 / SPU2 模型。
add_library(ps2_host STATIC
    src/ps2_path.cpp
    src/iop_module_manager.cpp
    src/iop_heap.cpp
    src/host_services.cpp
    src/modules/criadxi.cpp
    src/modules/dbcman.cpp
    src/modules/libsd.cpp
    src/modules/mcserv.cpp
)

target_compile_features(ps2_host PUBLIC cxx_std_20)

target_include_directories(ps2_host
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
        # host_services.h / iop_heap.h 供运行时直接使用，与服务实现同目录。
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

add_library(ps2x::host ALIAS ps2_host)
