function(add_example example)
    add_executable(ito_example_${example} ${example}.cpp)
    target_link_libraries(ito_example_${example} PRIVATE ito ito_project_options)

    # Run as tests when the test suite is built, so the sanitizer jobs run the examples too; each one checks its own
    # outcome and exits non-zero if it's wrong.
endfunction()

foreach(example sleep_sort downloads)
    add_example( ${example})

    if(ITO_BUILD_TESTS)
        add_test(NAME example_${example} COMMAND ito_example_${example})
    endif()
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(asio CONFIG REQUIRED)
    add_example(tcp_server)
    target_compile_definitions(ito_example_tcp_server PRIVATE ASIO_HAS_IO_URING ASIO_DISABLE_EPOLL ASIO_NO_TYPEID)
    target_link_libraries(ito_example_tcp_server PRIVATE asio::asio uring)
endif()
