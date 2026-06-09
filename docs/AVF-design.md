# AVF 框架设计文档

> 这是骨架阶段(skeleton)的设计说明,与 `include/avf/`、`src/` 一一对应。后续阶段(plugins / runtime / facades)会在 `docs/` 下增量补充。

## 0. 目标与范围

构建一套跨平台的 C++17 音视频管线框架,覆盖三类业务:

- **播放 (Player)** —— 文件/网络源 → 解封装 → 解码 → 同步渲染。
- **推流 (Publisher)** —— 采集 → 编码 → 封装 → 网络传输。
- **编辑 (Editor)** —— 多 track 时间线 → 合成/特效 → 预览 + 导出。

这三类业务共用同一套 `Element` / `Pad` / `Pipeline` 模型,差异只在 **元件组合方式** 与 **门面 API**,框架本身不区分。

## 1. 分层

```
L5  api/        Player / Publisher / Editor (业务门面)
L4  system/     Bus / Clock / Task / Registry / PluginLoader (运行时支撑)
L3  base/       BaseSrc / BaseSink / BaseTransform / BaseDecoder / BaseEncoder / ... (插件基类)
L2  core/       Pad / Element / Bin / Pipeline (拓扑节点)
L1  core/       Buffer / Memory / Caps / Structure / Event / Query / Message (数据载体)
L0  core/       IntrusivePtr / MiniObject / ClockTime / Result / Logger / Signal (基础设施)
```

依赖方向自底向上单向。每一层不准反向引用上层。

```mermaid
flowchart BT
    L0[L0 基础设施] --> L1[L1 数据载体]
    L1 --> L2[L2 节点]
    L2 --> L3[L3 插件基类]
    L2 --> L4[L4 系统集成]
    L3 --> L5[L5 业务门面]
    L4 --> L5
```

## 2. L0 — 基础设施

| 类型 | 用途 |
| --- | --- |
| `IntrusivePtr<T>` | 侵入式智能指针。T 需提供 `ref/unref`,所有 MiniObject 派生类都满足。 |
| `MiniObject` | 所有共享数据载体的基类。`atomic refcount` + 标志位 + `do_destroy` 钩子。 |
| `ClockTime` | 强类型纳秒时间。提供 `from_seconds/milliseconds`、`none`、`infinity`。 |
| `Result<T>` / `Result<void>` | 类 `expected` 的错误返回类型,C++17 实现,C++23 可直接换成 `std::expected`。 |
| `Error` + `ErrorCode` | 结构化错误,可链式 `cause`。 |
| `Logger` | 等级 + 类别 + 可替换 sink。默认写 stderr。 |
| `Signal<Args...>` | 多播回调。emit 拷贝 snapshot,允许在回调中 connect/disconnect。 |
| `PropertyTable` | 元件可调参数的运行时反射表。 |

**约定**:公共 API 不抛异常,异常仅留给 OOM 这种"不可继续"的情况。所有失败路径走 `Result<T>` + 总线 `Error` 消息。

## 3. L1 — 数据载体

```mermaid
classDiagram
    MiniObject <|-- Buffer
    MiniObject <|-- Memory
    MiniObject <|-- Caps
    MiniObject <|-- Event
    MiniObject <|-- Query
    MiniObject <|-- Message
    Buffer "1" --> "*" Memory : memories
    Buffer "1" --> "*" Meta    : metas
    Caps   "1" --> "*" Structure : structures
```

### 3.1 Buffer / Memory / Allocator / BufferPool

- `Buffer` 持有 1..N 个 `Memory`,以及 0..N 个 `Meta`。
- `Memory` 是字节存储的抽象,具体子类决定后端(CPU 堆、AHardwareBuffer、CVPixelBuffer、GL 纹理、DMA-BUF)。
- `Allocator` 是 `Memory` 的工厂。骨架阶段提供 `CpuAllocator`。
- `BufferPool` 用于热路径上避免 `new`,骨架仅声明接口。

**COW**:`Buffer::make_writable(buf)` 在 `refcount==1` 时直接返回原对象;否则调用 `copy_deep()` 复制一份,Sender 收回唯一所有权。

### 3.2 Caps / Structure / Value

- `Structure` = 名字 + 字段 map。字段值可以是 `bool / int64 / double / string / Fraction / IntRange / ValueList`。
- `Caps` = 有序的 `Structure` 列表,代表"可能格式集合"。
- 两个核心算子:`Caps::intersect(a,b)` 与 `Caps::fixate()`。`fixate` 把 IntRange 取下界、ValueList 取首元素。
- 协商时:src pad 上送 caps,sink pad 上送 caps,框架取交集 → 选第一个结构 → fixate,通过 `Event::Caps` 下行通知。

### 3.3 Event / Query / Message

