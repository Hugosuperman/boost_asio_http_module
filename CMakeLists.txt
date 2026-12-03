# hiredist_beast_http: 基于 Boost.Asio + Boost.Beast 的异步 HTTP 客户端
#
# 依赖范围最小化：
#   - Boost.Asio：header-only（自 Boost 1.66），无需编译库
#   - Boost.Beast：header-only，无需编译库
#   - Boost.System：header-only（自 Boost 1.70），error_code 类型定义
#   - Boost.Container / Boost.StringRef / Boost.TypeTraits / Boost.Core
#     等均为 Asio/Beast 的传递头依赖，自动包含
#   - 已裁剪出 14MB 的 Boost 头文件子集放在 third_party/boost/，
#     默认优先使用，无需安装系统 Boost（完整 Boost 头文件约 174MB）
#   - 系统库：pthread（Linux）、ws2_32（Windows）
#
# 不需要：boost_thread / boost_context / boost_fiber / OpenSSL
# 当前只支持 plain HTTP，HTTPS 需后续引入 boost::asio::ssl + OpenSSL。
#
# 单独构建（不依赖根工程）：
#   cmake -S boost_asio_http_module -B build_beast
#   cmake --build build_beast
#
# 也可由根工程通过 add_subdirectory 引入。

cmake_minimum_required(VERSION 3.14)

# 单独构建时提供 project()；被根工程引入时沿用根工程
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(hiredist_beast_http VERSION 1.0.0 LANGUAGES CXX)

    # 可执行文件统一输出到模块下的 bin/（build/ 只放编译中间产物）
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/bin)
endif()

# ----------------------------------------------------------------------------
# C++ 标准：C++14（Boost.Asio / Beast 1.70+ 最低要求 C++11，本模块兼容 C++14）
# ----------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ----------------------------------------------------------------------------
# Boost 头文件来源
#   优先使用模块自带的精简子集 third_party/boost（约 14MB，仅含 Asio /
#   Beast / System 及其传递依赖，保留各平台实现以支持 Linux）
#   仅在找不到自带子集时才回退到系统安装的 Boost（>= 1.70）
# ----------------------------------------------------------------------------
set(HIREDIST_BUNDLED_BOOST "${CMAKE_CURRENT_SOURCE_DIR}/third_party/boost")

if(EXISTS "${HIREDIST_BUNDLED_BOOST}/boost/asio.hpp")
    set(HIREDIST_BOOST_INCLUDE_DIRS "${HIREDIST_BUNDLED_BOOST}")
    message(STATUS "hiredist_beast_http: using bundled Boost headers (${HIREDIST_BUNDLED_BOOST})")
else()
    # Homebrew keg-only Boost 路径提示
    if(APPLE AND EXISTS "/opt/homebrew/opt/boost")
        list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew/opt/boost")
    elseif(APPLE AND EXISTS "/usr/local/opt/boost")
        list(APPEND CMAKE_PREFIX_PATH "/usr/local/opt/boost")
    endif()

    # CONFIG 模式优先；回退到 MODULE 模式
    # CMake 4.x 移除了 FindBoost 模块，显式恢复旧策略以兼容 MODULE 回退
    if(POLICY CMP0167)
        cmake_policy(SET CMP0167 OLD)
    endif()
    find_package(Boost 1.70 QUIET CONFIG)
    if(NOT Boost_FOUND)
        find_package(Boost 1.70 QUIET)
    endif()
    if(NOT Boost_FOUND)
        message(FATAL_ERROR
            "Boost >= 1.70 not found and bundled subset is missing. "
            "Restore boost_asio_http_module/third_party/boost or install Boost.")
    endif()
    message(STATUS "hiredist_beast_http: using system Boost ${Boost_VERSION} from ${Boost_INCLUDE_DIRS}")
    set(HIREDIST_BOOST_INCLUDE_DIRS ${Boost_INCLUDE_DIRS})
endif()

