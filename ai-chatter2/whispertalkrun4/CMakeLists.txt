cmake_minimum_required(VERSION 3.10)
project(talkllama C CXX)

# Set your C/C++ standards
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Collect all .c and .cpp files in src/
file(GLOB SRC_FILES
    "${CMAKE_SOURCE_DIR}/src/*.c"
    "${CMAKE_SOURCE_DIR}/src/*.cpp"
)

# Create the executable
add_executable(talkllama ${SRC_FILES})
target_link_libraries(talkllama PRIVATE asound SDL2)
target_compile_options(talkllama PRIVATE -O3 -ffast-math -march=native -fno-finite-math-only -D_USE_ALSA -DWHISPER_BLAS=OFF -DGGML_USE_CPU=ON -DGGML_BLAS=OFF -DGGML_DNNL=OFF)
