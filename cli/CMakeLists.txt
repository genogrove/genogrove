cmake_minimum_required(VERSION 3.14)
project(genogrove_cli VERSION 0.0.1)

set(CMAKE_CXX_STANDARD 20)

# add packages
include(FetchContent)
set(CXXOPTS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CXXOPTS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CXXOPTS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
        cxxopts
        GIT_REPOSITORY https://github.com/jarro2783/cxxopts.git
        GIT_TAG v3.2.0
)
FetchContent_MakeAvailable(cxxopts)

# sources
file(GLOB_RECURSE CLI_SOURCES src/*.cpp)

add_executable(genogrove-cli ${CLI_SOURCES})
target_include_directories(genogrove-cli SYSTEM PUBLIC ${cxxopts_SOURCE_DIR}/include) # cxxopts headers; SYSTEM keeps third-party warnings out of -Werror
target_include_directories(genogrove-cli PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../include/") # genogrove header files
target_include_directories(genogrove-cli PUBLIC include) # include genogrove_cli headers

# Link to genogrove library (brings in htslib transitively)
target_link_libraries(genogrove-cli genogrove cxxopts)
target_compile_options(genogrove-cli PRIVATE ${GENOGROVE_WARNING_OPTIONS})

# set the output directory for the executable
set_target_properties(genogrove-cli PROPERTIES
        OUTPUT_NAME genogrove
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
