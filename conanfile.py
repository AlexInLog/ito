from conan import ConanFile
from conan.tools.cmake import cmake_layout


class ItoConan(ConanFile):
    name = "ito"
    version = "0.1.0"
    settings = "os", "compiler", "build_type", "arch"
    generators = "CMakeToolchain", "CMakeConfigDeps"

    options = {
        "with_tests": [True, False],
        "with_benchmarks": [True, False],
        "with_tcp_server": [True, False],
    }
    default_options = {
        "with_tests": False,
        "with_benchmarks": False,
        "with_tcp_server": False,
    }

    def requirements(self):
        if self.options.with_tests:
            self.requires("catch2/3.15.1")
            self.requires("trompeloeil/49")
        if self.options.with_benchmarks or self.options.with_tcp_server:
            self.requires("asio/1.36.0")

    def layout(self):
        cmake_layout(self)
