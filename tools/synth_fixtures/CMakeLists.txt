# Stand-alone helper, not part of the CLI build. Needs OpenCV only:
#   cmake -S tools/synth_fixtures -B /tmp/synth_fixtures && cmake --build /tmp/synth_fixtures
#   /tmp/synth_fixtures/synth_fixtures tests/fixtures/input
cmake_minimum_required(VERSION 3.25)
project(synth_fixtures LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs)
add_executable(synth_fixtures synth_fixtures.cpp)
target_link_libraries(synth_fixtures PRIVATE ${OpenCV_LIBS})
