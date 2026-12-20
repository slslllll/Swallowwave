cmake_minimum_required(VERSION 3.22.1)
project(audioshare_oboe LANGUAGES C CXX)

include(FetchContent)
FetchContent_Declare(oboe
    URL https://codeload.github.com/google/oboe/tar.gz/refs/tags/1.11.2
    URL_HASH SHA256=fcd94c23221770dd720c458c0f49794c4adbb94568ccdf5aaa05a3bcb1e46bf6)
FetchContent_MakeAvailable(oboe)

add_library(audioshare_oboe SHARED oboe_output.cpp)
target_compile_features(audioshare_oboe PRIVATE cxx_std_17)
target_compile_options(audioshare_oboe PRIVATE -fvisibility=hidden -Wall -Wextra)
target_link_libraries(audioshare_oboe PRIVATE oboe)
