# C++ property sync (C++17-compatible code under the repo's cxx_std_20
# convention) — cross-checked twin of modules/script/lua/property_sync/.
# Zero apollo dependencies (standard library only), same minimal-dep
# discipline as the script module hosting it.
add_library(apollo_property_sync STATIC
    src/property_sync.cpp
)
add_library(apollo::property_sync ALIAS apollo_property_sync)

target_include_directories(apollo_property_sync
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(apollo_property_sync PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(apollo_property_sync PRIVATE /utf-8)
endif()
