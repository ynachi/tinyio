# Placeholder benchmark server target kept so `make release` and `make bench`
# continue to build while benchmarks are rewritten for the new API.
add_executable(tinyio_http_bench tinyio_http_bench.cpp)
target_link_libraries(tinyio_http_bench PRIVATE tinyio::tinyio tinyio::warnings tinyio::support)
