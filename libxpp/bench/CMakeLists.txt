# bench/CMakeLists.txt - xpp end-to-end benchmark suite
#
# External load tools (wrk, hey, ab) drive these standalone programs.
# XPP_BUILD_BENCHMARKS builds the Google Benchmark cases in ../xpp/bench/.

add_executable(xpp_http_echo_server http/echo_server.cpp)
target_link_libraries(xpp_http_echo_server PRIVATE xpp)
if(NOT XPP_ENABLE_EXCEPTIONS)
  xpp_disable_exceptions(xpp_http_echo_server)
endif()
target_compile_options(xpp_http_echo_server PRIVATE -Wno-error)
