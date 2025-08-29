cmake_minimum_required(VERSION 3.15)
project(camrec_single LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(SOURCES
    main.cpp
    sqlite3.c
)

# Опция выбора
set(BUILD_ONLY "both" CACHE STRING "Target build type: linux | windows | both")

# ===== Linux native =====
if (UNIX AND (BUILD_ONLY STREQUAL "linux" OR BUILD_ONLY STREQUAL "both"))
    add_executable(camrec_single ${SOURCES})

    target_link_libraries(camrec_single
        avformat
        avcodec
        avutil
        pthread
        dl
    )

    set_target_properties(camrec_single PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/linux
    )
endif()

# ===== Windows native =====
if (WIN32 AND (BUILD_ONLY STREQUAL "windows" OR BUILD_ONLY STREQUAL "both"))
    add_executable(camrec_single ${SOURCES})

    target_link_libraries(camrec_single
        avformat
        avcodec
        avutil
        sqlite3
        ws2_32
    )

    set_target_properties(camrec_single PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/windows
    )
endif()

# ===== Linux cross-build Windows (через MinGW) =====
if (UNIX AND (BUILD_ONLY STREQUAL "windows" OR BUILD_ONLY STREQUAL "both"))
    find_program(MINGW_CXX x86_64-w64-mingw32-g++)
    if (MINGW_CXX)
        message(STATUS "Found MinGW cross-compiler: ${MINGW_CXX}")

        add_executable(camrec_single_win ${SOURCES})

        set_target_properties(camrec_single_win PROPERTIES
            OUTPUT_NAME "camrec_single.exe"
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin/windows
        )

        target_compile_options(camrec_single_win PRIVATE -fpermissive)
        target_link_options(camrec_single_win PRIVATE -static)

        target_link_libraries(camrec_single_win
            avformat
            avcodec
            avutil
            ws2_32
        )
    endif()
endif()