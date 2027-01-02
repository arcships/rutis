# C++ 源码插件与统一宿主

[English](design-cpp-runtime-2026-12-29.en.md)

> 本文保留当时的基线。使用这些结果前请核对[当前范围与验收方法](design-cpp-transition-2026-12-31.md)。

实验性实现 · [#1522](https://github.com/arcships/rutis/issues/1522)

## 问题

嵌入应用需要重新链接才能新增原生插件。原先的 `check` 输出 `rutis-host: unknown runtime: cpp`。

## 开发者看到什么

**插件作者**按[示例](../cpp/examples/modules/counter/plugin.cpp)写 `void plugin(rutis::Module& ctx)`，用声明、启动、调用、事件和停止阶段操作按实例保存的状态。配置示例见[项目](../cpp/examples/modules/rutis.json)。

**组装者**在仓库根运行 `rutis-host invoke welcome.read "[]" cpp/examples/modules/rutis.json`，输出 `1`。删掉 counter 目录后，加载时输出 `rutis-host: missing C++ module: counter`，恢复目录即可。若迁移报告 `migration rejected`，开发模式输出 `rutis-host: reload rejected: counter: migration rejected; nothing changed`，修正迁移再保存。

**嵌入方**调用 `Host::load`，持续驱动 `poll`。通过 `call_async` 获取完成句柄，未完成时读取会抛出 `call pending`。部署方只运行可信源码，原生插件可以访问宿主内存。

## 决策与规则

`cpp:name` 在项目根或指定的 project 下解析 name/plugin.cpp 或 name.cpp。显式服务形状和配置 schema 免去对编译器反射的依赖。FTLC Windows x64 宿主在内存中编译受限的 C++ 模块。CMake 版本使用平台工具链。按模块版本持有代码，按实例代次持有状态，失败丢弃候选，等待中的操作不能被静默重演。迁移使用值快照，原生指针无法跨版本持有。文件和网络副作用无法回滚。依赖门控和释放次序仍归 Core。

## 兼容性与总体方案差异

C++ 宿主只应编译可信项目。进程内模块复用原生调用队列，同代串行，不声明远端重入能力，不创建独立协议端点。现有进程与节点使用协议 5，旧宿主不能加载 cpp 前缀。通过节点共享已部署服务。与 C++ 宿主一起分发 SDK。

## 实施和验收

P0 在运行时注册表解析模块，沿用 Core，分开执行器、连接、事件和配置状态。P1 通过两个 C++ 模块和一个 Python 模块验收文件替换、状态迁移、失败回滚、服务可用性、诊断和安装。

详见[使用指南](../cpp/modules.md)和[验收脚本](../cpp/tests/modules.py)。常规 FTLC 和 CMake 两套宿主均在 Windows x64 通过 16 组回归。FTLC 协程版使用单工作线程、零备用线程通过同一源码插件用例。触发头文件更新时审计实例保持运行，错误的编译、迁移、Python 导入和配置保留旧代。迁移将整数 7 变成带 count 及 label 的记录。另验证了一个跨过审计模块更新的未完成 Python 调用、两个独立实例，以及回环节点上挂载并撤销 cpp 服务。

嵌入应用用 RuntimePlan.instantiate 返回 NativeModule。进程计划继续返回命令，节点使用接收方已配置的运行时。SessionStore 管理会话及引用，EventBus 管理订阅，NodeDirectory 管理连接，ProjectState 持有当前和候选计划。Host 负责协调提交。异步调用在发出请求后归还控制权，网络答复及 future 由事件循环继续处理。只有可信代码可以使用此路径。Windows 以外的平台尚未在本机验证。
