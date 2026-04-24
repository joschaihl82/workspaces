cmake_minimum_required(VERSION 3.16)
project(xmms_clone_mp3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Allow user to override Qt location
if(NOT DEFINED CMAKE_PREFIX_PATH)
  set(CMAKE_PREFIX_PATH "" CACHE PATH "Path to Qt installation prefix")
endif()

# Find Qt5 components
find_package(Qt5 REQUIRED COMPONENTS Widgets Multimedia)

# Explicit source list to avoid accidentally including build-tree files
set(SOURCES
  ${CMAKE_SOURCE_DIR}/ymms.cpp
)

# Fail early if source is missing
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/ymms.cpp")
  message(FATAL_ERROR "Source file ymms.cpp not found in project root. Place ymms.cpp in the project root or update SOURCES.")
endif()

add_executable(${PROJECT_NAME} ${SOURCES})

# Enable Qt automoc/autouic/autorcc
set_target_properties(${PROJECT_NAME} PROPERTIES
  AUTOMOC ON
  AUTOUIC ON
  AUTORCC ON
)

target_link_libraries(${PROJECT_NAME}
  Qt5::Widgets
  Qt5::Multimedia
)

# Optional install rule
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)
