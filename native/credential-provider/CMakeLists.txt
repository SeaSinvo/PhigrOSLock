cmake_minimum_required(VERSION 3.20)
project(PhigrOSCredentialProvider LANGUAGES CXX)

add_library(PhigrOSCredentialProvider SHARED
    src/PhigrOSCredentialProvider.cpp
    src/PhigrOSCredentialProvider.def
)

set_target_properties(PhigrOSCredentialProvider PROPERTIES
    PREFIX ""
    OUTPUT_NAME "PhigrOSCredentialProvider"
)

target_compile_definitions(PhigrOSCredentialProvider PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)
target_compile_options(PhigrOSCredentialProvider PRIVATE /W3 /EHsc)
target_link_libraries(PhigrOSCredentialProvider PRIVATE ole32 shlwapi secur32 advapi32)