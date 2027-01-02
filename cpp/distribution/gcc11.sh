#!/bin/sh
# manylinux2014 still has GCC 10. Keep the glibc 2.17 sysroot, but use the
# last CentOS 7 SCL toolset with C++20 source_location and floating charconv.
set -eu
base=https://vault.centos.org/7.9.2009/sclo/x86_64/rh/Packages/d
cd /
install_rpm() {
    name="devtoolset-11-$1-11.2.1-9.1.el7.x86_64.rpm"
    curl --retry 4 -fsSL -o "/tmp/$name" "$base/$name"
    echo "$2  /tmp/$name" | sha256sum -c -
    rpm2cpio "/tmp/$name" | cpio -idm --quiet
}
install_rpm gcc 7049c0fdcee4412cf0e2570e2ed90e4879019aa58b9c7d1112e85260ead0ec30
install_rpm gcc-c++ adbf4b0743fa1227da7d93ef8236e20aa7ea5bda67965baadf782095bfee540f
install_rpm libstdc++-devel b42d3c7ff9f4da0f7fedd354051b002fe68dbb56dc59c713c61bdf92773b3d9c
