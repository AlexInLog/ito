add_executable(ito_benchmarks
    simple_benchmarks.cpp
    benchmark_baseline.cpp
    coroutine_dispatch.cpp
)

# ito_project_options builds without RTTI.
set_source_files_properties(coroutine_dispatch.cpp PROPERTIES COMPILE_DEFINITIONS ASIO_NO_TYPEID)

target_link_libraries(ito_benchmarks
    PRIVATE
        ito
        ito_project_options
        benchmark::benchmark_main
        asio::asio
)

# target_compile_options(ito_benchmarks PRIVATE -Wno-c2y-extensions)
set_target_properties(ito_benchmarks PROPERTIES
    C_CLANG_TIDY ""
    CXX_CLANG_TIDY ""
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(ito_tcp_loopback_client tcp_loopback_client.cpp)
    target_link_libraries(ito_tcp_loopback_client PRIVATE ito_project_options)
endif()