| 通道 | 方向 | 同/异 |
| --- | --- | --- |
| Buffer | 下游 | 异步 |
| Event | 上行或下行,跟流走 | 异步 |
| Query | 双向(临时调用) | 同步 |
| Message | 上行到 Bus | 异步 |

## 4. L2 — 节点

```mermaid
classDiagram
    Element <|-- Bin
    Bin     <|-- Pipeline
    Element "1" --> "*" Pad : pads
    Pad     "1" --> "1" Pad : peer
```

### 4.1 Pad

- `direction`: Src / Sink。
- `mode`: Push / Pull(skeleton 仅默认 Push)。
- 三个钩子:`chain_fn`(收 buffer)、`event_fn`(收 event)、`query_fn`(响应 query)。Owner 元件构造时安装。
- `link(src, sink)` 仅做方向/独占检查;真正的 caps 协商在状态切换 + 第一个 buffer push 时触发。

### 4.2 Element

- 持有 pad 列表、PropertyTable、Bus 指针、Clock 指针、状态。
- 状态机:`NULL ↔ READY ↔ PAUSED ↔ PLAYING`,严格相邻。
- `change_state(target)` 自动一步步走到目标,每一步执行虚函数钩子,并向 Bus 投递 `StateChanged` 消息。
- 失败处理:任意一步钩子返回 `Failure`,整体返回 `Failure`,状态停在最后成功的那一档。

```mermaid
stateDiagram-v2
    [*] --> Null
    Null --> Ready: change_state_null_to_ready()
    Ready --> Paused: change_state_ready_to_paused()
    Paused --> Playing: change_state_paused_to_playing()
    Playing --> Paused: change_state_playing_to_paused()
    Paused --> Ready: change_state_paused_to_ready()
    Ready --> Null: change_state_ready_to_null()
```

### 4.3 Bin

- 元件容器,向上看是一个普通 Element,向下持有子 element。
- 状态切换的传播顺序:**上行(Null→Playing)从 sink 向 src** 反向遍历,**下行从 src 向 sink** 正向遍历,保证下游先 ready、上游后 pause。
- 子元件的 Bus / Clock 在 `add()` 时继承自父 Bin。

### 4.4 Pipeline

- 顶层 Bin。独自拥有 Bus 与 Clock。
- `PAUSED → PLAYING` 转移时捕获 `base_time = clock->now()`;所有 sink 通过 `running_time = pts + base_time` 来等待时钟。

## 5. L3 — 插件基类

| 基类 | 输入 | 输出 | 典型用途 |
| --- | --- | --- | --- |
| `BaseSrc` (抽象) | -  | 1 | 源元件公共骨架 |
| `PushSrc` | -  | 1 | 主动源:camera, mic, network |
| `PullSrc` | -  | 1 | 被动源:file, memory |
| `BaseSink` | 1  | - | 渲染/落盘/发送 |
| `BaseTransform` | 1 | 1 | 编解码、滤镜、变换 |
| `BaseDecoder` | 1 | 1 | 解码专用 |
| `BaseEncoder` | 1 | 1 | 编码专用 |
| `BaseParser` | 1  | 1 | 字节流帧化 (NALU/AU) |
| `Aggregator` | N  | 1 | 合成器/混音/封装 |

骨架只放声明 + 必要的构造逻辑(自动建 sink/src pad);具体行为留给下一阶段的真实插件。

## 6. L4 — 系统集成

- **Bus**:线程安全消息队列。`post` 非阻塞;`pop_timed` 阻塞等候;`enable_watcher` 起一条 worker 线程做异步回调。`sync_handler` 用于必须在原线程回调的场景(很少用)。
- **Clock / SystemClock**:`SystemClock` 基于 `std::chrono::steady_clock`。后续 `AudioClock`、`NetworkClock`、`ManualClock` 实现同一接口。
- **Task**:可启动/暂停/停止的"重复执行单元",绑定到一条 std::thread。元件的 src/sink pad 在 PAUSED 时启动各自的 Task。
- **TaskPool**:Task 的工厂。`DefaultTaskPool` 每个 Task 一条 std::thread;以后可换"固定大小线程池 + 任务窃取"。
- **Registry**:元件工厂的全局表。插件通过 `register_element_factory` 注册。
- **PluginLoader**:`dlopen`/`LoadLibrary` 加载 `.so`/`.dll`,寻找符号 `avf_plugin_entry()`,调用注册函数。骨架阶段仅声明接口。

## 7. L5 — 业务门面

三个门面都用 PIMPL,内部组装好一条 Pipeline,把元件细节藏起来:

