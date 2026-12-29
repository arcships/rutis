# C++ 插件开发和交付

[English](design-cpp-packages-2026-12-29.en.md)

实验性实现 · [#1524](https://github.com/arcships/rutis/issues/1524)

## 问题与决策

过去作者需要复制示例、手写行、自己传递头文件和部署脚本。开发工具沿用 Python 3.12 标准库，宿主和插件接口继续用 C++，避免把压缩、版本解析和发布代码装进事件循环。先使用本地目录仓库，便于离线发布及复现。仅支持可信源码。安装不执行包脚本。

## 开发者看到什么

- 作者执行 `rutis new shop` 得到 `created shop (app)`。在目录内执行 `rutis plugin counter` 得到 `created cpp:counter`，入口是 `counter/plugin.cpp`。重名报 `rutis: name already in use: counter`，换一个名字。执行 `rutis invoke counter.next` 得到 `1`。
- 组装者执行 `rutis add scale@^1.0.0`。无可用包时报 `rutis: no compatible package: scale (^1.0.0)`。在配置的仓库发布后重试。锁失配时报 `rutis: stale rutis.lock, run install`。安装后代码可用 `#include <pkg/scale/step.hpp>`。
- 嵌入者用 `rutis::HostBuilder` 添加扩展，通过 `Host::inspect()` 查询。扩展使用不同主版本时抛出 `unsupported extension API: tools`，需用当前头文件重新构建。
- 部署者执行 `rutis bundle`，生成 `dist/shop-1.0.0.zip`。解压后直接调用 bin 中的宿主。依赖文件漂移时报 `rutis: installed files changed, run install`，根据锁恢复。

## 规则与兼容性

项目文件 rutis.package.json 描述名字、版本、类型、本地插件和依赖，rutis.json 继续控制实例配置。每个包只解析一个稳定三段版本。直接和间接依赖统一约束，拒绝循环、内容漂移和不兼容 SDK。发布源码白名单，保留现有行配置。已有项目和协议 5 不变。与多语言总体方案的差异仅在 C++ 继续由宿主编译。扩展在构建 Host 时组合，运行期复用 Core。

## 实现和验收

用全新目录完成脚手架、发布、安装、跨语言调用、依赖升级、失败回滚、热编辑和脱离源码的部署。用独立 C++ 测试覆盖扩展组合、拒绝和清理。
