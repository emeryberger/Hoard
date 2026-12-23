# White-box tests: instantiate Hoard's heap layers directly and check the
# invariants the formal models in formal/ rely on.
#   cmake -B build -S tests/whitebox -DHEAP_LAYERS_DIR=<Heap-Layers checkout>
cmake_minimum_required(VERSION 3.16)
project(hoard_whitebox CXX)
set(CMAKE_CXX_STANDARD 23)
find_package(Threads REQUIRED)
set(HOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(HEAP_LAYERS_DIR ${HOARD_ROOT}/build/_deps/heap-layers-src CACHE PATH "Heap-Layers checkout")
include_directories(${HOARD_ROOT} ${HOARD_ROOT}/src/include ${HOARD_ROOT}/src/include/hoard
                    ${HOARD_ROOT}/src/include/superblocks ${HOARD_ROOT}/src/include/util
                    ${HEAP_LAYERS_DIR})
foreach(t statsdrift threshold delayedcap remoteprompt)
  add_executable(${t} ${t}.cpp)
  target_link_libraries(${t} Threads::Threads)
endforeach()
