# AVF — Audio/Video Framework

跨平台 C++17 音视频管线框架,设计灵感来自 GStreamer,统一抽象覆盖播放 / 推流 / 编辑三类场景。

设计文档见 [docs/AVF-design.md](docs/AVF-design.md)。

配套 Android 演示工程见 **[AVF-Demo](https://github.com/xiaodechang/AVF-Demo)** —
基于 `avf::Editor` / `avf::Player` + Android GL sink,演示预览、多轨合成、时间线特效与导出。

## 当前状态

骨架阶段 (skeleton):
- L0 基础设施 — 热路径完整实现 (`intrusive_ptr` / `MiniObject` / `ClockTime` / `Result` / `Logger`)
- L1 数据载体 — `Buffer` / `Memory` / `Caps` / `Structure` 可用,其他类型为声明
- L2 数据流节点 — `Pad` / `Element` / `Bin` / `Pipeline` 含最小状态机实现
- L3 插件基类 — 仅声明
- L4 系统集成 — `Bus` 含最小 MPMC 实现,其他声明
- L5 业务门面 — 仅声明
- 单元测试 — `intrusive_ptr` / `Buffer` COW / `Caps` 交集 / `Pipeline` 状态机

下一阶段:补齐 L3 / L4 实现 + 第一条 loopback demo (videotestsrc → identity → fakesink)。

## 构建

```bash
cmake -S . -B build -DAVF_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

依赖: 仅 CMake 3.16+ 与 C++17 编译器。GoogleTest 通过 `FetchContent` 自动下载。

## 目录布局

```
avf/
  include/avf/
    core/      L0..L2 公共头
    base/      L3 插件基类公共头
    system/    L4 系统集成公共头
    api/       L5 业务门面公共头
  src/         实现文件 (与 include 平行)
  plugins/     插件实现 (本阶段为空)
  apps/        CLI 示例 (本阶段为空)
  tests/       单元测试
  docs/        设计文档
```

## 开发约定

见设计文档第 13 节。简要:
- C++17,无外部依赖 (核心库内)
- 类型 PascalCase,方法/变量 snake_case,私有成员尾下划线,常量 `kFoo`
- RAII 至上,公共 API 返回 `Result<T>`,异常仅用于 OOM
- 热路径无锁,锁仅在 reconfigure 与状态切换的冷路径
