#!/bin/bash
set -euo pipefail
base="$PWD"
dim="$base/target/dim"
out="$base/target/downstream"
export DIMCODE_HOME="$out/home"
export DIM_TEST_DISABLE_SQLITE_FULLFSYNC=1
export DIM_TEST_NODE="$(command -v node)"
export DIM_TEST_JS_RUNTIME="$dim/runtime/node_modules/@arcships/rutis-runtime"
export DIM_TEST_RUTIS_SDK="$dim/runtime/node_modules/@arcships/rutis/src/index.mjs"
export DIM_TEST_PYTHON="$out/venv/bin/python"
export PYTHONDONTWRITEBYTECODE=1
chmod +x "$out/transport_flow"
mkdir -p "$out/candidate"
tar -xzf target/unix/packages/*-linux-x64.tar.gz -C "$out/candidate"
host="$out/candidate/bin/rutis-host"
python -m venv "$out/venv"
"$DIM_TEST_PYTHON" -m pip install --require-hashes --no-deps -r "$dim/runtime/python-requirements.txt"
cd "$dim"
npm ci --prefix runtime --ignore-scripts --no-fund --no-audit
(
  cd runtime/native-sharing
  go build -mod=readonly -buildvcs=true -o "$out/dim-sharing" .
  go mod verify
  go test -mod=readonly -timeout 6m ./...
)
legacy="$dim/runtime/node_modules/@arcships/rutis-host-linux-x64/bin/rutis-host"
RUTIS_HOST="$legacy" node --test runtime/light-ocr-row.test.mjs
RUTIS_HOST="$host" node --test runtime/plugin-sdk.test.mjs runtime/light-ocr-row.test.mjs runtime/light-ocr-helper.test.mjs
(
  cd crates/dim-app-server
  "$out/transport_flow" --ignored --test-threads=2 foreign_rows::python_plugin_ foreign_rows::node_ | tee "$out/rows.log"
  grep -F '5 passed; 0 failed' "$out/rows.log"
)
python "$base/cpp/tests/dim/drill.py" "$dim" "$out" "$host" "$out/dim.json"
RUTIS_HOST="$legacy" node --test runtime/light-ocr-row.test.mjs
git diff --exit-code
