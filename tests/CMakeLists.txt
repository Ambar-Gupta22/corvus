include(FetchContent)

# doctest is header-only. We fetch it but deliberately skip its own CMake:
# SOURCE_SUBDIR points at a non-existent dir so MakeAvailable downloads the
# sources without add_subdirectory'ing them. (doctest's bundled CMake declares
# cmake_minimum_required < 3.5, which CMake 4+ refuses to process.)
FetchContent_Declare(
  doctest
  URL           https://github.com/doctest/doctest/archive/refs/tags/v2.4.11.tar.gz
  URL_HASH      SHA256=632ed2c05a7f53fa961381497bf8069093f0d6628c5f26286161fbd32a560186
  SOURCE_SUBDIR do-not-configure
)
FetchContent_MakeAvailable(doctest)

add_library(doctest_header INTERFACE)
target_include_directories(doctest_header INTERFACE ${doctest_SOURCE_DIR})

add_executable(corvus_tests
  test_main.cpp
  test_schema.cpp
  test_args.cpp
  test_typed_tool.cpp
  test_registry.cpp
  test_agent.cpp
  test_loop_guards.cpp
  test_memory.cpp
  test_message_content.cpp
  test_client_contract.cpp
  test_exchange_commits.cpp
  test_transport_contract.cpp
  test_transport_localhost.cpp
  test_version.cpp
)
target_link_libraries(corvus_tests PRIVATE corvus::corvus doctest_header)
if(WIN32)
  target_link_libraries(corvus_tests PRIVATE ws2_32)  # local_server.h
endif()
target_compile_definitions(corvus_tests PRIVATE CORVUS_PROJECT_VERSION="${PROJECT_VERSION}")

add_test(NAME corvus_tests COMMAND corvus_tests)
