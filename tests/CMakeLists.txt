cmake_minimum_required(VERSION 3.14)

# Optional coverage build: cmake -DMEMENTO_COVERAGE=ON
if(MEMENTO_COVERAGE AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(--coverage -O0 -g)
    add_link_options(--coverage)
endif()

# C tests
add_executable(test_core test_core.c)
target_include_directories(test_core PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_core PRIVATE Threads::Threads)
add_test(NAME core COMMAND test_core)

add_executable(test_thread test_thread.c)
target_include_directories(test_thread PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_thread PRIVATE Threads::Threads)
add_test(NAME thread COMMAND test_thread)
if(MSVC)
    # Release optimization plus symbols for the crash reporter.
    target_compile_options(test_thread PRIVATE /Zi)
    target_link_options(test_thread PRIVATE /DEBUG)
    target_link_libraries(test_thread PRIVATE dbghelp)
endif()

add_executable(test_sized test_sized.c)
target_include_directories(test_sized PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_sized PRIVATE Threads::Threads)
add_test(NAME sized COMMAND test_sized)

# Deterministic page-map insertion races, sized foreign frees, metadata OOM,
# shutdown/re-init. POSIX threads; normal and sanitizer builds run it.
if(UNIX AND NOT EMSCRIPTEN)
    add_executable(test_pagemap test_pagemap.c)
    target_include_directories(test_pagemap PRIVATE ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(test_pagemap PRIVATE Threads::Threads)
    add_test(NAME pagemap COMMAND test_pagemap)
    set_tests_properties(pagemap PROPERTIES TIMEOUT 90)

    add_executable(test_span_handoff test_span_handoff.c)
    target_include_directories(test_span_handoff PRIVATE ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(test_span_handoff PRIVATE Threads::Threads)
    add_test(NAME span_handoff COMMAND test_span_handoff)
    set_tests_properties(span_handoff PROPERTIES TIMEOUT 90)
endif()

# Force fallback span allocation, then retire one span with live siblings.
add_executable(test_nova test_nova.c)
target_include_directories(test_nova PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_nova PRIVATE Threads::Threads)
add_test(NAME nova COMMAND test_nova)
set_tests_properties(nova PROPERTIES TIMEOUT 90)

# The MEMENTO_SIZED=1 build mode: thread-heap API carries headers
add_executable(test_sized_mode test_sized_mode.c)
target_include_directories(test_sized_mode PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(test_sized_mode PRIVATE MEMENTO_SIZED=1)
target_link_libraries(test_sized_mode PRIVATE Threads::Threads)
add_test(NAME sized_mode COMMAND test_sized_mode)

# Instrumented proxies
add_executable(test_proxy test_proxy.c)
target_include_directories(test_proxy PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(test_proxy PRIVATE MEMENTO_PROXY_DEBUG=1)
target_link_libraries(test_proxy PRIVATE Threads::Threads)
add_test(NAME proxy COMMAND test_proxy)

# Release proxies: same API, instrumentation compiled out
add_executable(test_proxy_release test_proxy.c)
target_include_directories(test_proxy_release PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(test_proxy_release PRIVATE MEMENTO_PROXY_DEBUG=0)
target_link_libraries(test_proxy_release PRIVATE Threads::Threads)
add_test(NAME proxy_release COMMAND test_proxy_release)

# fork / thread-exit / park-adopt lifecycle
add_executable(test_lifecycle test_lifecycle.c)
target_include_directories(test_lifecycle PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_lifecycle PRIVATE Threads::Threads)
add_test(NAME lifecycle COMMAND test_lifecycle)

# Debug mode: canaries + double-free tripwires (+ ASan poison when built with it)
add_executable(test_debug test_debug.c)
target_include_directories(test_debug PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(test_debug PRIVATE MEMENTO_DEBUG=1)
target_link_libraries(test_debug PRIVATE Threads::Threads)
add_test(NAME debug COMMAND test_debug)

add_executable(test_bitmap test_bitmap.c)
target_include_directories(test_bitmap PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_bitmap PRIVATE Threads::Threads)
add_test(NAME bitmap COMMAND test_bitmap)

add_executable(test_span test_span.c)
target_include_directories(test_span PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_span PRIVATE Threads::Threads)
add_test(NAME span COMMAND test_span)

add_executable(test_pagemap_span test_pagemap_span.c)
target_include_directories(test_pagemap_span PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_pagemap_span PRIVATE Threads::Threads)
add_test(NAME pagemap_span COMMAND test_pagemap_span)

# Stats-free build: MEMENTO_STATS=0 must compile and behave
add_executable(test_nostats test_core.c)
target_include_directories(test_nostats PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(test_nostats PRIVATE MEMENTO_STATS=0)
target_link_libraries(test_nostats PRIVATE Threads::Threads)
add_test(NAME nostats COMMAND test_nostats)

# Wasm/Emscripten smoke (compiles natively too: init, malloc, guarded arena)
add_executable(test_wasm_smoke test_wasm_smoke.c)
target_include_directories(test_wasm_smoke PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_wasm_smoke PRIVATE Threads::Threads)
add_test(NAME wasm_smoke COMMAND test_wasm_smoke)

# C++ tests
add_executable(test_cpp test_cpp.cpp)
target_include_directories(test_cpp PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(test_cpp PRIVATE Threads::Threads)
set_property(TARGET test_cpp PROPERTY CXX_STANDARD 17)
add_test(NAME cpp COMMAND test_cpp)

# MSVC: silence CRT secure warnings
if(MSVC)
    foreach(t test_core test_thread test_sized test_sized_mode test_nostats test_proxy
               test_proxy_release test_lifecycle test_debug test_bitmap test_span test_pagemap_span test_wasm_smoke test_cpp)
        target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endforeach()
endif()

set_tests_properties(core thread sized sized_mode proxy proxy_release
                     lifecycle debug bitmap span pagemap_span nostats wasm_smoke cpp PROPERTIES
    TIMEOUT 120
    ENVIRONMENT "MEMENTO_TEST=1"
)
set_property(TEST lifecycle APPEND PROPERTY ENVIRONMENT "TSAN_OPTIONS=handle_segv=0")

add_test(NAME cmake_consumer COMMAND ${CMAKE_COMMAND}
    "-DMEMENTO_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DMEMENTO_TEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
    "-DMEMENTO_VERSION=${PROJECT_VERSION}"
    "-DMEMENTO_GENERATOR=${CMAKE_GENERATOR}"
    "-DMEMENTO_C_COMPILER=${CMAKE_C_COMPILER}"
    "-DMEMENTO_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/test_cmake.cmake")
set_tests_properties(cmake_consumer PROPERTIES TIMEOUT 120)

# ---------------------------------------------------------------------------
# malloc interposition shim: build the LD_PRELOAD library and run a plain
# libc-malloc consumer under it (Linux/glibc). Darwin's allocator
# interposition and malloc introspection APIs are different; the native
# API tests remain enabled on macOS.
# ---------------------------------------------------------------------------
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(memento_preload SHARED ${PROJECT_SOURCE_DIR}/shim/memento_malloc.c)
    target_include_directories(memento_preload PRIVATE ${PROJECT_SOURCE_DIR}/include)
    target_link_libraries(memento_preload PRIVATE Threads::Threads)

    add_executable(shimcheck shimcheck.c)

    # Interposing malloc also intercepts TSan's own allocator. Exercise the
    # shim uninstrumented while the rest of this build retains TSan.
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        foreach(t memento_preload shimcheck)
            target_compile_options(${t} PRIVATE -fno-sanitize=thread)
            target_link_options(${t} PRIVATE -fno-sanitize=thread)
        endforeach()
    endif()

    set(MEMENTO_PRELOAD_VAR "LD_PRELOAD=$<TARGET_FILE:memento_preload>")

    add_test(NAME shim COMMAND ${CMAKE_COMMAND} -E env
        ${MEMENTO_PRELOAD_VAR} $<TARGET_FILE:shimcheck>)
    set_tests_properties(shim PROPERTIES TIMEOUT 60
        ENVIRONMENT "ASAN_OPTIONS=allocator_may_return_null=1")

    # Same, with the atexit heap dump enabled (exercises the report path)
    add_test(NAME shim_dump COMMAND ${CMAKE_COMMAND} -E env
        ${MEMENTO_PRELOAD_VAR} "MEMENTO_DUMP_ATEXIT=1" $<TARGET_FILE:shimcheck>)
    set_tests_properties(shim_dump PROPERTIES TIMEOUT 60
        ENVIRONMENT "ASAN_OPTIONS=allocator_may_return_null=1")
endif()
