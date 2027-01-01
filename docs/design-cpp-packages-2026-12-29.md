# C++ 插件开发和交付

[English](design-cpp-packages-2026-12-29.en.md)

> 本文保留当时的基线。使用这些结果前请核对[当前范围与验收方法](design-cpp-transition-2026-12-31.md)。

实验性实现 · [#1524](https://github.com/arcships/rutis/issues/1524)

## 问题与决策

过去作者需要复制示例、手写行、自己传递头文件和部署脚本。开发工具沿用 Python 3.12 标准库，宿主和插件接口继续用 C++，避免把压缩、版本解析和发布代码装进事件循环。先使用本地目录仓库，便于离线发布及复现。仅支持可信源码。安装不执行包脚本。

## 开发者看到什么

- 作者执行 `rutis new shop` 得到 `created shop (app)`。在目录内执行 `rutis plugin counter` 得到 `created cpp:counter`，入口是 `counter/plugin.cpp`。重名报 `rutis: name already in use: counter`，换一个名字。执行 `rutis invoke counter.next` 得到 `1`。
- 组装者执行 `rutis add scale@^1.0.0`。无可用包时报 `rutis: no compatible package: scale (^1.0.0)`。在配置的仓库发布后重试。锁失配时报 `rutis: stale rutis.lock, run install`。安装后代码可用 `#include <pkg/scale/step.hpp>`。
- 嵌入者用 `rutis::HostBuilder` 添加扩展，通过 `Host::inspect()` 查询。扩展使用不同主版本时抛出 `unsupported extension API: tools`，需用当前头文件重新构建。
- 部署者执行 `rutis bundle`，生成 `dist/shop-1.0.0.zip`。解压后直接调用 bin 中的宿主。依赖文件漂移时报 `rutis: installed files changed, run install`，根据锁恢复。

- 在已安装 `textkit@1.0.0` 的应用中，部署者执行 `rutis update`。测试中的 Rust 进程插件拒绝启动时，命令退出码为 1，输出如下。

```text
rutis: upgrade rejected (textkit@1.0.0 -> textkit@1.1.0): cold startup failed: rutis-host: textkit: RustPluginError: unexpected optional service. Previous version retained. Run rutis verify
```

  原有实例继续服务。运行 `rutis verify` 得到 `verified rutis.lock`。没有包仓库也能重新启动原版本。另一个写入者持锁时，命令报 `rutis: project edit in progress, retry after it finishes`。

## 应用依赖升级的提交点

[安装器](../cpp/tools/rutis_dev/upgrade.py)用操作系统文件锁串行化修改。每个使用本地项目的 [CLI 宿主](../cpp/src/upgrade.hpp) 持有独立租约，进程退出后系统自动释放。更新已锁定依赖时，先在可丢弃副本执行可信插件的冷启动。安装器要求所有参与宿主暂停切换，在 `.rutis-upgrade/old` 保存原包树及变更的配置和清单，然后放入候选。各宿主在 Core 仍能撤销换代的回调内投票。在途写入结束前重试，任一拒绝或超时均撤销。没有宿主时只需验证冷启动。

安装器最后将 `.rutis-upgrade/new/rutis.lock` 原子替换到项目根。新锁尚在暂存区就恢复旧版，已经移出则完成新版。即使安装器被强制结束，参与宿主和后续命令也能按相同顺序恢复。所有存活的宿主都确认决定后才能清理备份。文件仍被占用时保留日志，解除占用后执行 `rutis verify`。适用范围和外部副作用限制见[使用说明](../cpp/packages.md#升级失败与恢复)。

## 规则与兼容性

项目文件 rutis.package.json 描述名字、版本、类型、本地插件和依赖，rutis.json 继续控制实例配置。每个包只解析一个稳定三段版本。直接和间接依赖统一约束，拒绝循环、内容漂移和不兼容 SDK。发布源码白名单，保留现有行配置。已有项目和协议 5 不变。与多语言总体方案的差异仅在 C++ 继续由宿主编译。扩展在构建 Host 时组合，运行期复用 Core。

## 实现和验收

用全新目录完成脚手架、发布、安装、跨语言调用、依赖升级、失败回滚、热编辑和脱离源码的部署。用独立 C++ 测试覆盖扩展组合、拒绝和清理。
