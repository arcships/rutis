# 已停用的 C++ 实验

[English](README.en.md) · [取舍依据](../bench/architecture-audit.md) · [当前构建](../README.md)

这里保留的是拆分前的实现和失败用例。当前宿主、FTLC SDK、默认 CI 和插件协议都不依赖这些实验。

| 历史方案 | 现在的做法 |
| --- | --- |
| [定制 V8 与 CPython 回收器](original/embedded/native) | 可信嵌入可选标准引擎。跨堆环拒绝建立，普通插件可使用独立进程。没有全程 10 ms 停顿保证 |
| [抢占、迁移与阻塞预测](original/preempt) | 原生插件合作式取消。需要强制终止时选进程 |
| [固定入口常驻演示](original/resident) | 使用[项目级 FTLC 开发宿主](../project)和正常源码文件 |

## 复核历史结果

[原始文件](original)保留 99 份可逐行审阅的退役源码、输入、补丁和测量记录。[配套源码](support.tar.xz)保存同一时间点的其余 323 份 UTF-8 文本。它们共同还原当时的 `cpp/`，不会混入今天的宿主。压缩包不含可执行文件、语言引擎、编译器。原始试验需要另备同期外部依赖。历史报告中的命令仅适用于该快照。

在仓库根使用 Python 3.12 或更高版本。输出路径必须尚不存在并位于当前 `cpp/` 外。脚本按[逐文件摘要](original.sha256)核验 LF 内容，校验通过才创建目标树。

```sh
python -B cpp/archive/restore.py target/retired
```

```text
verified 422 files
created historical source copy
```

再次指定同名目录会退出并输出 `restore: choose a new path`。写入活跃源码树会输出 `restore: select a destination outside cpp`。脚本不会启动任何历史代码。