# ----------------------------------------------------------------------------
# 静态库 hiredist_beast_http
# ----------------------------------------------------------------------------
add_library(hiredist_beast_http STATIC
    src/boost_http_client.cpp
    src/stale_retry_policy.h
    include/boost_http_client.h
    include/shared_mutex.h
)

target_include_directories(hiredist_beast_http
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Boost 头文件目录（自带子集或系统 Boost，均为 header-only）
target_include_directories(hiredist_beast_http SYSTEM PUBLIC
    ${HIREDIST_BOOST_INCLUDE_DIRS}
)

# 系统 Boost 旧版本（< 1.70）可能需要链接 Boost.System；
# 自带子集为 1.85，纯 header-only，无需链接
if(TARGET Boost::system)
    target_link_libraries(hiredist_beast_http PUBLIC Boost::system)
elseif(Boost_SYSTEM_LIBRARY)
    target_link_libraries(hiredist_beast_http PUBLIC ${Boost_SYSTEM_LIBRARY})
endif()

# 系统线程库（Asio 依赖 pthread_setname_np 等）
find_package(Threads REQUIRED)
target_link_libraries(hiredist_beast_http PUBLIC Threads::Threads)

# Linux 上需要 librt
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(hiredist_beast_http PUBLIC rt)
endif()

# ----------------------------------------------------------------------------
# 示例程序 beast_http_demo
# ----------------------------------------------------------------------------
add_executable(beast_http_demo examples/beast_http_demo.cpp)
target_link_libraries(beast_http_demo PRIVATE hiredist_beast_http)

# ----------------------------------------------------------------------------
# 单元测试（纯函数，不依赖网络 / 线程）
#   cmake --build build_beast --target beast_http_unit_tests
#   ctest --test-dir build_beast --output-on-failure
# ----------------------------------------------------------------------------
option(HIREDIST_BEAST_HTTP_BUILD_TESTS "Build unit tests for beast_http" ON)
if(HIREDIST_BEAST_HTTP_BUILD_TESTS)
    enable_testing()
    add_executable(beast_http_unit_tests tests/test_stale_retry_policy.cpp)
    target_link_libraries(beast_http_unit_tests PRIVATE hiredist_beast_http)
    target_include_directories(beast_http_unit_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME stale_retry_policy COMMAND beast_http_unit_tests)

    # 读写锁（pthread_rwlock / SRWLOCK 封装，需真实多线程）
    add_executable(beast_http_shared_mutex_tests tests/test_shared_mutex.cpp)
    target_link_libraries(beast_http_shared_mutex_tests
        PRIVATE hiredist_beast_http Threads::Threads)
    add_test(NAME shared_mutex COMMAND beast_http_shared_mutex_tests)
endif()

# ----------------------------------------------------------------------------
# APNs（HTTP/2 over TLS）：
#   - TLS / 底层 I/O：Beast + OpenSSL
#   - HTTP/2 协议引擎：nghttp2
#   - JWT（ES256）：OpenSSL
# 两个依赖任一缺失时跳过，不影响原有 HTTP/1.1 客户端。
# ----------------------------------------------------------------------------
find_package(OpenSSL QUIET)

option(HIREDIST_USE_BUNDLED_NGHTTP2
       "优先使用 third_party/nghttp2 内置库（musl 等不兼容环境可关闭）" ON)

# nghttp2：优先使用模块内置 third_party/nghttp2。
#   - macOS arm64：libnghttp2.14.dylib（@rpath；静态库回退）
#   - Linux x86_64 / aarch64：lib/linux/<arch>/libnghttp2.so.14（按 SONAME 动态依赖）
#   - 其他情况：回退系统安装
set(HIREDIST_NGHTTP2_BUNDLED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nghttp2)
set(HIREDIST_NGHTTP2_DYLIB ${HIREDIST_NGHTTP2_BUNDLED_DIR}/lib/libnghttp2.14.dylib)
set(HIREDIST_NGHTTP2_STATIC ${HIREDIST_NGHTTP2_BUNDLED_DIR}/lib/libnghttp2.a)
set(HIREDIST_NGHTTP2_BUNDLED_SHARED "")

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    set(HIREDIST_NGHTTP2_LINUX_ARCH x86_64)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(HIREDIST_NGHTTP2_LINUX_ARCH aarch64)
endif()
set(HIREDIST_NGHTTP2_LINUX_SO
    ${HIREDIST_NGHTTP2_BUNDLED_DIR}/lib/linux/${HIREDIST_NGHTTP2_LINUX_ARCH}/libnghttp2.so.14)

if(HIREDIST_USE_BUNDLED_NGHTTP2 AND APPLE AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "arm64" AND
   EXISTS ${HIREDIST_NGHTTP2_BUNDLED_DIR}/include/nghttp2/nghttp2.h AND
   (EXISTS ${HIREDIST_NGHTTP2_DYLIB} OR EXISTS ${HIREDIST_NGHTTP2_STATIC}))
    set(NGHTTP2_INCLUDE_DIR ${HIREDIST_NGHTTP2_BUNDLED_DIR}/include
        CACHE PATH "nghttp2 include dir" FORCE)
    if(EXISTS ${HIREDIST_NGHTTP2_DYLIB})
        set(NGHTTP2_LIBRARY ${HIREDIST_NGHTTP2_DYLIB}
            CACHE FILEPATH "nghttp2 library" FORCE)
        set(HIREDIST_NGHTTP2_BUNDLED_SHARED ${HIREDIST_NGHTTP2_DYLIB})
        # 可执行文件通过 @rpath 定位内置动态库：
        #   - 绝对路径：构建目录内直接运行
        #   - @executable_path 相对路径：bin/ 与 third_party/ 一起分发时可重定位
        set(CMAKE_BUILD_RPATH
            "${HIREDIST_NGHTTP2_BUNDLED_DIR}/lib;@executable_path/../third_party/nghttp2/lib")
        message(STATUS "hiredist_apns: using bundled nghttp2 dylib "
                       "(${HIREDIST_NGHTTP2_DYLIB})")
    else()
        set(NGHTTP2_LIBRARY ${HIREDIST_NGHTTP2_STATIC}
            CACHE FILEPATH "nghttp2 library" FORCE)
        message(STATUS "hiredist_apns: using bundled nghttp2 static "
                       "(${HIREDIST_NGHTTP2_STATIC})")
    endif()
elseif(HIREDIST_USE_BUNDLED_NGHTTP2 AND UNIX AND NOT APPLE AND
       HIREDIST_NGHTTP2_LINUX_ARCH AND
       EXISTS ${HIREDIST_NGHTTP2_BUNDLED_DIR}/include/nghttp2/nghttp2.h AND
       EXISTS ${HIREDIST_NGHTTP2_LINUX_SO})
    set(NGHTTP2_INCLUDE_DIR ${HIREDIST_NGHTTP2_BUNDLED_DIR}/include
        CACHE PATH "nghttp2 include dir" FORCE)
    set(NGHTTP2_LIBRARY ${HIREDIST_NGHTTP2_LINUX_SO}
        CACHE FILEPATH "nghttp2 library" FORCE)
    set(HIREDIST_NGHTTP2_BUNDLED_SHARED ${HIREDIST_NGHTTP2_LINUX_SO})
    # Linux 使用 $ORIGIN 相对 rpath，bin/ 与 third_party/ 可整体搬移
    set(CMAKE_BUILD_RPATH
        "${HIREDIST_NGHTTP2_BUNDLED_DIR}/lib/linux/${HIREDIST_NGHTTP2_LINUX_ARCH};$ORIGIN/../third_party/nghttp2/lib/linux/${HIREDIST_NGHTTP2_LINUX_ARCH}")
    message(STATUS "hiredist_apns: using bundled nghttp2 .so "
                   "(${HIREDIST_NGHTTP2_LINUX_SO})")
else()
    find_path(NGHTTP2_INCLUDE_DIR nghttp2/nghttp2.h
        HINTS /opt/homebrew/include /usr/local/include /usr/include
              $ENV{HIREDIST_NGHTTP2_ROOT}/include)
    find_library(NGHTTP2_LIBRARY NAMES nghttp2
        HINTS /opt/homebrew/lib /usr/local/lib /usr/lib
              $ENV{HIREDIST_NGHTTP2_ROOT}/lib)
endif()

if(OpenSSL_FOUND AND NGHTTP2_INCLUDE_DIR AND NGHTTP2_LIBRARY)
    message(STATUS "hiredist_apns: OpenSSL ${OPENSSL_VERSION}, nghttp2 ${NGHTTP2_LIBRARY}")

    # 共享传输层：TCP/TLS + ALPN，供 ApnsClient（及后续 HTTP 能力）复用
    add_library(hiredist_http_transport STATIC
        src/http_transport.cpp
        include/http_transport.h
    )
    target_include_directories(hiredist_http_transport PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_include_directories(hiredist_http_transport SYSTEM PUBLIC
        ${HIREDIST_BOOST_INCLUDE_DIRS}
    )
    target_link_libraries(hiredist_http_transport PUBLIC
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )

    # JWT 只依赖 OpenSSL，单独成库便于单测
    add_library(hiredist_apns_jwt STATIC
        src/apns_jwt.cpp
        include/apns_jwt.h
    )
    target_include_directories(hiredist_apns_jwt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(hiredist_apns_jwt PUBLIC OpenSSL::Crypto)

    add_library(hiredist_apns STATIC
        src/apns_client.cpp
        include/apns_client.h
    )
    target_include_directories(hiredist_apns PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_include_directories(hiredist_apns SYSTEM PUBLIC
        ${HIREDIST_BOOST_INCLUDE_DIRS}
        ${NGHTTP2_INCLUDE_DIR}
    )
    target_link_libraries(hiredist_apns PUBLIC
        hiredist_apns_jwt
        hiredist_http_transport
        OpenSSL::Crypto
        ${NGHTTP2_LIBRARY}
        Threads::Threads
    )

    add_executable(apns_demo examples/apns_demo.cpp)
    target_link_libraries(apns_demo PRIVATE hiredist_apns)

    # 动态库分发：cmake --install 生成可重定位布局
    #   <prefix>/bin/apns_demo
    #   <prefix>/lib/libnghttp2.14.dylib | libnghttp2.so.14
    #   <prefix>/licenses/COPYING
    # 可执行文件使用相对 rpath，整个目录可任意移动
    if(APPLE)
        set(HIREDIST_INSTALL_RPATH "@executable_path/../lib")
    else()
        set(HIREDIST_INSTALL_RPATH "$ORIGIN/../lib")
    endif()
    set_target_properties(apns_demo PROPERTIES
        INSTALL_RPATH "${HIREDIST_INSTALL_RPATH}")
    install(TARGETS apns_demo RUNTIME DESTINATION bin)
    if(HIREDIST_NGHTTP2_BUNDLED_SHARED)
        install(FILES ${HIREDIST_NGHTTP2_BUNDLED_SHARED} DESTINATION lib)
        install(FILES ${HIREDIST_NGHTTP2_BUNDLED_DIR}/COPYING
                DESTINATION licenses)
    endif()

    if(HIREDIST_BEAST_HTTP_BUILD_TESTS)
        add_executable(apns_jwt_tests tests/test_apns_jwt.cpp)
        target_link_libraries(apns_jwt_tests PRIVATE hiredist_apns_jwt)
        add_test(NAME apns_jwt COMMAND apns_jwt_tests)
    endif()
else()
    message(STATUS "hiredist_apns skipped: OpenSSL or nghttp2 not found")
endif()

# ----------------------------------------------------------------------------
# 安装
# ----------------------------------------------------------------------------
include(GNUInstallDirs)

install(TARGETS hiredist_beast_http
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})

if(TARGET hiredist_http_transport)
    install(TARGETS hiredist_http_transport hiredist_apns_jwt hiredist_apns
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/hiredist/beast_http)
