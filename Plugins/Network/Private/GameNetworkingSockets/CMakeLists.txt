# Copyright (c) 2026 Maho Engine contributors.
include(MahoThirdParty)
_maho_bind_local_source(MAHO_GNS GameNetworkingSockets)
FetchContent_Declare(maho_gns
    GIT_REPOSITORY https://github.com/ValveSoftware/GameNetworkingSockets.git
    GIT_TAG 27706bd740db333167f4c6b7f7bf7723479f8aaa
    GIT_SUBMODULES ""
    SOURCE_SUBDIR not-added-automatically)
FetchContent_MakeAvailable(maho_gns)

# Direct IP only. No Steam account, WebRTC, ICE or implicit signalling.
set(BUILD_SHARED_LIB OFF)
set(BUILD_STATIC_LIB ON)
set(BUILD_TESTS OFF)
set(BUILD_TOOLS OFF)
set(BUILD_EXAMPLES OFF)
set(ENABLE_ICE OFF)
set(USE_STEAMWEBRTC OFF)
set(Protobuf_USE_STATIC_LIBS ON)
# Preserve the directory-local selection across upstream set(... CACHE).
set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
if(WIN32)
    set(USE_CRYPTO BCrypt)
else()
    set(USE_CRYPTO OpenSSL)
endif()
if(MSVC AND NOT MAHO_MODULAR)
    set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
endif()
# A resident shared protobuf registry retains the generated descriptors
# across provider unload. Loading the plugin a second time then aborts.
set(protobuf_MODULE_COMPATIBLE ON)
find_package(Protobuf QUIET CONFIG)
if(NOT Protobuf_FOUND)
    find_package(Protobuf MODULE REQUIRED)
endif()
get_target_property(_protobuf_kind protobuf::libprotobuf TYPE)
get_target_property(_protobuf_lib protobuf::libprotobuf IMPORTED_LOCATION)
get_target_property(_protobuf_release protobuf::libprotobuf IMPORTED_LOCATION_RELEASE)
if(_protobuf_kind STREQUAL "SHARED_LIBRARY" OR
   "${_protobuf_lib};${_protobuf_release}" MATCHES "[.](so|dylib|dll)([.;]|$)")
    message(FATAL_ERROR "GameTransport requires private static protobuf (PIC for modular hosts).")
endif()
add_subdirectory("${maho_gns_SOURCE_DIR}" "${maho_gns_BINARY_DIR}" EXCLUDE_FROM_ALL)
_maho_configure_third_party_target(GameNetworkingSockets_s)
if(MSVC)
    target_compile_options(GameNetworkingSockets_s PRIVATE /O2)
endif()
target_compile_definitions(GameNetworkingSockets_s PRIVATE NDEBUG)

function(maho_game_transport_provider target)
    maho_add_plugin(NAME ${target} MODULE GameTransport ${ARGN}
        SOURCES GameTransport.cpp PRIVATE_DEPS Maho::Network GameNetworkingSockets::static)
    if(MAHO_MODULAR AND MAHO_PLATFORM STREQUAL "Linux")
        target_link_options(${target} PRIVATE "-Wl,--exclude-libs,ALL")
    endif()
endfunction()

maho_game_transport_provider(MahoGameTransport DEFAULT)
if(BUILD_TESTING AND MAHO_TEST_GAME_TRANSPORT AND NOT MAHO_MOBILE)
    maho_game_transport_provider(TestImpairedGameTransport)
    target_compile_definitions(TestImpairedGameTransport PRIVATE MAHO_TEST_IMPAIRED_PATH=1)
endif()
