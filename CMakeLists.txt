cmake_minimum_required(VERSION 3.20)

project(vscreen VERSION 0.1.0 LANGUAGES CXX)

add_executable(vscreen WIN32
    src/main.cpp
)

target_compile_features(vscreen PRIVATE cxx_std_20)

target_compile_definitions(vscreen PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

target_link_libraries(vscreen PRIVATE
    d3d11
    dxgi
    d3dcompiler
    user32
    gdi32
)

if(MSVC)
    target_compile_options(vscreen PRIVATE /W4 /EHsc /utf-8)
endif()
