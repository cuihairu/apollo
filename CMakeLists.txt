cmake_minimum_required(VERSION 3.16)

# Policy CMP0091: MSVC runtime library setting
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()

# MSVC runtime library must be set before project() for policy CMP0091
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# When using vcpkg, avoid treating imported include dirs as SYSTEM (-isystem).
# Otherwise, globally-installed headers (e.g. /usr/local/include/google/protobuf)
# can be picked up instead of the vcpkg headers, causing ABI mismatches and UB.
if(DEFINED VCPKG_INSTALLED_DIR)
    set(CMAKE_NO_SYSTEM_FROM_IMPORTED ON)
    # Add vcpkg installed dir to CMAKE_PREFIX_PATH for find_package
    list(APPEND CMAKE_PREFIX_PATH "${VCPKG_INSTALLED_DIR}")
endif()

project(ApolloMMORPG VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Apollo 专用选项
option(APOLLO_BUILD_EXAMPLES "Build example applications" OFF)
option(APOLLO_BUILD_TESTS "Build unit tests" ON)
option(APOLLO_BUILD_APPS "Build modular app entrypoints under apps/" ON)
option(APOLLO_ENABLE_DOXYGEN "Generate Doxygen documentation" OFF)
option(APOLLO_ENABLE_CLANG_TIDY "Enable clang-tidy checks" OFF)
# 崩溃采集符号面（crash-capture 批③，设计 §2.3）：Release 附加 -g——符号面
# 不影响行为，三树体积/链接时长不动；部署分离走 scripts/split_symbols.sh。
# 接线必须在任何 target 创建之前（add_compile_options 目录域只影响其后
# 创建的 target——初版误置 legacy 死块内实为 no-op，符号化实跑批修正）。
# -gdwarf-4 钉档：GCC 15.2 缺省 DWARF5 下 breakpad dump_syms 对含
# crashpad/重模板头树的 CU 静默丢 FUNC/LINE 记录（542 vs 1010 实测），
# DWARF4 全量解析——符号化构建档随钉。
if(APOLLO_ENABLE_DEBUG_SYMBOLS AND NOT MSVC)
    add_compile_options("$<$<CONFIG:Release>:-g>" "$<$<CONFIG:Release>:-gdwarf-4>")
    message(STATUS "Debug symbols enabled for Release (crash symbolication, DWARF4)")
endif()



# 添加 CMake 模块路径
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# 导出 compile_commands.json for clang-tidy
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Clang-tidy 支持 (global setting, not tied to apollo target)
if(APOLLO_ENABLE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE NAMES clang-tidy)
    if(CLANG_TIDY_EXE)
        set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
        message(STATUS "Clang-tidy enabled: ${CLANG_TIDY_EXE}")
    else()
        message(WARNING "Clang-tidy requested but not found")
    endif()
endif()

# Doxygen 文档生成
if(APOLLO_ENABLE_DOXYGEN)
    find_package(Doxygen QUIET)
    if(DOXYGEN_FOUND)
        set(DOXYGEN_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/docs)
        set(DOXYGEN_CONFIG_FILE ${CMAKE_CURRENT_SOURCE_DIR}/docs/Doxyfile)

        # 检查 Doxyfile 是否存在
        if(EXISTS ${DOXYGEN_CONFIG_FILE})
            configure_file(${DOXYGEN_CONFIG_FILE} ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile @ONLY)

            add_custom_target(doc
                COMMAND ${DOXYGEN_EXECUTABLE} ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile
                WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
                COMMENT "Generating API documentation with Doxygen" VERBATIM
            )

            # 添加清理文档的目标
            add_custom_target(doc-clean
                COMMAND ${CMAKE_COMMAND} -E remove_directory ${DOXYGEN_OUTPUT_DIR}
                COMMENT "Cleaning documentation directory"
            )

            message(STATUS "Doxygen documentation enabled")
        else()
            message(WARNING "Doxyfile not found at ${DOXYGEN_CONFIG_FILE}")
        endif()
    else()
        message(WARNING "Doxygen requested but not found")
    endif()
endif()

if(APOLLO_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

# enable_testing 必须先于 modules（P1-2）：模块本地测试套件（base/core/game/
# bigworld/data/runtime/net 各自的 if(BUILD_TESTING) 块）随 add_subdirectory(modules)
# 配置——enable_testing() 只置其后目录的 BUILD_TESTING，置后时模块测试全部
# 静默失联（覆盖率基线：id_pool.cpp 0/98 等整 TU 0%）。tests 目录本身仍留在
# modules 之后（目标守卫需要，见下方 P1-1 注）。
if(APOLLO_BUILD_TESTS)
    enable_testing()
    # 模块本地套件以 if(BUILD_TESTING) 门控——enable_testing() 不定义该变量
    # （定义它是 include(CTest) 的职责），不显式置位则 base/core/game/bigworld/
    # data/runtime/net 七个模块套件仍不接入
    set(BUILD_TESTING ON)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/modules/CMakeLists.txt")
    add_subdirectory(modules)
endif()

if(TARGET apollo_protocol AND TARGET apollo::game_session)
    add_subdirectory(apps/common)
endif()

if(APOLLO_BUILD_TESTS)
    # 次序修正（P1-1）：tests 必须在 modules/apps 之后处理——tests/CMakeLists
    # 以 if(TARGET apollo::game_core) 等为目标守卫，先于 modules 处理时守卫
    # 恒假，session_world_tests / base_avatar_tests / online_directory_tests 全部
    # 静默失联（P0-4 生命周期用例因此从未进过 Unit 门禁）
    add_subdirectory(tests)
endif()

if(APOLLO_BUILD_APPS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/apps/CMakeLists.txt")
    add_subdirectory(apps)
endif()

# SDK 契约生成器（独立二进制；不进运行时链接图——决策表 #4）。
# 生成产物基线在 sdks/cpp/generated/，apollo_gen_golden_check 守「改契约忘再生成」。
option(APOLLO_BUILD_CONTRACT_GEN "Build the SDK contract generator (sdks/gen)" ON)
if(APOLLO_BUILD_CONTRACT_GEN AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdks/gen/CMakeLists.txt")
    add_subdirectory(sdks/gen)
endif()
