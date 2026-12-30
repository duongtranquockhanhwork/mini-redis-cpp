cmake_minimum_required(VERSION 3.20)
project(mini-redis VERSION 1.1.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "mini-redis uses epoll and signalfd, so it needs Linux. On Windows use WSL or Docker (see README).")
endif()

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")
option(WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion)
if(WARNINGS_AS_ERRORS)
  add_compile_options(-Werror)
endif()
if(SANITIZE)
  add_compile_options(-fsanitize=${SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${SANITIZE})
endif()

find_package(Threads REQUIRED)

file(READ web/index.html PAGE)
file(READ web/status.css STYLE)
file(READ web/status.js SCRIPT)
configure_file(web/web_files.hpp.in generated/net/web_files.hpp @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS web/index.html web/status.css web/status.js)

add_library(core STATIC
  src/commands/commands.cpp
  src/commands/connection.cpp
  src/commands/docs.cpp
  src/commands/hashes.cpp
  src/commands/keys.cpp
  src/commands/lists.cpp
  src/commands/pubsub.cpp
  src/commands/replication.cpp
  src/commands/server.cpp
  src/commands/sets.cpp
  src/commands/strings.cpp
  src/commands/transactions.cpp
  src/commands/zsets.cpp
  src/core/config.cpp
  src/core/engine.cpp
  src/core/keyspace.cpp
  src/core/memory_usage.cpp
  src/core/pubsub.cpp
  src/core/waiting_room.cpp
  src/ds/skip_list.cpp
  src/net/resp.cpp
  src/net/server.cpp
  src/net/status_page.cpp
  src/persistence/aof.cpp
  src/persistence/background_snapshot.cpp
  src/persistence/background_sync.cpp
  src/persistence/snapshot.cpp
  src/replication/change_stream.cpp
  src/replication/primary_link.cpp
  src/replication/replication.cpp
  src/util/memory.cpp
  src/util/siphash.cpp
  src/util/strings.cpp)
target_include_directories(core PUBLIC src PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(core PRIVATE MINI_REDIS_VERSION="${PROJECT_VERSION}")
target_link_libraries(core PUBLIC Threads::Threads)

add_executable(mini-redis src/main.cpp)
target_link_libraries(mini-redis PRIVATE core)

add_executable(dict-latency EXCLUDE_FROM_ALL bench/dict_latency.cpp)
target_link_libraries(dict-latency PRIVATE core)

enable_testing()
add_subdirectory(tests)
