find_package(asio CONFIG REQUIRED)

# Use CMake's system thread probe without invoking the Conan dependency provider.
include(FindThreads)
if(NOT Threads_FOUND)
    message(FATAL_ERROR "ito_tcp_bench requires thread support")
endif()

add_executable(ito_tcp_bench tcp_bench.cpp asio_server.cpp)
target_link_libraries(ito_tcp_bench PRIVATE asio::asio Threads::Threads ito_project_options ito)
# Asio's default configuration uses RTTI for executor type erasure.
set_source_files_properties(asio_server.cpp PROPERTIES COMPILE_OPTIONS -frtti)

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBURING QUIET IMPORTED_TARGET liburing)
endif()
if(TARGET PkgConfig::LIBURING)
    add_executable(ito_tcp_bench_uring tcp_bench.cpp asio_server.cpp)
    target_compile_definitions(ito_tcp_bench_uring PRIVATE ASIO_HAS_IO_URING ASIO_DISABLE_EPOLL)
    target_link_libraries(ito_tcp_bench_uring PRIVATE asio::asio PkgConfig::LIBURING Threads::Threads ito_project_options ito)
endif()
