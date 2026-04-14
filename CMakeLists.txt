cmake_minimum_required(VERSION 3.20)
project(RawCPSTester LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(RawCPSTester WIN32 main.cpp)

target_compile_definitions(RawCPSTester PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(RawCPSTester PRIVATE
    winmm
)

if (MSVC)
    set_property(TARGET RawCPSTester PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )

    target_compile_options(RawCPSTester PRIVATE
        /utf-8
        /permissive-
        /W4
        /EHsc
        /GR-
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:Release>:/Ot>
        $<$<CONFIG:Release>:/Oi>
        $<$<CONFIG:Release>:/GL>
        $<$<CONFIG:Release>:/GF>
        $<$<CONFIG:Release>:/Gy>
        $<$<CONFIG:Release>:/Gw>
        $<$<CONFIG:Release>:/fp:fast>
    )

    target_link_options(RawCPSTester PRIVATE
        /SUBSYSTEM:WINDOWS
        $<$<CONFIG:Release>:/LTCG>
        $<$<CONFIG:Release>:/OPT:REF>
        $<$<CONFIG:Release>:/OPT:ICF>
    )
endif()