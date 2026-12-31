cmake_minimum_required(VERSION 3.21)
project(KleinBot VERSION 2.4.2 LANGUAGES C CXX)

# ccache 按预处理内容命中缓存：切分支、打补丁或重新 configure 后，没变的文件直接复用
# 上次的编译结果，不必重编。找不到 ccache 或 -DKLEINBOT_USE_CCACHE=OFF 时照常构建。
option(KLEINBOT_USE_CCACHE "Use ccache to speed up rebuilds when available" ON)
if(KLEINBOT_USE_CCACHE)
    # find_program 的结果会记进缓存；装过又卸掉时缓存里的路径已失效，
    # 先清掉重新找，避免拿一个不存在的启动器去编译
    if(CCACHE_EXECUTABLE AND NOT EXISTS "${CCACHE_EXECUTABLE}")
        unset(CCACHE_EXECUTABLE CACHE)
    endif()
    find_program(CCACHE_EXECUTABLE ccache)
    if(NOT CCACHE_EXECUTABLE)
        message(STATUS "未找到 ccache，跳过 ccache 加速（构建照常进行）")
    elseif(CMAKE_C_COMPILER_LAUNCHER OR CMAKE_CXX_COMPILER_LAUNCHER)
        # 命令行显式指定的 launcher 优先，不覆盖
        message(STATUS "已使用命令行指定的编译器启动器，跳过 ccache")
    else()
        set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_EXECUTABLE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_EXECUTABLE}")
        # 把 ccache 本身登记为配置依赖：之后它被卸掉时，下一次构建会自动重新配置、
        # 改回直接调用编译器，而不是因为启动器不存在而编译失败
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CCACHE_EXECUTABLE}")
        message(STATUS "ccache 已启用：${CCACHE_EXECUTABLE}")
    endif()
endif()

# 版本号唯一来源：上方的 project(... VERSION ...)；渠道后缀单独控制，
# 发布正式版时 -DKLEINBOT_VERSION_SUFFIX="" 或改默认值即可，无需动源码
set(KLEINBOT_VERSION_SUFFIX "_betaVersion" CACHE STRING "版本渠道后缀，正式版置空")

# 版本头 generated/KleinVersion.h 改由 cmake/RefreshVersion.cmake 生成（configure 时一次、
# 每次构建时刷新），短哈希同时写入 kleinbot_git_hash.txt 供产物重命名使用
find_program(GIT_EXECUTABLE git)

# 构建类型只看标准的 CMAKE_BUILD_TYPE，不指定就是发布版。
# DEBUG 是旧开关，只为老命令和老构建目录的缓存保留：没给构建类型时替它换算；两者说法相反时
# 停下来问，不猜哪个是新给的。换算完从缓存里删掉，之后只剩 CMAKE_BUILD_TYPE 一处说了算
if(DEFINED CACHE{DEBUG})
    if(NOT CMAKE_BUILD_TYPE)
        if(DEBUG)
            set(CMAKE_BUILD_TYPE Debug CACHE STRING "Debug 或 Release" FORCE)
        else()
            set(CMAKE_BUILD_TYPE Release CACHE STRING "Debug 或 Release" FORCE)
        endif()
    endif()
    string(TOUPPER "${CMAKE_BUILD_TYPE}" KLEINBOT_BUILD_TYPE_UPPER)
    if((DEBUG AND NOT KLEINBOT_BUILD_TYPE_UPPER STREQUAL "DEBUG")
       OR (NOT DEBUG AND KLEINBOT_BUILD_TYPE_UPPER STREQUAL "DEBUG"))
        message(FATAL_ERROR
            "DEBUG=${DEBUG} 与 CMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE} 互相矛盾。DEBUG 已停用，"
            "请去掉它并写明构建类型：cmake -UDEBUG -DCMAKE_BUILD_TYPE=<Debug|Release> <源码目录>")
    endif()
    message(STATUS "DEBUG 开关已停用，请改用 -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")
    unset(DEBUG CACHE)
endif()
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Debug 或 Release" FORCE)
endif()
message(STATUS "构建类型：${CMAKE_BUILD_TYPE}")

if(WIN32)
    set(KLEINBOT_BUNDLED_DEPS_DEFAULT ON)