- **Player**:`set_uri` → `prepare_async` → `play/pause/stop/seek`,加上状态/错误/EOS 回调。
- **Publisher**:`PublisherConfig` 描述目标参数(编码器/分辨率/码率/传输),`start_publish(url)` 一键发布,运行时可调码率/分辨率。
- **Editor**:`Track` + `ClipDescriptor` 模型,`set_preview_surface` + `play_preview` 做预览,`start_export` 触发离线导出。

## 8. 数据流与通道关系

```mermaid
sequenceDiagram
    autonumber
    participant App
    participant Pipeline
    participant Src as Element(Src)
    participant Trans as Element(Transform)
    participant Sink as Element(Sink)
    participant Bus
    App->>Pipeline: change_state(PLAYING)
    Pipeline->>Src: change_state(PLAYING)
    Pipeline->>Trans: change_state(PLAYING)
    Pipeline->>Sink: change_state(PLAYING)
    Src->>Trans: pad.push(buffer)
    Trans->>Sink: pad.push(buffer)
    Sink-->>Bus: post(Message::Eos)
    Bus-->>App: watcher / pop_timed
    Sink-->>Trans: send_event(QoS, upstream)
```

## 9. 并发模型

- **默认策略**:每个 src pad 自带一条 Task → 每个 element 独立线程。
- **同步点**:`Bin` 状态机切换、`Pipeline::base_time` 捕获、`Pad::link`。这些都是冷路径,允许加锁。
- **热路径**:`pad.push` 在已链接时只是函数指针调用 + 引用计数原子加减,不进入框架级锁。
- **Bus**:对外是单条 watcher 线程,内部 `mutex + condvar`。所有跨线程的"控制流"汇集到这里。
- **Caps & Pad 链接表**:用 `mutex` 保护;只在协商/重协商时被触发,平均 0 锁竞争。

## 10. 错误模型

- 同步:返回 `Result<T>`,调用者 `if (!r) return r.error()` 即可级联返回。
- 异步:`Bus` 上投递 `Message::Error`,业务门面把错误透传给应用回调,Pipeline 自身降到 PAUSED/READY。
- 无异常控制流。`new` 失败的 OOM 让 std::bad_alloc 直接传出。

## 11. 测试与质量

骨架阶段四项闭合单测:

1. `tests/test_intrusive_ptr.cc` —— 引计数加减、写时唯一性、reset、移动语义。
2. `tests/test_buffer_cow.cc` —— Buffer 内存分配、深拷贝、`make_writable` 共享/分叉、时间字段保留。
3. `tests/test_caps_intersect.cc` —— Any × Fixed、IntRange × Int、Range × Range、Value List × Fixed、fixate 正确性。
4. `tests/test_pipeline_state.cc` —— 顶层 Pipeline 状态机、子元件 transition 计数、base_time 捕获、StateChanged 消息上 Bus。

CI 后续会增加 ASAN / TSAN / UBSAN 三套构建。开关由 `-DAVF_ENABLE_ASAN/TSAN/UBSAN=ON` 控制。

## 12. 命名与编码约定(再贴一遍)

- 类型 `PascalCase`,函数/变量 `snake_case`,常量 `kFoo`。
- 类成员尾部 `_`(`refcount_`)。
- 优先 `enum class`、`[[nodiscard]]`、`noexcept`、`constexpr` —— 能在编译期表达的就别留到运行期。
- 公共 API 不抛异常,统一返回 `Result<T>`。
- 头文件只放声明 + 模板;实现走 `.cc`。LLVM/Google 折中风格:4 空格缩进,大括号同行。

## 13. 已收敛的开放决策

| 编号 | 决策 | 选择 |
| --- | --- | --- |
| D1 | 内存模型 | 自造 `MiniObject` + `IntrusivePtr`,显式 COW |
| D2 | Caps 表达 | `Structure` + `std::variant`(`bool/int64/double/string/Fraction/IntRange/ValueList`)|
| D3 | 默认调度 | per-pad-thread(每 src 一条 Task);可替换 `TaskPool` |
| D4 | 错误模型 | `Result<T>`(C++17 自实现;C++23 切到 `std::expected`)|
| D5 | 时钟接口 | 独立 `ClockTime` 包装,内部用 `int64_t` 纳秒 |
| D6 | 插件 ABI | C 入口 `avf_plugin_entry()` + 注册回调,跨编译器零 vtable 风险 |

## 14. 下一阶段路线

按优先级:

1. **第一条 demo pipeline**:`appsrc → identity → appsink`(纯内存,验证 push 路径)。
2. **第一个真实插件**:`videotestsrc`(生成测试图样)、`filesrc`(文件源)、`fakesink`(终点)。
3. **协商闭环**:在 Pad 加 caps 协商钩子,实现 `Event::Caps` 自动下发。
4. **Player 门面接通**:`filesrc → demuxer → decoder → videoconvert → glsink` 端到端走通。
