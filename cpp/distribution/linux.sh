#!/bin/bash
# Run from a clean checkout. The build and consumption images use the runner's CPU.
set -euo pipefail
profile=${1:?gnu or musl}
case "$profile-$(uname -m)" in
    gnu-x86_64) image=quay.io/pypa/manylinux2014_x86_64 ;;
    gnu-aarch64) image=quay.io/pypa/manylinux_2_28_aarch64 ;;
    musl-x86_64|musl-aarch64) image=alpine:3.22 ;;
    *) exit 2 ;;
esac
if [ "$profile" = gnu ]; then
    node=22-bookworm-slim
    python=3.13-slim-bookworm
else
    node=22-alpine3.22
    python=3.13-alpine3.22
fi
out="$PWD/target/$profile"
mkdir -p "$out/evidence/wheels"
python -B cpp/ftlc/build.py "$out/ftlc"
git rev-parse HEAD > "$out/revision"
python -m pip wheel --no-deps --wheel-dir "$out/evidence/wheels" ./python/rutis
docker run --rm -v "$PWD:/src:ro" -v "$out:/out" -w /src "$image" sh -ec '
    if [ -f /etc/alpine-release ]; then
        apk add --no-cache build-base linux-headers cmake perl curl
    else
        yum install -y perl-core cpio
        if [ "$(uname -m)" = x86_64 ]; then
            sh cpp/distribution/gcc11.sh
            export PATH=/opt/rh/devtoolset-11/root/usr/bin:$PATH CC=gcc CXX=g++
        fi
        export PATH=/opt/python/cp313-cp313/bin:$PATH
        python -m pip install --no-deps cmake==3.31.6
    fi
    sh cpp/distribution/tls.sh /tmp/tls
    cmake -S . -B /tmp/build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
        -DRUTIS_FTLC_DIR=/out/ftlc -DRUTIS_FFI=ON -DRUTIS_BUNDLED_OPENSSL=/tmp/tls
    cmake --build /tmp/build --parallel 3
    cmake --install /tmp/build --prefix /out/sdk
    cmake --install /tmp/build --component Runtime --prefix /out/runtime
'
# Only the two locked npm manifests enter the build context, never the checkout.
docker build --build-arg NODE="$node" --build-arg PYTHON="$python" \
    -f cpp/distribution/consumer.Dockerfile -t "rutis-consumer-$profile" "$out/sdk/share/rutis/bindings/node/rutis-runtime"
docker run --rm --network none -v "$PWD:/src:ro" -v "$out:/out" -w /src \
    "rutis-consumer-$profile" sh -ec '
    export PYTHONDONTWRITEBYTECODE=1
    cp -R /locked/node_modules /out/sdk/share/rutis/bindings/node/rutis-runtime/
    python cpp/tests/runtime_channels.py /out/runtime /out/evidence/packages --linux-abi "$1" \
        --wheels /out/evidence/wheels --report /out/evidence/channels.json
    python cpp/tests/host.py /out/sdk/bin/rutis-host py
    python cpp/ffi/tests/matrix.py /out/sdk python --report /out/evidence/client.json
    python cpp/distribution_audit.py /out/sdk "$1" /out/evidence "$(cat /out/revision)"
' sh "$profile"
