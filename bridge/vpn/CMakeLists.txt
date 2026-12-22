cmake_minimum_required(VERSION 3.20)

# The VPN bridge on the development host, for its unit tests and the
# integration tests against the vpntest VM (tests/README.md). The shipping
# build is scripts/build-vpn-xcframework.sh, which compiles the same sources
# for iOS, the Simulator and Mac Catalyst against the OpenSSL in
# FreeRDP.xcframework.

project(mremote_vpn_bridge VERSION 0.1.0 LANGUAGES C)

include(CTest)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

set(MR_LWIP_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../.build/vpn/src/lwip"
    CACHE PATH "The pinned lwIP checkout (scripts/build-vpn-xcframework.sh --fetch-only fetches it)")
set(MR_VPN_SANITIZER "none" CACHE STRING "Sanitizer: none, address, undefined, or thread")

if(NOT EXISTS "${MR_LWIP_SOURCE_DIR}/src/core/tcp.c")
    message(FATAL_ERROR "lwIP not found at ${MR_LWIP_SOURCE_DIR}; run scripts/build-vpn-xcframework.sh --fetch-only")
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/lwip-sources.cmake)

add_library(mremote_lwip STATIC ${MR_LWIP_SOURCES})
target_include_directories(mremote_lwip PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/config"
    "${MR_LWIP_SOURCE_DIR}/src/include")
target_compile_options(mremote_lwip PRIVATE -w)

add_library(mremote_vpn_bridge STATIC ${MR_VPN_SOURCES})
target_compile_features(mremote_vpn_bridge PUBLIC c_std_11)
target_include_directories(mremote_vpn_bridge PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(mremote_vpn_bridge PUBLIC mremote_lwip OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
target_compile_options(mremote_vpn_bridge PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)

if(NOT MR_VPN_SANITIZER STREQUAL "none")
    foreach(_target mremote_lwip mremote_vpn_bridge)
        target_compile_options(${_target} PUBLIC -fsanitize=${MR_VPN_SANITIZER} -fno-omit-frame-pointer -g)
        target_link_options(${_target} PUBLIC -fsanitize=${MR_VPN_SANITIZER})
    endforeach()
endif()

if(BUILD_TESTING)
    target_compile_definitions(mremote_vpn_bridge PUBLIC MR_VPN_TEST_HOOKS=1)
    add_executable(vpn_bridge_tests tests/vpn_bridge_tests.c tests/socks_client.c)
    target_link_libraries(vpn_bridge_tests PRIVATE mremote_vpn_bridge)
    target_include_directories(vpn_bridge_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(vpn_bridge_tests PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)
    add_test(NAME vpn_bridge_unit COMMAND vpn_bridge_tests)
endif()

if(BUILD_TESTING)
    add_executable(softether_tests tests/softether_tests.c)
    target_link_libraries(softether_tests PRIVATE mremote_vpn_bridge)
    target_include_directories(softether_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_options(softether_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME softether COMMAND softether_tests)
    add_executable(vpn_live tests/vpn_live.c tests/socks_client.c)
    target_link_libraries(vpn_live PRIVATE mremote_vpn_bridge)
    target_compile_options(vpn_live PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)
endif()