else()
    set(KLEINBOT_BUNDLED_DEPS_DEFAULT OFF)
endif()
option(KLEINBOT_USE_BUNDLED_DEPS
       "Download and build pinned third-party dependencies"
       ${KLEINBOT_BUNDLED_DEPS_DEFAULT})
unset(KLEINBOT_BUNDLED_DEPS_DEFAULT)
option(KLEINBOT_STATIC_MINGW_RUNTIME
       "Statically link the MinGW GCC, C++ and pthread runtimes"
       ON)

if(MINGW)
    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles(
        "#include <thread>
         int main()
         {
             std::thread worker([] {});
             worker.join();
             return 0;
         }"
        KLEINBOT_MINGW_STD_THREAD_AVAILABLE
    )
    if(NOT KLEINBOT_MINGW_STD_THREAD_AVAILABLE)
        message(FATAL_ERROR
            "KleinBot requires a MinGW-w64 toolchain with POSIX thread support")
    endif()
endif()

# 只有调试版带 DEBUG 宏（LOG_DEBUG 会把模型往返原文打到标准输出）、产物名带 _debug
string(TOUPPER "${CMAKE_BUILD_TYPE}" KLEINBOT_BUILD_TYPE_UPPER)
if(KLEINBOT_BUILD_TYPE_UPPER STREQUAL "DEBUG")
    add_compile_definitions(DEBUG)
    set(KLEINBOT_OUTPUT_NAME KleinBot_debug)
    set(KLEINBOT_BUILD_TESTING_DEFAULT ON)
else()
    set(KLEINBOT_OUTPUT_NAME KleinBot)
    set(KLEINBOT_BUILD_TESTING_DEFAULT OFF)
endif()

# 目标架构归一化，供版本头与产物命名使用（MinGW 下 CMAKE_SYSTEM_PROCESSOR 常为 AMD64）。
# 手动交叉配置（无 toolchain file）时 CMAKE_SYSTEM_PROCESSOR 可能为空，回退到编译器
# -dumpmachine 三元组前缀（如 x86_64-w64-mingw32 → x86_64）
set(KLEINBOT_ARCH_RAW "")
if(CMAKE_SYSTEM_PROCESSOR)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" KLEINBOT_ARCH_RAW)
else()
    execute_process(
        COMMAND ${CMAKE_CXX_COMPILER} -dumpmachine
        OUTPUT_VARIABLE kleinbot_dumpmachine
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE kleinbot_dumpmachine_result
    )
    if(kleinbot_dumpmachine_result EQUAL 0 AND kleinbot_dumpmachine MATCHES "^([^-]+)")
        string(TOLOWER "${CMAKE_MATCH_1}" KLEINBOT_ARCH_RAW)
    endif()
endif()
if(KLEINBOT_ARCH_RAW MATCHES "^(amd64|x86_64|x64)$")
    set(KLEINBOT_ARCH x86_64)
elseif(KLEINBOT_ARCH_RAW MATCHES "^(i[3-6]86|x86)$")
    set(KLEINBOT_ARCH i686)
elseif(KLEINBOT_ARCH_RAW MATCHES "^(arm64|aarch64)$")
    set(KLEINBOT_ARCH arm64)
elseif(KLEINBOT_ARCH_RAW MATCHES "^arm")
    set(KLEINBOT_ARCH arm)
elseif(KLEINBOT_ARCH_RAW STREQUAL "")
    set(KLEINBOT_ARCH unknown)
else()
    set(KLEINBOT_ARCH "${KLEINBOT_ARCH_RAW}")
endif()
set(KLEINBOT_COMPILER "${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")

file(GLOB_RECURSE CORE_SRC
    CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
)
list(REMOVE_ITEM CORE_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp)

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Command
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ComputerStatus
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Persistence
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Log
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Message
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Network
    ${CMAKE_CURRENT_SOURCE_DIR}/src/MessageQueue
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ModelApiCaller
    ${CMAKE_CURRENT_SOURCE_DIR}/src/submodules/CloudMusicID
    ${CMAKE_CURRENT_SOURCE_DIR}/src/UserSession
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ModelRegistry
)

