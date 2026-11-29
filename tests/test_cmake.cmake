# Verify both supported ways to consume the header-only target. Use a separate
# install build so this test also works when the main build uses sanitizers.
function(run)
    execute_process(COMMAND ${ARGV} RESULT_VARIABLE result
        OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Command failed: ${ARGV}\n${output}\n${error}")
    endif()
endfunction()

set(work "${MEMENTO_TEST_BINARY_DIR}/cmake-consumer")
set(prefix "${work}/install")
run("${CMAKE_COMMAND}" -S "${MEMENTO_SOURCE_DIR}" -B "${work}/library"
    -G "${MEMENTO_GENERATOR}"
    "-DCMAKE_C_COMPILER=${MEMENTO_C_COMPILER}"
    "-DCMAKE_CXX_COMPILER=${MEMENTO_CXX_COMPILER}"
    "-DCMAKE_INSTALL_PREFIX=${prefix}"
    -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF -DBUILD_BENCHMARKS=OFF)
run("${CMAKE_COMMAND}" --build "${work}/library" --target install --config Debug)
# Move the installation to catch absolute paths in the exported package.
file(REMOVE_RECURSE "${work}/relocated")
file(RENAME "${prefix}" "${work}/relocated")

file(MAKE_DIRECTORY "${work}/source")
file(WRITE "${work}/source/main.c" [=[
#define MEMENTO_IMPLEMENTATION
#include "memento.h"
int main(void) {
    if (strcmp(memento_version_string(), EXPECTED_VERSION) != 0) return 1;
    if (!memento_init()) return 2;
    void* p = memento_malloc(100);
    if (!p) return 3;
    memset(p, 0, 100);
    memento_free(p);
    memento_shutdown();
    return 0;
}
]=])
file(WRITE "${work}/source/main.cpp" [=[
#define MEMENTO_IMPLEMENTATION
#include "memento.hpp"
int main() {
    memento::context ctx;
    std::vector<int, memento::allocator<int>> values(100, 42);
    return values.back() != 42;
}
]=])
file(WRITE "${work}/source/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.14)
project(consumer LANGUAGES C CXX)
if(MEMENTO_SOURCE_DIR)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${MEMENTO_SOURCE_DIR}" memento)
else()
    find_package(memento ${EXPECTED_VERSION} EXACT CONFIG REQUIRED)
endif()
# Consumers deliberately request older standards; the target must raise them.
set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 11)
add_executable(consumer_c main.c)
add_executable(consumer_cpp main.cpp)
target_link_libraries(consumer_c PRIVATE memento::memento)
target_link_libraries(consumer_cpp PRIVATE memento::memento)
target_compile_definitions(consumer_c PRIVATE EXPECTED_VERSION="${EXPECTED_VERSION}")
enable_testing()
add_test(NAME consumer_c COMMAND consumer_c)
add_test(NAME consumer_cpp COMMAND consumer_cpp)
]=])

foreach(mode installed subdirectory)
    set(args "-DCMAKE_PREFIX_PATH=${work}/relocated")
    if(mode STREQUAL "subdirectory")
        list(APPEND args "-DMEMENTO_SOURCE_DIR=${MEMENTO_SOURCE_DIR}")
    endif()
    run("${CMAKE_COMMAND}" -S "${work}/source" -B "${work}/${mode}"
        -G "${MEMENTO_GENERATOR}"
        "-DCMAKE_C_COMPILER=${MEMENTO_C_COMPILER}"
        "-DCMAKE_CXX_COMPILER=${MEMENTO_CXX_COMPILER}"
        "-DEXPECTED_VERSION=${MEMENTO_VERSION}" ${args})
    run("${CMAKE_COMMAND}" --build "${work}/${mode}" --config Debug)
    run("${CMAKE_COMMAND}" -E chdir "${work}/${mode}"
        "${CMAKE_CTEST_COMMAND}" -C Debug --output-on-failure)
endforeach()
