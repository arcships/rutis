# Automatic byte buffer borrowing in Rutis

[中文](embedded-native.md) · [Build and installation](../embedded.en.md) · [Design](../../docs/design-embedded-packages.en.md)

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

## What developers see

**Plugin authors** can inject sink into the Python caller. The check below returns `[8, 99]`. Use ordinary language objects without registration, a shared allocation API or a release call. Moving a C++ byte vector preserves its address. The assertion succeeds silently.

~~~python
import rutis

def check():
    data = bytearray(4096)
    data[0] = 7
    result = rutis.call("sink", "edit", data)
    result[0] = 99
    return [data[0], data[1]]
~~~

~~~js
exports.edit = data => {
    data[0] += 1
    return data.subarray(1)
}
~~~

~~~cpp
std::vector<uint8_t> bytes(4096);
auto* original = bytes.data();
rutis::Value data = std::move(bytes);
assert(data.buffer_data() == original);
~~~

**Host authors** can use the following rules to predict aliasing. The optional `rutis.buffer` remains useful when a long-lived allocation should be independent of an interpreter.

| Input | Handling |
|---|---|
| Moved C++ std::vector<uint8_t> or std::vector<std::byte> | Adopt the allocation. Lvalues make an independent snapshot |
| Python bytearray or a writable contiguous byte memoryview of one | Pin the underlying bytearray via the [CPython buffer protocol](https://docs.python.org/3/c-api/buffer.html), preserving offsets |
| Fixed writable Node Buffer, Uint8Array, Uint8ClampedArray or ArrayBuffer | Retain the [V8 backing store](https://v8.github.io/api/head/classv8_1_1ArrayBufferBase.html) and original allocator, preserving slice offsets |
| Python bytes, readonly or strided byte views, other Python exporters, resizable or immutable JS ArrayBuffer | Snapshot. Strided inputs flatten in C order |
| Detached ArrayBuffer or unsupported element width | Reject with `detached byte buffer` or `expected byte view` |

This experiment passed other scalars, strings and containers by value. See [Live writes and multi-heap GC](embedded-stable.en.md) for the current default. Only share between trusted components. Synchronize mutations, especially if a call timed out. Python permits in-place writes while pinned. Resizing raises `BufferError: Existing exports of data: object cannot be re-sized`. The peer may collect wrappers later than call completion. Use an independent copy if immediate resize or a private snapshot is required.

**Operators** get a new generation for new requests after reload. A reachable byte view may retain its old interpreter or allocator and execution thread. Last release queues cleanup on the original thread. Retirement requests collection from consumers of the views. Business code need not trigger GC. Long-lived views prolong old generations. Arbitrary global references in third-party extensions may keep allocations alive. Deploy matching rutis-backing.dll and libnode.dll with a custom Windows host. Omitting RUTIS_NODE_HEADERS in CMake falls back to copying native Node inputs.

## Native input performance

Windows x64, GCC 16.2 Release, MSVC 14.44 for the V8 adapter, CPython 3.14.10 and Node 26.15.0. Five launches per configuration. Compare ordinary inputs on the [previous version](embedded-typed.en.md), ordinary inputs on this version, and explicit allocation on this version. Prepare inputs before timing. Python sends a bytearray to npm @node-rs/crc32 1.10.6. Node sends a Buffer.alloc allocation to PyPI crc32c 2.9.post0. Every checksum covers the full input and is verified. Compare within each direction because the algorithms differ. There are 50, 50 and 25 samples at 64 KiB, 1 MiB and 8 MiB. Times in ms, medians except the last column.

| Direction | Size | Previous native input | Automatic | Explicit | Automatic P95 |
|---|---:|---:|---:|---:|---:|
| Python → Node | 64 KiB | 0.137 | 0.088 | 0.079 | 0.295 |
| Python → Node | 1 MiB | 0.424 | 0.093 | 0.109 | 0.280 |
| Python → Node | 8 MiB | 2.577 | 0.575 | 0.491 | 0.854 |
| Node → Python | 64 KiB | 0.058 | 0.056 | 0.060 | 0.145 |
| Node → Python | 1 MiB | 0.425 | 0.111 | 0.107 | 0.202 |
| Node → Python | 8 MiB | 2.726 | 0.541 | 0.592 | 0.824 |

Median peak working set through the 8 MiB group fell from 122.23 to 63.85 MiB and from 75.58 to 67.82 MiB. Explicit allocation used 63.87 and 67.70 MiB. Measurements include the interpreters and reclamation.

## Scalar calls and batches

Four services with separate interpreters. Python calls semver 7.7.2 major from npm. Node calls humanize 4.12.1 intcomma from PyPI. Per direction and version, 25,000 individual calls and 250 batches with all 500 outputs checked. Cells show median / nearest-rank P95 in µs, timed within the caller including routing and computation, excluding external stdio.

| Direction | Items | Previous | Current |
|---|---:|---:|---:|
| Python → Node | 1 | 29.8 / 65.4 | 28.2 / 62.7 |
| Node → Python | 1 | 40.3 / 82.3 | 40.1 / 72.7 |
| Python → Node | 500 | 507.3 / 796.1 | 485.9 / 714.7 |
| Node → Python | 500 | 1,601.1 / 2,347.6 | 1,642.8 / 2,531.5 |

Small calls were broadly similar. Node → Python batch median time increased by about 2.6%. Results for large binary payloads do not generalize to ordinary objects.

## Collection and reload

A separate host reuses one native 8 MiB allocation 10,000 times in each direction. Samples cover 100 calls. Process CPU includes other threads and GC. Short intervals can yield zero CPU readings.

| Direction | Median / P95, ms | Working set MiB | Private MiB | CPU seconds |
|---|---:|---:|---:|---:|
| Python → Node | 0.541 / 1.145 | 63.88 → 65.98 | 76.07 → 77.13 | 11.08 |
| Node → Python | 0.531 / 0.712 | 67.75 → 69.05 | 48.30 → 49.55 | 5.47 |

The [ownership regression](../tests/embedded_ownership.py) reloads each producer 50 times. The recipient keeps a 64 KiB slice. Each round checks mutations and the full checksum. Explicit reload through verification including stdio took a median 60.34 ms and P95 75.75 ms for Python, median 76.65 ms and P95 93.66 ms for Node. Both started at 15 threads, peaked at 16 and finished at 15. Working sets ended at 66.73 and 69.90 MiB from 57.29 and 65.96 MiB. These observations cover finite runs.

Additional cases cover early Python view release, resize after GC, Node transfers, syntax-error rollback and both ends reloading with a round-tripped view held by the caller. The [C++ regression](../tests/embedded_values.cpp) checks pointer identity, pooled slices, snapshots of readonly and resizable inputs, reads after host shutdown and final release.

## Reproduction

Follow the [build guide](../embedded.en.md). Set `$old` to the previous typed host, with libnode.dll beside it. Omit `--before-typed $old` to test this version alone.

~~~powershell
./cpp/embedded/verify.ps1
$w = "target/embedded-runtime"
$exe = "$w/build/cpp/embedded/rutis-embedded-host.exe"
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/compare.json" --before-typed $old
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/stress.json" --stress --runs 1
python -B cpp/tests/embedded_ownership.py $exe "$w/packages" --output "$w/ownership.json" --rounds 50
~~~
