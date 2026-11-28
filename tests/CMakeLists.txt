# Converter test suite. Included by the top-level CMakeLists (enable_testing()
# + add_subdirectory(tests)); also usable from a standalone test build.
add_executable(FileToByteTests test_convert.cpp ../source/FTB.cpp
  ../source/FileOps.cpp)

target_include_directories(FileToByteTests PRIVATE ../source)
target_compile_features(FileToByteTests PRIVATE cxx_std_23)

# The concurrency test uses std::thread, which needs the platform thread
# library on some platforms (e.g. -pthread on Linux); CMake handles the
# per-platform details (no-op on Windows).
find_package(Threads REQUIRED)
target_link_libraries(FileToByteTests PRIVATE Threads::Threads)

# Same warning level as the app target.
if(MSVC)
  target_compile_options(FileToByteTests PRIVATE /W4)
else()
  target_compile_options(FileToByteTests PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_test(NAME convert COMMAND FileToByteTests)
# A regression in the FIFO check would block Convert() forever; fail the test
# instead of hanging CI until the job timeout.
set_tests_properties(convert PROPERTIES TIMEOUT 120)
