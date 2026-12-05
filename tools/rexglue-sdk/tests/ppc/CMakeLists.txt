# PowerPC Instruction Test Suite
# Compiles PPC assembly tests and generates Catch2 test cases

include(ppc_test_pipeline)

# Output directories
set(PPC_OBJ_DIR ${CMAKE_BINARY_DIR}/tests/ppc/obj)
set(PPC_BIN_DIR ${CMAKE_BINARY_DIR}/tests/ppc/bin)
set(PPC_GEN_DIR ${CMAKE_BINARY_DIR}/tests/ppc/generated)

file(MAKE_DIRECTORY ${PPC_OBJ_DIR})
file(MAKE_DIRECTORY ${PPC_BIN_DIR})
file(MAKE_DIRECTORY ${PPC_GEN_DIR})

# Collect and build all assembly test files
file(GLOB ASM_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/asm/*.s)
list(LENGTH ASM_FILES NUM_TESTS)

if(NUM_TESTS EQUAL 0)
    message(WARNING "No test files found in ${CMAKE_CURRENT_SOURCE_DIR}/asm/")
    return()
endif()

message(STATUS "Found ${NUM_TESTS} PPC instruction test files")

foreach(ASM_FILE ${ASM_FILES})
    ppc_add_test_binary(${ASM_FILE} ${PPC_OBJ_DIR} ${PPC_BIN_DIR})
endforeach()

get_property(TEST_BINS GLOBAL PROPERTY PPC_TEST_BINS)
get_property(TEST_MAPS GLOBAL PROPERTY PPC_TEST_MAPS)

# Generate Catch2 test code from recompiled binaries
add_custom_command(
    OUTPUT ${PPC_GEN_DIR}/ppc_test_functions.cpp
           ${PPC_GEN_DIR}/ppc_test_cases.cpp
           ${PPC_GEN_DIR}/ppc_test_decls.h
    COMMAND $<TARGET_FILE:rexglue> recompile-tests
            --output=${PPC_GEN_DIR}
            --bin-dir=${PPC_BIN_DIR}
            --asm-dir=${CMAKE_CURRENT_SOURCE_DIR}/asm
    DEPENDS ${TEST_BINS} ${TEST_MAPS} ${ASM_FILES} rexglue
    COMMENT "Generating Catch2 test code with rexglue"
    VERBATIM
)

set_source_files_properties(
    ${PPC_GEN_DIR}/ppc_test_functions.cpp
    ${PPC_GEN_DIR}/ppc_test_cases.cpp
    ${PPC_GEN_DIR}/ppc_test_decls.h
    PROPERTIES GENERATED TRUE
)

include(Catch)

function(_ppc_configure_test_target target_name test_prefix labels)
    add_executable(${target_name}
        ${PPC_GEN_DIR}/ppc_test_functions.cpp
        ${PPC_GEN_DIR}/ppc_test_cases.cpp
    )

    target_include_directories(${target_name} PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PPC_GEN_DIR}
    )

    target_link_libraries(${target_name} PRIVATE
        simde
        rexruntime
        rexcore
        fmt::fmt
        Catch2::Catch2WithMain
    )

    # Delay-load FidelityFX DLLs so ppc_tests can run without them.
    if(WIN32)
        if(TARGET amd_fidelityfx_vk)
            target_link_options(${target_name} PRIVATE
                "LINKER:/DELAYLOAD:$<TARGET_FILE_NAME:amd_fidelityfx_vk>")
        endif()
        if(TARGET amd_fidelityfx_dx12)
            target_link_options(${target_name} PRIVATE
                "LINKER:/DELAYLOAD:$<TARGET_FILE_NAME:amd_fidelityfx_dx12>")
        endif()
        if(TARGET amd_fidelityfx_vk OR TARGET amd_fidelityfx_dx12)
            target_link_libraries(${target_name} PRIVATE delayimp)
        endif()
    endif()

    set_target_properties(${target_name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexruntime>
    )
    if(UNIX AND NOT APPLE)
        set_target_properties(${target_name} PROPERTIES
            INSTALL_RPATH "$ORIGIN"
            BUILD_WITH_INSTALL_RPATH ON
        )
    endif()

    rexglue_apply_recomp_compile_flags(${target_name})

    target_compile_options(${target_name} PRIVATE
        -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING
        -UREXGLUE_ENABLE_PERF_COUNTERS -UREXGLUE_PROFILE_GUEST_FUNCTIONS
    )
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        target_compile_options(${target_name} PRIVATE -mssse3)
    endif()

    catch_discover_tests(${target_name}
        TEST_PREFIX "${test_prefix}"
        PROPERTIES
            LABELS "${labels}"
            TIMEOUT 60
    )
endfunction()

# Primary PPC instruction suite (game-equivalent optimization flags)
_ppc_configure_test_target(ppc_tests "ppc." "ppc;instructions")
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(_ppc_x86_march "x86-64-v3")
    if(DEFINED SIMPSONS_X86_MARCH AND NOT SIMPSONS_X86_MARCH STREQUAL "")
        set(_ppc_x86_march "${SIMPSONS_X86_MARCH}")
    endif()
    target_compile_options(ppc_tests PRIVATE
        $<$<CONFIG:RelWithDebInfo,Release>:-O3>
        -march=${_ppc_x86_march}
    )
endif()

# Unoptimized (-O0) variant: any divergence from -O3 flags UB in emitted code
_ppc_configure_test_target(ppc_tests_O0 "ppc_O0." "ppc;instructions;O0")
target_compile_options(ppc_tests_O0 PRIVATE -O0)

# UndefinedBehaviorSanitizer variant (catches shift/alignment/overflow UB)
_ppc_configure_test_target(ppc_tests_ubsan "ppc_ubsan." "ppc;instructions;ubsan")
if(WIN32)
    # Standalone Windows Clang toolchains often omit clang_rt.ubsan_standalone.lib;
    # trap mode enforces the exact same checks with zero external sanitizer runtime.
    target_compile_options(ppc_tests_ubsan PRIVATE
        -fsanitize=undefined,alignment,shift
        -fsanitize-trap=undefined,alignment,shift
        -fno-omit-frame-pointer
    )
else()
    target_compile_options(ppc_tests_ubsan PRIVATE
        -fsanitize=undefined,alignment,shift
        -fno-sanitize-recover=all
        -fno-omit-frame-pointer
    )
    target_link_options(ppc_tests_ubsan PRIVATE
        -fsanitize=undefined,alignment,shift
    )
endif()

message(STATUS "Configured PPC test suite with ${NUM_TESTS} test files")
