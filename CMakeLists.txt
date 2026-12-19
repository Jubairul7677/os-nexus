cmake_minimum_required(VERSION 3.20)
project(os_nexus VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "OS Nexus uses Linux system calls. On Windows, build it inside WSL2.")
endif()

find_package(Threads REQUIRED)

# cmake -DNEXUS_SANITIZE=address,undefined   or   -DNEXUS_SANITIZE=thread
set(NEXUS_SANITIZE "" CACHE STRING "Sanitizers to build with")

add_library(nexus_warnings INTERFACE)
target_compile_options(nexus_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-missing-field-initializers)
# The demo programs crash on purpose, so they are always built without sanitizers.
add_executable(nexus-demo demo/workload.cpp)
target_link_libraries(nexus-demo PRIVATE nexus_warnings)
if(NEXUS_SANITIZE)
  add_compile_options(-fsanitize=${NEXUS_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${NEXUS_SANITIZE})
endif()

# Everything except the main() functions, so that the tests can link to it.
add_library(nexus_core STATIC
  src/util/json.cpp src/util/sys.cpp src/util/text.cpp
  src/core/event_loop.cpp src/core/log_writer.cpp
  src/proc/cgroup.cpp src/proc/config.cpp src/proc/depgraph.cpp src/proc/procfs.cpp
  src/proc/sandbox.cpp src/proc/spawn.cpp
  src/algo/deadlock.cpp src/algo/memory.cpp src/algo/schedule_sim.cpp src/algo/scheduler.cpp
  src/sync/sync_lab.cpp
  src/daemon/api.cpp src/daemon/http_server.cpp src/daemon/journal.cpp src/daemon/optimizer.cpp
  src/daemon/real_run.cpp src/daemon/sampler.cpp src/daemon/service.cpp src/daemon/socket_server.cpp
  src/daemon/supervisor.cpp)
target_include_directories(nexus_core PUBLIC src)
target_link_libraries(nexus_core PUBLIC Threads::Threads PRIVATE nexus_warnings)

add_executable(nexusd src/daemon/main.cpp)
target_compile_definitions(nexusd PRIVATE NEXUS_WEB_DIR="${CMAKE_SOURCE_DIR}/web")
target_link_libraries(nexusd PRIVATE nexus_core nexus_warnings)

add_executable(nexus src/cli/main.cpp src/cli/client.cpp)
target_link_libraries(nexus PRIVATE nexus_core nexus_warnings)

install(TARGETS nexusd nexus nexus-demo RUNTIME DESTINATION bin)
install(DIRECTORY web/ DESTINATION share/nexus/web)

enable_testing()
add_executable(nexus_tests tests/main.cpp tests/test_algorithms.cpp tests/test_parts.cpp)
target_include_directories(nexus_tests PRIVATE tests)
target_link_libraries(nexus_tests PRIVATE nexus_core nexus_warnings)
add_test(NAME unit COMMAND nexus_tests)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/integration.py ${CMAKE_BINARY_DIR})
endif()
