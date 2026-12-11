from conan import ConanFile
from conan.tools.cmake import cmake_layout, CMakeToolchain, CMakeDeps

class ConanApplication(ConanFile):
    package_type = "application"
    settings = "os", "compiler", "build_type", "arch"
    generators = "CMakeToolchain", "CMakeDeps"

    options = {
        "with_tests": [True, False],
    }

    default_options = {
        "with_tests": True,
        "boost/*:header_only": True,
    }

    def layout(self):
        cmake_layout(self)

    def configure(self):
        if self.settings.os == "Android" or (self.settings.os == "Linux" and self.settings.arch == "armv8"):
            # ConanCenter does not publish Android or Linux armv8 binaries, so avoid
            # compiling zlib (unused in TLS 1.3) and the xxhsum CLI binary from source.
            self.options["openssl"].no_zlib = True
            self.options["xxhash"].utility = False

    def generate(self):
        pass

    def requirements(self):
        data = self.conan_data.get("requirements", {})

        for req in data.get("common", []):
            self.requires(req)

        if self.settings.os not in ("Android", "iOS"):
            for req in data.get("desktop", []):
                self.requires(req)
            if self.options.with_tests:
                for req in data.get("desktop_tests", []):
                    self.requires(req)

        if self.settings.os == "Windows":
            for req in data.get("windows", []):
                self.requires(req)

        if self.settings.os == "Android":
            for req in data.get("android", []):
                self.requires(req)

        if self.settings.os == "Linux":
            for req in data.get("linux", []):
                self.requires(req)
