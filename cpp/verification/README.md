# C++ 模块的内存安全验证

## 开发者看到什么

**插件作者**使用 `ftlc-native` 时，返回局部变量地址、悬空视图、移动后使用、隐式复制会重复释放的资源和遍历中修改容器这五类 FTLC 诊断会导致 `compile-error`。检测到的错误会拒绝本轮更新，旧模块继续服务。检查依赖 FTLC 的诊断覆盖范围。只加载可信原生代码。

在每个后端，`Module::Value` 只在当前回调中有效。保存状态时用 `ctx.save(value)`，下次用 `ctx.state()` 取得新句柄。跨调用复用旧句柄、负数和未分配的槽位都会报告 `invalid or stale module value`。插件收到的裸指针依然是借用。不要保存字符串地址、回调或宿主指针。

**宿主维护者**使用 Lean 4.19.0、Java 和 TLC 1.7.4，在仓库根目录运行以下命令。CI 锁定了工具的摘要。

```sh
python -B cpp/verification/check.py /path/to/tla2tools.jar
c++ -std=c++20 cpp/verification/handles.cpp -o handles
./handles
```

成功时包含以下三行。

```text
PASS Lean handle arithmetic and generated C++ header
10380 states generated, 2360 distinct states found, 0 states left on queue.
PASS native handle arithmetic
```

生成结果不同会报 `module_handles.hpp differs from Handles.lean`。修改算术后用 `lean --run cpp/verification/Handles.lean > cpp/src/module_handles.hpp` 重新生成 UTF-8 头文件，审阅差异并重跑测试。

## 证明和假设

- [Lean](Handles.lean) 用同一组表达式做自然数运算和生成 C++。证明覆盖 63 位正值范围、编解码往返、页间互斥、外来页被排除和当前页的位置计算。检查脚本比对生成文件。渲染器、C++ 编译器和原子操作是受信部分。
- [宿主](../src/module.cpp) 通过原子递增为每次调用分配独立的页，每页 256 个值。每个已加载的宿主映像使用独立的号码空间，耗尽时拒绝分配。页号未持久化。句柄不能跨进程、跨宿主映像传递，也不能用于鉴权。
- [TLA+](ModuleReload.tla) 在 4 个映像和 3 个并发调用者的范围内检查候选版本隔离、拒绝更新、发布和旧映像保活。它描述事务约束。实际代码用共享所有权保活，另有真机上的模块回归和 Linux 宿主 ASan、UBSan 测试。动态生成的机器码没有经过宿主的 sanitizer 插桩。
- 目前没有对任意 C++ 指针、跨函数或字段级借用、FTLC 类型检查、增量编译和任意对象图迁移的完整证明。热更新迁移的是显式保存的状态。
