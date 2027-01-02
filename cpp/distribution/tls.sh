#!/bin/sh
# Build only the libraries. Avoid site-specific OpenSSL provider, module and config paths.
set -eu
prefix=$1
version=3.5.10
digest=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
case "$prefix" in /*) ;; *) echo "absolute install prefix required" >&2; exit 2;; esac
mkdir -p "$prefix"
cd "$prefix"
url="https://github.com/openssl/openssl/releases/download/openssl-$version/openssl-$version.tar.gz"
curl -fL --retry 4 -o openssl.tar.gz "$url"
if command -v sha256sum >/dev/null; then
    echo "$digest  openssl.tar.gz" | sha256sum -c -
else
    echo "$digest  openssl.tar.gz" | shasum -a 256 -c -
fi
tar -xzf openssl.tar.gz
cd "openssl-$version"
./Configure --prefix="$prefix" --libdir=lib --openssldir=/etc/ssl \
    no-shared no-tests no-module no-engine no-dso no-zlib no-autoload-config -fPIC
make -j 3 build_libs > "$prefix/build.log" || { tail -60 "$prefix/build.log"; exit 1; }
mkdir -p "$prefix/lib"
cp libcrypto.a libssl.a "$prefix/lib/"
cp -R include "$prefix/"
cp LICENSE.txt "$prefix/"
