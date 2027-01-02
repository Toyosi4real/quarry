cmake_minimum_required(VERSION 3.16)
project(quarry VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Checks for memory errors, undefined behaviour or data races while running:
# -DQUARRY_SANITIZE=address,undefined or -DQUARRY_SANITIZE=thread.
set(QUARRY_SANITIZE "" CACHE STRING "Sanitizers to build with, as given to -fsanitize")
if(QUARRY_SANITIZE)
  add_compile_options(-fsanitize=${QUARRY_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${QUARRY_SANITIZE})
endif()

find_package(Threads REQUIRED)

# HTTPS needs OpenSSL 3, the one thing that is not in this folder. AUTO uses it
# where it is installed, ON stops when it is not, OFF builds without.
set(QUARRY_TLS AUTO CACHE STRING "Serve HTTPS, by OpenSSL 3: AUTO, ON or OFF")
set_property(CACHE QUARRY_TLS PROPERTY STRINGS AUTO ON OFF)
set(QUARRY_HAS_TLS OFF)
if(QUARRY_TLS)
  if(APPLE AND NOT OPENSSL_ROOT_DIR AND NOT DEFINED ENV{OPENSSL_ROOT_DIR})
    # Homebrew keeps it out of the folders that are searched.
    find_program(QUARRY_BREW brew)
    if(QUARRY_BREW)
      execute_process(COMMAND ${QUARRY_BREW} --prefix openssl@3 OUTPUT_VARIABLE OPENSSL_ROOT_DIR OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
  endif()
  find_package(OpenSSL 3.0)
  if(OPENSSL_FOUND)
    set(QUARRY_HAS_TLS ON)
  elseif(NOT QUARRY_TLS STREQUAL "AUTO")
    message(FATAL_ERROR "QUARRY_TLS is ${QUARRY_TLS}, but OpenSSL 3 was not found. Install it (libssl-dev, or brew install openssl@3), say where it is with -DOPENSSL_ROOT_DIR=<folder>, or build without it with -DQUARRY_TLS=OFF.")
  endif()
endif()
message(STATUS "HTTPS: ${QUARRY_HAS_TLS}")

# The console (ui/) is compiled into the binary so there is one file to ship.
set(UI_FILES ${CMAKE_SOURCE_DIR}/ui/index.html ${CMAKE_SOURCE_DIR}/ui/app.js ${CMAKE_SOURCE_DIR}/ui/style.css)
set(UI_CPP ${CMAKE_BINARY_DIR}/ui_assets.cpp)
add_custom_command(
  OUTPUT ${UI_CPP}
  COMMAND ${CMAKE_COMMAND} -DOUT=${UI_CPP} -DUI=${CMAKE_SOURCE_DIR}/ui -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
  DEPENDS ${UI_FILES} ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
  COMMENT "Embedding the console")

add_library(quarry_core STATIC ${UI_CPP})
target_include_directories(quarry_core PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_include_directories(quarry_core SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/third_party)
target_compile_definitions(quarry_core PUBLIC QUARRY_VERSION="${PROJECT_VERSION}")
# curl -d sends JSON labelled as a form unless told otherwise; the library caps
# form bodies at 8 KB by default, which would reject any real batch.
target_compile_definitions(quarry_core PUBLIC CPPHTTPLIB_FORM_URL_ENCODED_PAYLOAD_MAX_LENGTH=67108864)
target_link_libraries(quarry_core PUBLIC Threads::Threads)
if(QUARRY_HAS_TLS)
  target_compile_definitions(quarry_core PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT)
  target_link_libraries(quarry_core PUBLIC OpenSSL::SSL OpenSSL::Crypto)
  if(APPLE)   # the authorities a client trusts are in the keychain
    target_link_libraries(quarry_core PUBLIC "-framework CoreFoundation" "-framework Security")
  endif()
endif()
if(NOT MSVC)
  target_compile_options(quarry_core PUBLIC -Wall -Wextra)
endif()

add_executable(quarry src/main.cpp)
target_link_libraries(quarry PRIVATE quarry_core)

enable_testing()
add_executable(quarry_tests tests/tests.cpp)
target_link_libraries(quarry_tests PRIVATE quarry_core)
# One test stops and starts the server itself.
add_dependencies(quarry_tests quarry)
target_compile_definitions(quarry_tests PRIVATE QUARRY_BINARY="$<TARGET_FILE:quarry>")
add_test(NAME quarry_tests COMMAND quarry_tests)
add_test(NAME command_line COMMAND ${CMAKE_COMMAND} -DQUARRY=$<TARGET_FILE:quarry> -DDIR=${CMAKE_BINARY_DIR} -DTLS=${QUARRY_HAS_TLS} -P ${CMAKE_SOURCE_DIR}/tests/cli.cmake)
