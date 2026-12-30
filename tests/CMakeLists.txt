add_executable(unit-tests
  unit/main.cpp
  unit/dict_test.cpp
  unit/engine_test.cpp
  unit/expiry_heap_test.cpp
  unit/resp_test.cpp
  unit/ring_deque_test.cpp
  unit/collections_test.cpp
  unit/strings_test.cpp
  unit/transaction_test.cpp
  unit/aof_test.cpp)
target_link_libraries(unit-tests PRIVATE core)
add_test(NAME unit COMMAND unit-tests)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  foreach(suite server persistence replication status_page differential)
    add_test(NAME ${suite}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/test_${suite}.py -v)
    set_tests_properties(${suite} PROPERTIES
      ENVIRONMENT "MINI_REDIS=$<TARGET_FILE:mini-redis>"
      TIMEOUT 300)
  endforeach()
endif()
