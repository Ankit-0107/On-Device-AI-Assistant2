cmake_minimum_required(VERSION 3.31.6)

project("ai-chat" VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED true)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED true)

set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}"   CACHE STRING "" FORCE)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}" CACHE STRING "" FORCE)

# --------------------------------------------------------------------------
# AI Chat library
# --------------------------------------------------------------------------

if(DEFINED ANDROID_ABI)
    message(STATUS "Detected Android ABI: ${ANDROID_ABI}")
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        set(GGML_SYSTEM_ARCH "ARM")
        set(GGML_CPU_KLEIDIAI ON)
        set(GGML_OPENMP ON)
        # W2.3: Enable Qualcomm Adreno OpenCL backend using link-time Khronos stub.
        # At runtime Android loads /vendor/lib64/libOpenCL.so via <uses-native-library>.
        set(OPENCL_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../third_party/opencl")
        set(OPENCL_HEADERS_DIR "${OPENCL_ROOT}/OpenCL-Headers")
        set(OPENCL_LIB_FILE "${OPENCL_ROOT}/build-android-arm64/libOpenCL.so")
        if(EXISTS "${OPENCL_HEADERS_DIR}/CL/cl.h" AND EXISTS "${OPENCL_LIB_FILE}")
            message(STATUS "Enabling GGML_OPENCL with Adreno kernels")
            set(OpenCL_INCLUDE_DIR "${OPENCL_HEADERS_DIR}" CACHE PATH "" FORCE)
            set(OpenCL_LIBRARY "${OPENCL_LIB_FILE}" CACHE FILEPATH "" FORCE)
            set(GGML_OPENCL ON CACHE BOOL "" FORCE)
            set(GGML_OPENCL_EMBED_KERNELS ON CACHE BOOL "" FORCE)
            set(GGML_OPENCL_USE_ADRENO_KERNELS ON CACHE BOOL "" FORCE)
            set(ENABLE_OPENCL_LINK ON)
        else()
            message(WARNING "OpenCL build deps not found; building arm64-v8a CPU-only")
            set(GGML_OPENCL OFF CACHE BOOL "" FORCE)
            set(ENABLE_OPENCL_LINK OFF)
        endif()
    elseif(ANDROID_ABI STREQUAL "x86_64")
        set(GGML_SYSTEM_ARCH "x86")
        set(GGML_CPU_KLEIDIAI OFF)
        set(GGML_OPENMP OFF)
        set(GGML_OPENCL OFF CACHE BOOL "" FORCE)
        set(ENABLE_OPENCL_LINK OFF)
        set(GGML_AVX OFF)
        set(GGML_AVX2 OFF)
        set(GGML_FMA OFF)
        set(GGML_F16C OFF)
    else()
        message(FATAL_ERROR "Unsupported ABI: ${ANDROID_ABI}")
    endif()
endif()

# Active full llama.cpp source tree lives at workspace root (../../../../../llama_cpp).
# Note: OfflineAssistant/llama.cpp/ is only an empty legacy stub directory.
set(LLAMA_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../llama_cpp")
add_subdirectory(${LLAMA_SRC} build-llama)

add_library(${CMAKE_PROJECT_NAME} SHARED
        ai_chat.cpp
        embedding_jni.cpp)

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
        GGML_SYSTEM_ARCH=${GGML_SYSTEM_ARCH}
        GGML_CPU_KLEIDIAI=$<BOOL:${GGML_CPU_KLEIDIAI}>
        GGML_OPENMP=$<BOOL:${GGML_OPENMP}>
)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
        ${LLAMA_SRC}
        ${LLAMA_SRC}/common
        ${LLAMA_SRC}/include
        ${LLAMA_SRC}/ggml/include
        ${LLAMA_SRC}/ggml/src)

target_link_libraries(${CMAKE_PROJECT_NAME}
        llama
        llama-common
        ggml
        ggml-base
        ggml-cpu
        $<$<BOOL:${ENABLE_OPENCL_LINK}>:ggml-opencl>
        android
        log)
