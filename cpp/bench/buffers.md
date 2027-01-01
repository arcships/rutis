# Agent 编辑 FTLC 常驻源码

[English](buffers.en.md) · Windows x64 · FTLC 0.4.27

## 开发者看到什么

**Agent 和宿主开发者** 在仓库根目录用 `python -B cpp/project/build.py` 构建[开发宿主](project.md)。仅限可信工作树和可信的本地控制进程。可将[编辑器](../project/editor.py)直接接到已经运行的 `dev --project --stdio` 宿主，先读完启动响应。一个客户端独占这对 UTF-8 文本流，并依次完成每个请求。

以下示例在干净的示例工作树运行。它会真实写入 `cpp/src/loader.cpp`，验证服务返回值，然后恢复原文。编辑接口传入原文和替换文本。JSON 仅用于调用已有的服务接口。

~~~python
import json
import subprocess
from cpp.project.editor import Editor, EditError

p = subprocess.Popen(
    ["target/ftlc/project/rutis-project.exe", "dev", "cpp/examples/development", "--project", "--stdio"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8")
try:
    assert p.stdout.readline().startswith("rutis> ")
    path = "cpp/src/loader.cpp"
    with Editor(p.stdin, p.stdout) as source:
        original = source.open(path)
        old, new = '? "host" : id', '? "builtin" : id'
        version = source.versions[path]
        print(source.edit(path, (old, new), version=version))
        try:
            source.edit(path, (new, old), version=version)
        except EditError as error:
            print(error)
        p.stdin.write('{"op":"status"}\n')
        p.stdin.flush()
        reply = json.loads(p.stdout.readline().removeprefix("rutis> "))
        print(reply["value"]["services"]["rutis/loader"])
        source.edit(path, (new, old))
        assert source.open(path) == original
finally:
    p.stdin.close()
    p.wait(timeout=10)
~~~

以下是实测标准输出，含故意提交过期版本的错误，耗时随环境变化。

~~~text
project applied buffered=1 revision=2 sync_us=93 durable=0 written=187 ir=1 functions=477 bound=463 calls=11369 generated=1 switched=1 callers=3 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=0 read_us=0 open_us=0 us=5272 mode=body parsed=1 lowered=1 regions=1 reclaimed=0 ast_bytes=731248 shared_bytes=31836320 reason=none rutis::Host::status
@error stale-version
builtin
~~~

**其他编辑器用户** 可以读取已打开的文件。Windows 在会话期间拒绝对该文件的第二个写入或重命名。用 `source.close(path)` 或退出 `with` 块后可照常保存。其他文件继续由目录监控处理。

**插件作者与部署人员** 无需更改插件或服务协议。普通宿主没有此编辑入口。`rutis-project run --project` 输出 `rutis-host: unknown option --project`。

## 保存语义与限制

- `open` 对清单内的 `cpp/src/*.cpp` 取得单写入者句柄，核对磁盘与内存内容。只支持普通单链接文件、UTF-8 和统一的 LF 或 CRLF，保留 BOM 和换行风格。源码不超过 4 MiB。编辑片段使用 LF。再次打开同一文档会读取当前版本。
- `edit` 接受最多 64 对唯一匹配的片段，按顺序作用在同一个候选版本上。命令使用制表符分隔的文本，换行、制表符和反斜杠由客户端转义。所有片段都命中后才调用常驻编译器。提交基于较早一次读取的改动时请传入保存下来的 `version`。失效后重新读取再决定如何修改。
- [编译器](../project/session.inc)复用符号表的存储空间，重新装入对应编译单元的作用域。每轮清除旧查找结果。宿主通过独立的阻塞式管道读取线程唤醒主循环。该线程最多预读一个 8 KiB 数据块，不执行项目代码。
- [保存逻辑](../project/buffers.inc)在编译与链接检查完成后、入口切换之前，锁定文件字节范围并同步写入。长度相同时只写首尾差异之间的区域，长度变化时从差异处写到末尾，必要时截断。打开的文档跳过自身目录通知引起的重复读取。`written` 是实际写入字节数，`sync_us` 是文件更新耗时，已经包含在 `us` 中。
- 默认 `durable=False` 使用 Windows 文件缓存。每次成功响应前都已写入文件。`source.flush(path)` 和 `close` 调用 `FlushFileBuffers` 刷出脏数据。`Editor(..., durable=True)` 会在每次发布前强制刷盘。原位更新不提供断电或崩溃原子性。
- 编辑冲突、编译失败或文件锁冲突不会发布候选代码。写入失败会尝试恢复原文。若恢复或解锁失败，`disk-recovery-required` 表示磁盘状态需要核对，该文档停止接收修改。对签名、头文件、多函数和新类型的限制沿用[已有约束](project.md)。

还可能收到下列客户端错误。

~~~text
@error unknown-source
@error missing-context
@error ambiguous-context
@error cannot-open
@error disk-mismatch
~~~

## 测量方法与复现

在 Windows 11 x64 的项目盘上，用[同一脚本](ftlc_project.py)在实际源码的独立临时副本中重复[四文件六函数混合修改](project.md)。每组一个常驻进程，10,000 轮，包含首次修改，无预热、无额外等待、不舍弃慢样本。每轮验证真实宿主返回值，随后用独立的只读句柄对照整份文件，关闭会话后重新打开四个文件复核。全部通过。每轮只解析、编译和发布一个函数，没有全量回退。

计时从客户端准备并发送修改命令到新行为通过断言，包含同步写文件、编译、链接、切换与请求往返。宿主启动、建立和关闭文件会话、Agent 推理和外层工具调度不计入单轮耗时。默认模式启动约 514 ms，打开四个文件并核对约 18.48 ms，最后刷盘、关闭并重读约 31.23 ms。独立全文核对计入下表的回读行。磁盘内容回读可以命中系统缓存。时间单位为毫秒，分位数采用向上取整的顺序统计量。

| 方式 | <10 ms | 中位数 | P95 | P99 | 最慢 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 上版文件监控 | 610/10000 | 13.03 | 17.25 | 19.18 | 39.22 |
| 中间版整文件写入 | 9986/10000 | 2.11 | 4.63 | 5.33 | 14.22 |
| 中间版整文件写入并刷盘 | 9996/10000 | 4.70 | 7.11 | 8.00 | 17.35 |
| 最终版按区间写入 | 10000/10000 | 2.02 | 4.48 | 5.05 | 7.11 |
| 按区间写入并回读 | 9991/10000 | 2.08 | 4.53 | 5.13 | 13.56 |
| 按区间写入并刷盘 | 9998/10000 | 4.59 | 7.05 | 7.30 | 17.61 |
| 按区间写入、刷盘并回读 | 9998/10000 | 4.65 | 7.09 | 7.34 | 17.66 |

- 上版基线来自先前的 10,000 次文件保存。两组整文件写入是本轮开发中的中间版本。最终版默认模式写入中位数为 12 字节，写盘用时中位数 0.026 ms。编译线程扣除写入后用时中位数 1.762 ms，在线验证 0.084 ms。阶段中位数独立计算。每轮宿主平均 CPU 时间为 2.16 ms，上版为 5.83 ms。新版本也改变了前端缓存和输入等待策略，差异包含这些优化。
- 默认模式最慢的是第 4,555 轮 `Host::status`。加上独立回读后有 9 轮达到或超过 10 ms。逐轮强制刷盘的两个慢样本是第 1 轮和第 9,319 轮，分别为 17.61 ms 和 10.25 ms，其中写入与刷盘分别耗时 11.54 ms 和 2.19 ms。这里没有实时调度保证。
- 默认模式从第 1,000 轮到第 10,000 轮，工作集在 175.891–175.902 MiB，私有提交在 235.273–235.277 MiB。强制刷盘组的工作集在 175.887–175.930 MiB。两组各回收 9,994 份旧 AST 和机器码，最终保留六份。JIT 和固定字面量页从第 6 轮起保持 112 KiB。持续增加不同函数或逃逸字符串时仍可能占用更多内存。
- 脚本输出中的 `total_ms` 包含服务验证。`disk_checked_ms` 另含全文核对。`file_ms` 对内存编辑表示宿主写入时间，`worker_without_write_ms` 表示扣除写入后的编译线程时间。`slow_10ms` 列出完整的慢样本编号。

~~~powershell
python -B cpp/tests/project.py --python
$bench = @("cpp/bench/ftlc_project.py", "--project-only", "--work-dir", "target/ftlc/project", "--phases", "--buffered", "--require-reclaim", "--no-warmup", "--runs", "10000", "--workload", "mixed")
python -B @bench --out target/ftlc/project/ranges.json
python -B @bench --durable --out target/ftlc/project/ranges-durable.json
~~~