include(cmake/Dependencies.cmake)
include(cmake/CompileWarnings.cmake)
kleinbot_configure_dependencies()

add_library(kleinbot_core STATIC ${CORE_SRC})
kleinbot_enable_warnings(kleinbot_core)
target_include_directories(kleinbot_core PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_features(kleinbot_core PUBLIC cxx_std_17)
target_link_libraries(kleinbot_core
    PUBLIC
        kleinbot_boost
        kleinbot_curl
        kleinbot_sqlite
)
if(WIN32)
    target_compile_definitions(kleinbot_core PUBLIC
        _WIN32_WINNT=0x0A00
        WINVER=0x0A00
    )
    target_link_libraries(kleinbot_core PUBLIC ws2_32 iphlpapi mswsock)
endif()

# 版本头刷新：configure 时先执行一次保证头文件存在；之后每次构建都重新查询 git
# 短哈希并按需更新头文件（内容不变不落盘，不触发重编），commit 后无需手动重新 configure
set(KLEINBOT_REFRESH_ARGS
    "-DKLEINBOT_TEMPLATE=${CMAKE_CURRENT_SOURCE_DIR}/cmake/KleinVersion.h.in"
    "-DKLEINBOT_HEADER_OUT=${CMAKE_CURRENT_BINARY_DIR}/generated/KleinVersion.h"
    "-DKLEINBOT_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
    "-DKLEINBOT_VERSION=${PROJECT_VERSION}"
    "-DKLEINBOT_VERSION_SUFFIX=${KLEINBOT_VERSION_SUFFIX}"
    "-DKLEINBOT_ARCH=${KLEINBOT_ARCH}"
    "-DKLEINBOT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DKLEINBOT_COMPILER=${KLEINBOT_COMPILER}"
    "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
)
execute_process(COMMAND ${CMAKE_COMMAND} ${KLEINBOT_REFRESH_ARGS}
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RefreshVersion.cmake")
add_custom_target(kleinbot_refresh_version
    COMMAND ${CMAKE_COMMAND} ${KLEINBOT_REFRESH_ARGS}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/RefreshVersion.cmake"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/generated/KleinVersion.h"
    COMMENT "刷新版本信息（git 短哈希）"
)
# 挂到核心库上：可执行文件与 tests 都经由 kleinbot_core 拿到最新版本头
add_dependencies(kleinbot_core kleinbot_refresh_version)

add_executable(KleinBot src/main.cpp)
kleinbot_enable_warnings(KleinBot)
set_target_properties(KleinBot PROPERTIES OUTPUT_NAME ${KLEINBOT_OUTPUT_NAME})
target_link_libraries(KleinBot PRIVATE kleinbot_core)
if(MINGW AND KLEINBOT_STATIC_MINGW_RUNTIME)
    target_link_options(KleinBot PRIVATE
        -static
        -static-libgcc
        -static-libstdc++
    )
endif()

# Web 面板页面是运行时资源：文件变化即同步到可执行文件目录（POST_BUILD 只在重链时触发，
# 纯前端改动不会重链，所以用依赖 panel.html 的独立目标保证增量构建也能同步）
add_custom_target(panel_page_sync ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/src/WebUI/panel.html"
            "$<TARGET_FILE_DIR:KleinBot>/panel.html"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/WebUI/panel.html"
)
add_dependencies(KleinBot panel_page_sync)

# include(CTest) 自带的 BUILD_TESTING 默认总是开，手动 cmake 出发布版时会连测试和
# 评测工具一起编。抢在它之前声明，让默认值跟着构建类型走；命令行、预设或缓存里已有的值优先
option(BUILD_TESTING "Build the tests and evaluation tools" ${KLEINBOT_BUILD_TESTING_DEFAULT})
include(CTest)
if(BUILD_TESTING)
    kleinbot_configure_test_dependencies()
    # 离线回放的请求导出（评测工具，tools/replay）：只在开着测试的构建里编，不进发布包
    add_subdirectory(tools/replay)
    # 命令行对话（tools/console）：同样只在这里编
    add_subdirectory(tools/console)
    if(TARGET GTest::gtest_main)
        add_subdirectory(tests)
    else()
        message(WARNING "GoogleTest not found; tests will not be built")
    endif()
endif()
