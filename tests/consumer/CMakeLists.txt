# A separate project that uses corvus the way an application would. Not part of
# the test suite; CI builds it (see .github/workflows/ci.yml).
#
#   cmake -S tests/consumer -B build-consumer                       from source
#   cmake -S tests/consumer -B build-consumer -DUSE_INSTALLED=ON \
#         -DCMAKE_PREFIX_PATH=<install dir>                         installed
cmake_minimum_required(VERSION 3.18)
project(corvus_consumer LANGUAGES CXX)

option(USE_INSTALLED "find_package(corvus) instead of add_subdirectory" OFF)

if(USE_INSTALLED)
  find_package(corvus REQUIRED)
else()
  # The application already fetches libraries under these common names.
  # FetchContent keeps the first declaration of a name, so corvus must not
  # reuse them.
  include(FetchContent)
  FetchContent_Declare(cpp_httplib   SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/decoy)
  FetchContent_Declare(nlohmann_json SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/decoy)

  set(build_type_before "${CMAKE_BUILD_TYPE}")
  add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../.. corvus)
  get_property(build_type_after CACHE CMAKE_BUILD_TYPE PROPERTY VALUE)
  if(NOT "${build_type_after}" STREQUAL "${build_type_before}")
    message(FATAL_ERROR "corvus changed the application's CMAKE_BUILD_TYPE from "
                        "'${build_type_before}' to '${build_type_after}'")
  endif()
endif()

add_executable(app app.cpp)
target_link_libraries(app PRIVATE corvus::corvus)
enable_testing()
add_test(NAME app COMMAND app)

# ROS2 components and engine plugins are shared libraries, so a static corvus
# must be linkable into one.
add_library(plugin MODULE plugin.cpp)
target_link_libraries(plugin PRIVATE corvus::corvus)
