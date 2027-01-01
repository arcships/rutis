# 直接编辑 C++ 源码并热重载

[English](design-cpp-resident-2026-12-28.en.md)

> 本文记录历史实验。复跑原命令请先[恢复快照](../cpp/archive/README.md)。现行维护范围见[切换说明](design-cpp-transition-2026-12-31.md)。

实验性实现 · [#1523](https://github.com/arcships/rutis/issues/1523)

## 现状与决定

把 C++ 再放进消息里会造成重复转义、源码与运行版本分离，重启还会丢失修改。开发者和 agent 直接使用编辑器、补丁或 Git 操作项目里的文件。宿主读取源码并报告结果，永不改写文件。无需了解目标编号、调用格式或版本前置条件。

## 开发者会看到什么（What developers see）

### 宿主所有者与组装者

仅在可信 Windows x64 项目中显式启用。使用预编译包或按[构建说明](../cpp/bench/resident.md)准备好开发宿主后，在根目录运行。以下是完整启动输出。

```powershell
.\target\ftlc\resident\rutis-host-ftlc.exe dev cpp/resident/example --resident
```

```text
reloaded transform.cpp #1 eval(3)=6 eval(-2)=-4
reloaded unavailable.cpp #2 absent.get verified
resident: running
```

### 插件作者和 agent

将 [transform.cpp](../cpp/archive/original/resident/example/transform.cpp) 中的 2 改为 3 并保存。初始状态为 0，eval 读取，step 才会把结果写回。无需任何通信客户端。

```cpp
constexpr int transform(int x, int state) {
    return 3 * x + state;
}

static_assert(transform(0, 7) == 7);
```

```text
reloaded transform.cpp #3 eval(3)=9 eval(-2)=-6
```

接着把第 5 行的 `== 7` 改成 `== 9`，将看到以下诊断。磁盘保留错误代码，运行中仍为第 3 版。修复后保存即可。

```text
transform.cpp:5:15: error: static assertion failed
  5 │ static_assert(transform(0, 7) == 9);
    │               ^^^^^^^^^^^^^^^^^^^^ false: 7 == 9

1 error
rejected transform.cpp (running #3) compile-error
```

也可编辑 [unavailable.cpp](../cpp/archive/original/resident/example/unavailable.cpp) 中的 `const char* unavailable()` 来改变实际缺失服务诊断的后缀。版本号仅供观察，两处修改共用一个计数。拒绝信息只写入标准错误，行状态不变。以下举例中运行版本为 3。

| 诊断原文 | 处理 |
| --- | --- |
| `rejected transform.cpp (running #3) file unavailable` | 文件删除或暂时不可读，恢复可读文件。 |
| `rejected transform.cpp (running #3) expected 1..65536 bytes` | 文件为空或过大，保存完整的小文件。 |
| `rejected transform.cpp (running #3) unexpected NUL` | 去掉空字节并保存为 UTF-8。 |
| `rejected transform.cpp (running #3) incomplete read` | 读取不完整，检查文件权限并重新保存。 |
| `rejected transform.cpp (running #3) compile-error` | 根据 FTLC 的行列提示修复签名、语法或断言。 |
| `rejected unavailable.cpp (running #3) expected literal suffix` | 只返回模块内的字符串字面量。 |
| `rejected unavailable.cpp (running #3) service absent already exists` | 核对错误的探针需要服务 absent 未注册，请用示例配置。 |
| `rejected transform.cpp (running #3) jit-not-permitted` | 本机不允许动态代码，使用普通构建。 |
| `rutis-host: unknown option --resident` | 使用 FTLC 开发宿主的 dev 模式。 |

### 部署者

继续使用普通宿主。生产发布、配置、协议 5 和各语言 SDK 无变化。实验版的 edit 和 snapshot 请求、JSONL 示例和编辑客户端已经移除。原来使用它们的工具直接保存文件即可。可选 `--stdio` 仍支持宿主原有的调用和管理命令，启用时重载日志走标准错误。

## 规则与实现

- 开发宿主只监听所选配置文件旁的两个固定文件。启动时允许它们缺席，默认函数返回 x，默认错误消息不变。重启重新读取已保存的源码，运行时状态归零。删除或损坏文件不会卸载已运行的版本。
- [文件监听](../cpp/archive/original/resident/watch.cpp)使用 Windows 目录通知，等待短暂的写入间隔，按内容去重，并每秒兜底重查。文件独立换版，不提供跨文件事务。编译过程中又发生修改时，在提交前再次读取并丢弃过时的候选版。
- [内嵌 FTLC](../cpp/resident/compiler.cpp) 编译整个变化文件，要求自包含、签名固定。宿主线程串行等待。服务探针核对真实 Host::call 分派，诊断探针验证 absent.get，业务正确性可用普通 C++ 静态断言检查。验证失败后恢复原入口，原生调用会保留正在执行的机器码，替换后等最后一个调用返回才释放旧映射。任意 ABI、对象布局迁移、沙箱及崩溃恢复均无保证。
- [黑盒测试](../cpp/archive/original/tests/resident.py)核对独立启动、错误原文、保存与原子替换、状态保持、错误恢复、重启和 Python 消费者。[基准](../cpp/archive/original/bench/ftlc_iteration.py)覆盖文件写入到收到校验结果。
