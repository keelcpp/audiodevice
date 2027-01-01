cmake_minimum_required(VERSION 3.21)
project(keel_audiodevice VERSION 1.0.0 LANGUAGES CXX)

option(KEEL_AUDIODEVICE_NO_EXCEPTIONS_RTTI "Compile keel_audiodevice without C++ exceptions and RTTI" OFF)
option(KEEL_AUDIODEVICE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors in keel_audiodevice" ${PROJECT_IS_TOP_LEVEL})
option(KEEL_AUDIODEVICE_BUILD_TESTS "Build keel_audiodevice unit tests and header checks" ${PROJECT_IS_TOP_LEVEL})
option(KEEL_AUDIODEVICE_ENABLE_ASIO "Enable optional Steinberg ASIO backend on Windows (requires external ASIO SDK)" OFF)
option(KEEL_AUDIODEVICE_ENABLE_WEBAUDIO "Enable Emscripten WebAudio AudioWorklet backend (requires -pthread / COOP+COEP)" ON)
option(KEEL_AUDIODEVICE_ENABLE_USBAUDIO "Enable freestanding USB Audio PAL backend (get_usbaudio_backend)" OFF)
set(KEEL_AUDIODEVICE_ASIO_SDK_DIR "" CACHE PATH "Path to external Steinberg ASIO SDK root directory")

if(EMSCRIPTEN AND KEEL_AUDIODEVICE_ENABLE_WEBAUDIO)
    # Emscripten Wasm AudioWorklet requires shared memory (`atomics` + `bulk-memory`) across all translation units.
    add_compile_options(-pthread)
endif()

if(NOT TARGET keel::keel)
    find_package(keel QUIET CONFIG)
endif()
if(NOT TARGET keel::keel)
    include(FetchContent)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../keel/CMakeLists.txt" AND NOT DEFINED FETCHCONTENT_SOURCE_DIR_KEEL)
        set(FETCHCONTENT_SOURCE_DIR_KEEL "${CMAKE_CURRENT_SOURCE_DIR}/../keel" CACHE PATH "Local keel checkout")
    endif()
    if(KEEL_AUDIODEVICE_NO_EXCEPTIONS_RTTI)
        set(KEEL_NO_EXCEPTIONS_RTTI ON CACHE BOOL "" FORCE)
    endif()
    set(KEEL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(KEEL_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        keel
        GIT_REPOSITORY https://github.com/keelcpp/keel.git
        GIT_TAG        db60e336f83ea45ff9e6c70bf604c9810551119a
    )
    FetchContent_MakeAvailable(keel)
endif()

set(KEEL_AUDIODEVICE_SOURCES
    src/audiodevice.cpp
    src/backend_dummy.cpp
)

set(KEEL_AUDIODEVICE_DEFINES "")
set(KEEL_AUDIODEVICE_PRIVATE_INCLUDES "")

if(KEEL_FREESTANDING OR CMAKE_SYSTEM_NAME STREQUAL "Generic" OR KEEL_AUDIODEVICE_ENABLE_USBAUDIO)
    list(APPEND KEEL_AUDIODEVICE_DEFINES KEEL_AUDIODEVICE_HAS_USBAUDIO=1)
elseif(WIN32)
    list(APPEND KEEL_AUDIODEVICE_SOURCES src/backend_wasapi.cpp)
    list(APPEND KEEL_AUDIODEVICE_DEFINES KEEL_AUDIODEVICE_HAS_WASAPI=1)

    if(KEEL_AUDIODEVICE_ENABLE_ASIO)
        set(_ASIO_DIR "${KEEL_AUDIODEVICE_ASIO_SDK_DIR}")
        if("${_ASIO_DIR}" STREQUAL "" AND DEFINED ENV{ASIO_SDK_DIR})
            set(_ASIO_DIR "$ENV{ASIO_SDK_DIR}")
        endif()
        if("${_ASIO_DIR}" STREQUAL "" AND EXISTS "C:/Program Files/ASIOSDK/common/asio.h")
            set(_ASIO_DIR "C:/Program Files/ASIOSDK")
        endif()
        if(NOT EXISTS "${_ASIO_DIR}/common/asio.h" OR NOT EXISTS "${_ASIO_DIR}/common/iasiodrv.h")
            message(FATAL_ERROR
                "KEEL_AUDIODEVICE_ENABLE_ASIO=ON requires Steinberg ASIO SDK headers (common/asio.h, common/iasiodrv.h). "
                "Set -DKEEL_AUDIODEVICE_ASIO_SDK_DIR=<path-to-ASIOSDK>."
            )
        endif()
        list(APPEND KEEL_AUDIODEVICE_SOURCES src/backend_asio.cpp)
        list(APPEND KEEL_AUDIODEVICE_DEFINES KEEL_AUDIODEVICE_HAS_ASIO=1)
        list(APPEND KEEL_AUDIODEVICE_PRIVATE_INCLUDES "${_ASIO_DIR}/common")
        message(STATUS "keel_audiodevice: ASIO backend enabled using SDK at ${_ASIO_DIR}")
    endif()
elseif(EMSCRIPTEN)
    if(KEEL_AUDIODEVICE_ENABLE_WEBAUDIO)
        list(APPEND KEEL_AUDIODEVICE_SOURCES src/backend_webaudio.cpp)
        list(APPEND KEEL_AUDIODEVICE_DEFINES KEEL_AUDIODEVICE_HAS_WEBAUDIO=1)
    endif()
elseif(UNIX AND NOT APPLE)
    list(APPEND KEEL_AUDIODEVICE_SOURCES
        src/backend_alsa.cpp
        src/backend_jack.cpp
    )
    list(APPEND KEEL_AUDIODEVICE_DEFINES
        KEEL_AUDIODEVICE_HAS_ALSA=1
        KEEL_AUDIODEVICE_HAS_JACK=1
    )
endif()

add_library(keel_audiodevice STATIC ${KEEL_AUDIODEVICE_SOURCES})
add_library(keel::audiodevice ALIAS keel_audiodevice)

target_link_libraries(keel_audiodevice PUBLIC keel::keel)
target_compile_definitions(keel_audiodevice PRIVATE ${KEEL_AUDIODEVICE_DEFINES})

target_compile_features(keel_audiodevice PUBLIC cxx_std_20)
set_target_properties(keel_audiodevice PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)

target_include_directories(keel_audiodevice PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
if(KEEL_AUDIODEVICE_PRIVATE_INCLUDES)
    target_include_directories(keel_audiodevice SYSTEM PRIVATE ${KEEL_AUDIODEVICE_PRIVATE_INCLUDES})
endif()

if(KEEL_FREESTANDING OR CMAKE_SYSTEM_NAME STREQUAL "Generic")
    # Freestanding kernel PAL provides sync/threads and get_usbaudio_backend().
elseif(WIN32)
    target_link_libraries(keel_audiodevice PRIVATE ole32 uuid advapi32)
elseif(EMSCRIPTEN AND KEEL_AUDIODEVICE_ENABLE_WEBAUDIO)
    target_compile_options(keel_audiodevice PUBLIC -pthread)
    target_link_options(keel_audiodevice PUBLIC
        -pthread
        "SHELL:-sAUDIO_WORKLET=1"
        "SHELL:-sWASM_WORKERS=1"
        "SHELL:-sPTHREAD_POOL_SIZE=4"
    )
elseif(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(keel_audiodevice PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
endif()

if(MSVC)
    if(KEEL_AUDIODEVICE_NO_EXCEPTIONS_RTTI)
        string(REGEX REPLACE "/EH[a-z]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
        string(REGEX REPLACE "/GR" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
        target_compile_options(keel_audiodevice PUBLIC /EHs-c- /GR-)
        target_compile_definitions(keel_audiodevice PUBLIC _HAS_EXCEPTIONS=0)
    endif()
else()
    if(KEEL_AUDIODEVICE_NO_EXCEPTIONS_RTTI)
        target_compile_options(keel_audiodevice PUBLIC -fno-exceptions -fno-rtti)
    endif()
endif()

if(KEEL_AUDIODEVICE_BUILD_TESTS)
    enable_testing()
endif()

keel_enforce_guidelines(keel_audiodevice
    SCOPE ALL
    BAN_STL ON
    BAN_RAW_INTS ALL
    BAN_RAW_FLOATS ALL
    BAN_ARITHMETIC_STATIC_CAST ALL
    ALLOW_STDEXCEPT OFF
    HEADERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include"
    SCAN_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src"
    STANDALONE_HEADERS ${KEEL_AUDIODEVICE_BUILD_TESTS}
    TEST_NAME test_guidelines_headers
    WARNINGS ON
    WARNINGS_AS_ERRORS ${KEEL_AUDIODEVICE_WARNINGS_AS_ERRORS}
)

include(CMakePackageConfigHelpers)
install(TARGETS keel_audiodevice EXPORT keel_audiodeviceTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
install(DIRECTORY include/keel DESTINATION include)
install(EXPORT keel_audiodeviceTargets
    FILE keel_audiodeviceTargets.cmake
    NAMESPACE keel::
    DESTINATION lib/cmake/keel_audiodevice
)
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/keel_audiodeviceConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiodeviceConfig.cmake"
    INSTALL_DESTINATION lib/cmake/keel_audiodevice
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiodeviceConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiodeviceConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiodeviceConfigVersion.cmake"
    DESTINATION lib/cmake/keel_audiodevice
)

if(KEEL_AUDIODEVICE_BUILD_TESTS)
    add_executable(test_audiodevice tests/test_audiodevice.cpp)
    target_link_libraries(test_audiodevice PRIVATE keel::audiodevice)
    keel_enforce_guidelines(test_audiodevice
        SCOPE ALL
        BAN_STL ON
        BAN_RAW_INTS ALL
        BAN_RAW_FLOATS ALL
        BAN_ARITHMETIC_STATIC_CAST ALL
        ALLOW_STDEXCEPT OFF
        WARNINGS ON
        WARNINGS_AS_ERRORS ${KEEL_AUDIODEVICE_WARNINGS_AS_ERRORS}
    )
    if(EMSCRIPTEN)
        target_link_options(test_audiodevice PRIVATE "SHELL:-sINITIAL_MEMORY=33554432" "SHELL:-sSTACK_SIZE=262144")
    endif()
    add_test(NAME test_audiodevice COMMAND test_audiodevice)

    get_target_property(KEEL_CORE_INC_DIRS keel::keel INTERFACE_INCLUDE_DIRECTORIES)
    set(KEEL_CORE_INC_CLEAN "")
    foreach(IDIR IN LISTS KEEL_CORE_INC_DIRS)
        string(REGEX REPLACE "\\$<BUILD_INTERFACE:([^>]+)>" "\\1" IDIR_STRIPPED "${IDIR}")
        if(NOT IDIR_STRIPPED MATCHES "\\$<INSTALL_INTERFACE:" AND EXISTS "${IDIR_STRIPPED}")
            list(APPEND KEEL_CORE_INC_CLEAN "${IDIR_STRIPPED}")
        endif()
    endforeach()
    string(REPLACE ";" "|" KEEL_DEP_INC_JOINED "${KEEL_CORE_INC_CLEAN}")
    string(REPLACE ";" "|" KEEL_STD_INC_JOINED "${CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES}")

    add_test(
        NAME test_header_purity
        COMMAND ${CMAKE_COMMAND}
            "-DKEEL_INCLUDE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/include"
            "-DKEEL_DEP_INC_DIRS=${KEEL_DEP_INC_JOINED}"
            "-DCOMPILER_PATH=${CMAKE_CXX_COMPILER}"
            "-DCOMPILER_ID=${CMAKE_CXX_COMPILER_ID}"
            "-DSTD_INC_DIRS=${KEEL_STD_INC_JOINED}"
            "-DCMAKE_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckHeaderPurity.cmake"
    )
endif()
