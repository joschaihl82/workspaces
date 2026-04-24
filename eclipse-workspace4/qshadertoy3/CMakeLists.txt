cmake_minimum_required(VERSION 3.16)

project(GLSLShadertoyEditor LANGUAGES CXX)

# Require C++17
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Enable automoc/autouic/autorcc
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

# Default build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Source files
set(SRC
    qshadertoy.cpp
)

add_executable(${PROJECT_NAME} ${SRC})

# Try to find Qt5 OpenGLWidgets first (provides QOpenGLWidget)
find_package(Qt5 COMPONENTS Widgets OpenGLWidgets QUIET)

if (Qt5_FOUND AND TARGET Qt5::OpenGLWidgets)
    message(STATUS "Found Qt5 with OpenGLWidgets. Using Qt5.")
    set(USE_QT_VERSION 5)
    target_link_libraries(${PROJECT_NAME} PRIVATE Qt5::Widgets Qt5::OpenGLWidgets)
else()
    # Try Qt6 as a fallback (some systems have Qt6 only)
    find_package(Qt6 COMPONENTS Widgets OpenGLWidgets QUIET)
    if (Qt6_FOUND AND TARGET Qt6::OpenGLWidgets)
        message(WARNING "Qt5 OpenGLWidgets not found; Qt6 OpenGLWidgets found. Falling back to Qt6.")
        set(USE_QT_VERSION 6)
        target_link_libraries(${PROJECT_NAME} PRIVATE Qt6::Widgets Qt6::OpenGLWidgets)
    else()
        # Neither Qt5::OpenGLWidgets nor Qt6::OpenGLWidgets found -> give clear instructions
        message(FATAL_ERROR
            "Could not find Qt OpenGLWidgets (QOpenGLWidget) for Qt5 or Qt6.\n\n"
            "This project requires the Qt OpenGLWidgets module (provides QOpenGLWidget).\n\n"
            "Possible fixes:\n"
            "  1) Install the Qt OpenGL development package for your distribution.\n"
            "     Debian/Ubuntu (system Qt5):\n"
            "       sudo apt update && sudo apt install qtbase5-dev libqt5opengl5-dev qttools5-dev-tools\n\n"
            "     Debian/Ubuntu (system Qt6):\n"
            "       sudo apt update && sudo apt install qt6-base-dev libqt6opengl-dev qt6-tools-dev\n\n"
            "     Fedora (Qt5):\n"
            "       sudo dnf install qt5-qtbase-devel qt5-qtbase-gui qt5-qtbase-opengl\n\n"
            "  2) If you use a custom Qt installation, run CMake with -DCMAKE_PREFIX_PATH=/path/to/Qt\n"
            "     Example:\n"
            "       cmake -DCMAKE_PREFIX_PATH=/opt/Qt5.15.2/5.15.2/gcc_64 -G Ninja ..\n\n"
            "  3) After installing or pointing to the correct Qt, delete your build directory (or CMakeCache.txt) and re-run CMake.\n\n"
            "If you need help locating your Qt installation, list directories under /usr/lib*/cmake/Qt5 or /opt/Qt.\n"
        )
    endif()
endif()

# Optionally link Qt OpenGL module if available (helps on some platforms)
if (USE_QT_VERSION STREQUAL "5")
    find_package(Qt5 COMPONENTS OpenGL QUIET)
    if (Qt5OpenGL_FOUND)
        target_link_libraries(${PROJECT_NAME} PRIVATE Qt5::OpenGL)
    endif()
elseif (USE_QT_VERSION STREQUAL "6")
    find_package(Qt6 COMPONENTS OpenGL QUIET)
    if (Qt6OpenGL_FOUND)
        target_link_libraries(${PROJECT_NAME} PRIVATE Qt6::OpenGL)
    endif()
endif()

# Also try to link system OpenGL (helps on some Linux setups)
find_package(OpenGL QUIET)
if (OPENGL_FOUND)
    target_link_libraries(${PROJECT_NAME} PRIVATE OpenGL::GL)
endif()

# Ensure autogen include dir is available for moc-generated headers
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
)

# Compiler warnings (optional)
if (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /W4 /permissive-)
else()
    target_compile_options(${PROJECT_NAME} PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Install rule (optional)
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)

# Summary messages
message(STATUS "Configured ${PROJECT_NAME}")
message(STATUS " - CMAKE_BUILD_TYPE = ${CMAKE_BUILD_TYPE}")
if (DEFINED USE_QT_VERSION)
    message(STATUS " - Using Qt${USE_QT_VERSION}")
else()
    message(STATUS " - Qt OpenGLWidgets not configured (fatal error would have occurred earlier)")
endif()
if (OPENGL_FOUND)
    message(STATUS " - System OpenGL found and linked")
endif()
