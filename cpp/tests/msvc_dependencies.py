"""Prove a header-only edit reaches direct and transitive MSVC consumers."""
from pathlib import Path
import subprocess
import sys
import tempfile

SCRIPT = Path(__file__).resolve().parents[1] / "cmake/msvc-dependencies.cmake"


def test(root, cmake):
    project = """cmake_minimum_required(VERSION 3.22)
project(header LANGUAGES CXX)
# Exercise fallback on English and localized runners alike.
set(CMAKE_CL_SHOWINCLUDES_PREFIX "wrong: prefix:  ")
include("@includes@")
add_executable(probe main.cpp peer.cpp)
"""
    (root / "CMakeLists.txt").write_text(project.replace("@includes@",SCRIPT.as_posix()), encoding="utf8")
    (root / "common.hpp").write_text("constexpr int value = 41;\n")
    (root / "nested.hpp").write_text('#include "common.hpp"\n')
    (root / "peer.cpp").write_text('#include "common.hpp"\nint peer() { return value; }\n')
    (root / "main.cpp").write_text(
        '#include "nested.hpp"\n#include <cstdio>\nint peer();\n'
        'int main(){ std::printf("%d %d", value, peer()); }\n')
    build = root / "build"
    subprocess.run([cmake,"-S",root,"-B",build,"-G","Ninja","-DCMAKE_BUILD_TYPE=Release"],check=True)
    for value in (41,42):
        if value == 42:
            (root / "common.hpp").write_text("constexpr int value = 42;\n")
        subprocess.run([cmake,"--build",build],check=True)
        observed = subprocess.check_output([build/"probe.exe"],text=True)
        if observed != f"{value} {value}":
            raise AssertionError(f"stale direct or transitive include after changing to {value}, got {observed}")
    print("PASS Ninja rebuilds localized MSVC dependencies")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="rutis header ") as tmp:
        test(Path(tmp).resolve(), sys.argv[1])
