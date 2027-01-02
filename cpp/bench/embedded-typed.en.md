# In-process values for C++, CPython and Node.js

Historical measurements of the first typed bridge. For current lifetime and copy behavior, see [native buffers](embedded-native.en.md).

> Historical experiment. To replay these steps, [restore the snapshot](../archive/README.en.md). See the [current scope](../../docs/design-cpp-transition-2026-12-31.en.md) for the maintained features.

[中文](embedded-typed.md) · [Setup](../embedded.en.md) · [Design](../../docs/design-embedded-packages.en.md)

Arguments, return values, batch results and async results now pass directly between the CPython C API, Node-API and `rutis::Value`. Core still handles injection, queues, cycle checks, timeouts and reload. Project configuration, external stdio and process protocols keep their existing encodings.

## What developers see

**Plugin authors** can keep existing calls. Supported values include null, booleans, signed and unsigned 64-bit integers, finite floats, UTF-8 text, arrays, records with string keys and byte views. Integers outside the JS safe range arrive as BigInt. Safe integral JS numbers return as integers. Strings and containers still materialize in each language. Cyclic values, nesting deeper than 64 and unsupported objects fail.

**Host authors** can use the [test plugins](../tests/typed). Inject js into the Python caller. Both assertions succeed silently.

~~~cpp
auto data = rutis::Value::buffer(4096);
data.buffer_data()[12] = 42;
auto part = data.slice(12, 512);
auto result = host.call("py", "echo", rutis::Value::array({part}));
assert(result.buffer_data() == data.buffer_data() + 12);
~~~

~~~python
import rutis
data = rutis.buffer(4096)
data[12] = 42
view = rutis.call("js", "remember", data[12:])
assert data[12] == 17
~~~

~~~js
exports.remember = data => {
    data[0] = 17
    return data.subarray(1, -1)
}
~~~

- Zero-copy applies to C++ byte storage. Python receives a writable memoryview and Node receives an external Buffer. Contiguous byte slices retain offsets. Passing or returning a view only creates a wrapper retaining the allocation. It can outlive its originating plugin.
- Foreign bytes, bytearray, plain Buffer and Uint8Array inputs copy once into C++ storage. Read-only Python views also copy. Non-contiguous views are rejected. Third-party code may perform its own copies.
- Views are mutable. Use trusted code and synchronize concurrent access, including calls still running after timeout. Sending a view over stdio or a process protocol fails with `shared buffer requires an in-process call`.

**Maintainers** can run the [native tests](../tests/embedded_values.cpp) covering pointer identity, offsets, mutations, batches, async returns, reload on both sides, reads after shutdown, malformed values and large integers. Disabling the caller's JSON codecs during the relay still produces

~~~text
PASS frompy -> js pointer identity, slices, batch, reload
PASS fromjs -> py pointer identity, slices, batch, reload
~~~

## Ordinary calls and batches

Windows x64, GCC 16.2 Release, CPython 3.14.10, Node 26.15.0. Five alternating launches per version with interpreter sharing off. Python invokes major from npm semver 7.7.2. Node invokes intcomma from PyPI humanize 4.12.1. Every result is checked. The caller times conversion, routing, computation and return inside the plugin, excluding startup, input preparation and outer stdio. Each direction and version has 25,000 single calls and 250 batches of 500. Cells show median / nearest-rank P95 in µs per call or whole batch.

| Direction | Items | Old JSON | Typed | Median reduction |
|---|---:|---:|---:|---:|
| Python → Node | 1 | 40.80 / 83.9 | 28.60 / 64.7 | 29.9% |
| Python → Node | 500 | 687.75 / 1017.0 | 496.30 / 754.3 | 27.8% |
| Node → Python | 1 | 44.80 / 90.8 | 40.70 / 75.8 | 9.2% |
| Node → Python | 500 | 1805.00 / 2574.6 | 1612.80 / 2130.1 | 10.6% |

Peak working set with four services was around 84–85 MiB. Cumulative host CPU time for 25,000 single calls fell from 1172 to 906 ms and from 1344 to 1109 ms respectively. Each batch sampling interval contained only ten batches. Windows CPU counters had a step of about 15.6 ms. Short intervals yielded totals of 172 → 313 ms and 406 → 453 ms. Tail latency varied between runs.

Extending each interval to 100 batches for 2,500 batches per direction gave cumulative CPU times of 1688 → 1250 ms for Python → Node and 4703 → 4219 ms for Node → Python. These intervals comfortably exceed the counter step. Prefer the longer run for estimates of CPU cost.

## Large transfers

Each configuration uses two services. Python sends data to npm @node-rs/crc32 1.10.6. Node sends to PyPI crc32c 2.9.post0. Compare within each direction because the two algorithms differ. Every full checksum is checked. The previous bridge used Base64 text and JSON, including encoding and decoding in the measurement. The new one compares a single copy of ordinary bytes with shared storage. The sender allocates and fills input before the timer starts. The timer ends after the checksum returns. Five fresh launches per direction and mode, with 50, 50 and 25 samples in ascending size order.

| Direction | Size | Old Base64 + JSON, ms | Ordinary bytes, ms | Shared median, ms | Shared P95, ms |
|---|---:|---:|---:|---:|---:|
| Python → Node | 64 KiB | 1.042 | 0.129 | 0.082 | 0.335 |
| Python → Node | 1 MiB | 13.314 | 0.413 | 0.084 | 0.306 |
| Python → Node | 8 MiB | 106.266 | 2.596 | 0.489 | 0.683 |
| Node → Python | 64 KiB | 1.110 | 0.058 | 0.054 | 0.141 |
| Node → Python | 1 MiB | 11.406 | 0.440 | 0.111 | 0.229 |
| Node → Python | 8 MiB | 92.507 | 2.803 | 0.602 | 0.775 |

Peak working set through the 8 MiB test, medians across five launches in MiB, including the interpreters, dependencies and allocator retention.

| Direction | Old | Ordinary bytes | Shared |
|---|---:|---:|---:|
| Python → Node | 219.73 | 122.16 | 63.74 |
| Node → Python | 264.77 | 75.52 | 67.49 |

A separate run reused an 8 MiB allocation 10,000 times per direction, sampling every 100 calls. Working sets moved from 63.48 to 65.93 MiB and from 67.60 to 69.73 MiB. Both plateaued over the final 3,000 calls. This does not establish stability under every long-running workload. Total process CPU times were 10.61 s and 4.95 s including checksums, GC and other runtime threads.

Synchronous calls need a libuv turn to release external buffers. Previously 512 fresh allocations of 512 KiB pinned about 256 MiB. The adapter now runs a nonblocking turn after closing scopes and removing access to the caller context. [Regression tests](../tests/embedded_packages.py) cover allocation and reuse. The Windows wheels for xxhash 3.6.0 and isal 1.9.1 rejected subinterpreter imports in a separate check. Use the process adapters for these packages.

## Reproduction

Follow the [build guide](../embedded.en.md). Point `$old` at the previous batch-enabled executable with its adjacent libnode.dll. Omit `--before $old` to run the new host alone.

~~~powershell
./cpp/embedded/verify.ps1
$w = 'target/embedded-runtime'
$exe = "$w/build/cpp/embedded/rutis-embedded-host.exe"
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/typed.json" --before $old
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/batch-cpu.json" --before $old --batch-cpu
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/reuse.json" --runs 1 --stress
~~~
