<div align="center">

# ABCFramework

**稳定、模块化、编译期品牌化的 Windows x64 游戏插件框架共享底座**

<p align="center">
  <a href="#-核心特性">核心特性</a> ·
  <a href="#-架构与模块清单">架构与模块</a> ·
  <a href="#-快速上手">快速上手</a> ·
  <a href="#-产品仓接入与编译期品牌体系">品牌体系</a> ·
  <a href="#-sdk-与-schema-模板同步">SDK 与 Schema</a> ·
  <a href="#-鸣谢">鸣谢</a>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/platform-Windows%20x64-0078D6?logo=windows" alt="Platform" />
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus" alt="C++20" />
  <img src="https://img.shields.io/badge/Build-CMake%203.22%2B%20%2F%20MSVC-informational" alt="CMake MSVC" />
</p>

</div>

---

## ⚠️ 免责声明

> [!NOTE]
> `ABCFramework` 是一套面向 Windows x64 插件平台的共享底层基础设施，专注于**研究、诊断、运行时托管与插件平台开发**，不得用于作弊行为。
> 本仓库只包含游戏无关的通用底座与按引擎拆分的公共套件，**不包含任何具体游戏的偏移、签名、逆向 Profile、绕过逻辑或私有插件代码**。

> [!CAUTION]
> 内存读写、函数 Hook、手工映射与进程诊断会读取或修改目标进程运行状态，可能导致程序崩溃、数据损坏或账号风险。
> 日志、崩溃转储与诊断包**可能包含敏感信息**，分享前请审查并脱敏。**您应充分了解并自愿承担使用本框架及其衍生构建可能带来的所有风险。**

---

## ✨ 核心特性

- 🏷️ **100% 编译期品牌替换与零指纹**：产品仓通过 `cmake/*Identity.cmake` 在编译期直接注入品牌常量、C++ 命名空间（`ABC_NAMESPACE_BEGIN`）、服务前缀与 `consteval` 加密字面量（`ABC_TEXT`）；最终产物不含 `"ABCFramework"` 字面量，也无运行时拼串开销。
- 🪝 **多 Hook 链引擎**：单物理锚点承载有序逻辑 Hook 链，支持优先级与 FIFO 排序、默认禁用消除启动竞态、W^X 分离 RX/RW 跳板池、JMP 链路跟踪（`FollowJmp`）、原始字节透视与签名补盲、PE IAT / 影子虚表（保留 MSVC x64 RTTI）以及分级线程静默回收。
- 🧩 **隔离与热重载插件宿主**：`abc_plugin_host` 统一负责包发现、依赖解析、文件监听、阴影发布、资源账本、生命周期租约排空与超时隔离（Quarantine），并通过 `IPluginServiceExtension` 与 `IPluginModuleLoader`（Win32 `LoadLibrary` / 手工映射）彻底解耦引擎差异。
- 🪟 **共享游戏内管理界面**：`abc_ui` 提供完整的插件管理、仓库浏览、设置与首次启动公告、主题/毛玻璃材质、统一开发者 Hook 链与诊断视图，各产品通过 `IPlatformHostPageProvider` 仅注入自有页面与兼容快照。
- 🎨 **DX11 / DX12 嵌入渲染与全离线着色器**：`abc_render_common`、`abc_render_dx11` 与 `abc_render_dx12`（含可选 `abc_render_dx12_aux`）共享输入、IME、资源上传与玻璃材质管线；所有 HLSL 经 `fxc` 离线编译为字节码数组，生产 Core 镜像**零 `d3dcompiler*.dll` 运行期导入**。
- ⚙️ **按需链接的引擎套件**：`abc_engine_ue5` 与 `abc_engine_unity` 分别沉淀 UE5（反射、资产、网络解码、Pak Mod 运行时）与 Unity/IL2CPP（元数据、Dump、方法槽位 Hook）通用能力，新游戏只需编写极薄的适配器与 Profile 即可接入。
- 📦 **唯一真源 SDK 与 Schema 模板**：通过纯 CMake 脚本将公共纯 C11 ABI（含 V1 兼容前缀与 V2 Hook/C++20 `Hook<T>`）和 JSON Schema 渲染同步到各产品仓原生路径，外部插件作者完全无感，且 configure / CI 自动校验零漂移。


---

## 🏗️ 架构与模块清单

```mermaid
flowchart TD
    subgraph L1["Layer 1 · Core 通用底座（100% 游戏与引擎无关）"]
        BASE["abc_base / abc_runtime / abc_plugin_scope"]
        HOOK["abc_hook（多 Hook 链 · StubPool W^X · Unhooker · FollowJmp · Quiesce）"]
        PLAT["abc_platform_memory / abc_platform_windows / abc_services / abc_i18n"]
        DIAG["abc_diagnostics / abc_packet_capture / abc_repository"]
        DELIV["abc_launcher（Standard & Compatibility 手工映射）/ abc_bootstrap"]
        HOST["abc_plugin_host（IPluginServiceExtension · IPluginModuleLoader）"]
        UI["abc_ui_core / abc_ui（PlatformHost 壳 · IPlatformHostPageProvider）"]
    end

    subgraph L2["Layer 2 · Engine Kits 按需引擎套件（engines/）"]
        R_COMMON["abc_render_common（离线 HLSL · IME · 输入 · 嵌入桥接）"]
        R_DX11["abc_render_dx11（D3D11 嵌入渲染 · AOT ImGui Shim · LiquidGlass）"]
        R_DX12["abc_render_dx12 / abc_render_dx12_aux（D3D12 嵌入渲染 · Readback）"]
        E_UE5["abc_engine_ue5（BuildProfile · 反射 · 资产 · 网络 · Pak 运行时）"]
        E_UNITY["abc_engine_unity（IL2CPP · 元数据 · Dump · MethodSlot Hook）"]
    end

    subgraph L3["Layer 3 · 下游产品仓（仅保留具体游戏适配器、Profile、插件与组合根）"]
        P_UE5["UE5 产品仓（按需组合 DX11 / DX12）"]
        P_UNITY["Unity / IL2CPP 产品仓（DX11）"]
        P_CUSTOM["自定义产品仓（仅链接 Core 或自建引擎层）"]
    end

    L1 --> R_COMMON
    R_COMMON --> R_DX11
    R_COMMON --> R_DX12
    L1 --> E_UE5
    L1 --> E_UNITY

    R_DX11 --> P_UE5
    R_DX12 --> P_UE5
    E_UE5 --> P_UE5

    R_DX11 --> P_UNITY
    E_UNITY --> P_UNITY

    L1 --> P_CUSTOM
```

### 🧱 Core 基础与 Hook

| Target | 源码目录 | 职责 |
| --- | --- | --- |
| `abc_base` | `core/base/` | 编译期 `brand_config.hpp`、`consteval` `ABC_TEXT` 字面量混淆、FLS `thread_local_value.hpp`、零 TLS 编译选项传播 |
| `abc_runtime` | `core/runtime/` | 线程域 `Dispatcher`、`RuntimeDispatchers`、`RuntimeSession`、`ServiceGraph`、手工映射异常支持、进程适配器注册表与实例互斥 |
| `abc_plugin_scope` | `core/plugin/` | 无锁原子 `BarrierState`、`PluginScope` 代际回调租约与 `ResourceLedger` 逆序资源回收 |
| `abc_hook` | `core/hook/` | 多 Hook 链 `HookManager`、W^X `StubPool`、`Unhooker`、HDE64 `FollowJmp`、PE IAT / 影子虚表策略、全局引用计数 + RX 硬化 `MinHookBackend` 与分级线程静默 |

### 🔧 平台、服务、诊断与交付

| Target | 源码目录 | 职责 |
| --- | --- | --- |
| `abc_platform_memory` | `core/platform/windows/` | 进程内存访问、模块内存服务与字节签名扫描服务 |
| `abc_platform_windows` | `core/platform/windows/` | INI 配置、内嵌 HTTP / WebSocket 服务、进程级内存虚拟文件（`memory_files`） |
| `abc_services` | `core/services/` | 原子可靠存储、结构化日志与保留策略、签名更新器、遥测客户端、可选 `mcp_service` |
| `abc_i18n` | `core/i18n/` | 多语言目录解析、占位符校验、整体回退英文策略与内嵌宿主目录加载 |
| `abc_diagnostics` | `core/diagnostics/` | 进程/模块分析器、崩溃报告、JSON 诊断输出与命名管道服务 |
| `abc_packet_capture` | `core/diagnostics/` | 可选的 Npcap 抓包与 UDP 解析（按 `ABC_ENABLE_PACKET_CAPTURE` 启用） |
| `abc_repository` | `core/repository/` | 插件仓库索引、安全 ZIP 解压、签名/哈希校验、原子更新事务与中断回滚 |
| `abc_launcher` | `core/launcher/` | Standard / Compatibility 双策略手工映射（含参数化 MASM）、发布更新检查、可选代理安装与归档解压 |
| `abc_bootstrap` | `core/bootstrap/` | 启动引导客户端与 `dwmapi` 代理入口（`core/bootstrap/dwmapi/proxy_main.cpp`） |

### 🔌 插件宿主与公共界面

| Target | 源码目录 | 职责 |
| --- | --- | --- |
| `abc_plugin_host` | `core/plugin/` | 插件目录、兼容校验、依赖解析、文件/配置热监听、阴影库、IPC、`ScopedPlatformServices`、`PluginManager` 及 `IPluginServiceExtension` / `IPluginModuleLoader` |
| `abc_plugin_ui_contracts` | `core/plugin/` | 渲染无关的输入快照、快捷键、逻辑 UI 资源与渲染后端抽象契约 |
| `abc_ui_core` | `core/ui/` | `InputService`、WIC 图像解码、`UiResourceRegistry` 与插件 UI 服务工厂（支持独立于 `abc_plugin_host` 构建） |
| `abc_ui` | `core/ui/` | 平台设置、公告、主题/配色/液态玻璃材质、布局与模型；启用 `ABC_UI_BUILD_SHELL` 后包含 ImGui 服务与通用 `PlatformHost` 壳 |

### 🎮 按需引擎套件（`engines/`）

| Target | 启用开关 | 职责 |
| --- | --- | --- |
| `abc_render_common` | `ABC_BUILD_RENDER` | 公共嵌入桥接、输入与 IME 处理、离线 HLSL 编译管线、AOT ImGui 着色器垫片 |
| `abc_render_dx11` | `ABC_RENDER_ENABLE_DX11` | D3D11 嵌入渲染、空帧零 RTV `Validate()`、代理 SwapChain、资源上传与玻璃后端 |
| `abc_render_dx12` | `ABC_RENDER_ENABLE_DX12` | D3D12 嵌入渲染、描述符分配器、只读纹理回读、共享句柄导入与玻璃后端 |
| `abc_render_dx12_aux` | `ABC_RENDER_ENABLE_FRAME_AUX` | 可选的 D3D12 辅助帧消费管线（离线 `frame_aux.hlsl`） |
| `abc_engine_ue5` | `ABC_ENGINE_ENABLE_UE5` | UE5 Build Profile、符号解析、反射查询、资产/Cooked 属性、网络反序列化、Pak Mod 运行时与 UE5 插件扩展 |
| `abc_engine_unity` | `ABC_ENGINE_ENABLE_UNITY` | IL2CPP 绑定与 Dump、Unity Build Profile、只读元数据、帧时钟与解释执行 `UnityMethodSlotStrategy`、Unity 插件扩展 |

---

## 🚀 快速上手

> [!NOTE]
> `ABCFramework` 仅支持 **Windows x64**，使用 CMake Preset `windows-vs2022`（Visual Studio 2022）与 `windows-relwithdebinfo` 构建。

### 独立构建（默认测试品牌 `AbcTest`）

```powershell
cmake --preset windows-vs2022
cmake --build --preset windows-relwithdebinfo
ctest --preset windows-relwithdebinfo
```

独立构建默认只构建 Core 基础设施（无头模式，`ABC_UI_BUILD_SHELL=OFF`）并自动开启集成测试（`ABC_BUILD_TESTS=ON`）；需要同时验证引擎套件、管理壳与离屏渲染时可按需开启：

```powershell
cmake --preset windows-vs2022 `
  -DABC_UI_BUILD_SHELL=ON `
  -DABC_BUILD_RENDER=ON `
  -DABC_ENGINE_ENABLE_UE5=ON `
  -DABC_ENGINE_ENABLE_UNITY=ON
cmake --build --preset windows-relwithdebinfo
ctest --preset windows-relwithdebinfo
```

### 运行集成测试（CTest）

`tests/` 提供面向 `ABCFramework` 自身公开契约与跨模块链路的离线集成测试，不依赖真实游戏进程或外部网络：

- **默认开关策略**：独立构建 `ABCFramework` 时 `ABC_BUILD_TESTS` 默认为 `ON`；作为 `add_subdirectory()` 被下游产品仓引入时默认 `OFF`，不会污染产品仓的构建目标或发布包（如需联调可显式传 `-DABC_BUILD_TESTS=ON`）。
- **按标签分层执行**：

```powershell
# 运行全部已启用套件
ctest --preset windows-relwithdebinfo

# 仅运行纯内存 / 合成镜像快速套件（不含 WARP GPU 渲染）
ctest --preset windows-relwithdebinfo -L fast

# 仅运行 WARP DX11 / DX12 渲染与 IME 集成测试
ctest --preset windows-relwithdebinfo -L gpu
```

| 套件 | 标签 | 启用条件 | 验证范围 |
| --- | --- | --- | --- |
| `abc_test_runtime_hook` | `core;fast` | 默认启用 | `ServiceGraph` 拓扑启停与部分失败回滚、`RuntimeSession` + `RuntimeDispatchers`、`PluginScope` 租约与 `ResourceLedger` 逆序回收、HookV2 优先级链/热摘除/原始字节透视、`PointerSlot`、`AdapterServiceRegistry` |
| `abc_test_platform_services` | `core;fast` | 默认启用 | 内存与签名扫描、`ReliableStorage` 原子读写与路径越界拦截、`StructuredLogger` 轮转、`i18n` 目录与回退、`SignatureUpdater` 锚点学习恢复与 `ResolveLayout`、`AnalyzerConfig`、`MemoryFileSet` |
| `abc_test_plugin_repository` | `plugin;fast` | `ABC_BUILD_PLUGIN_HOST` | 编译并装载真实 C ABI 示例插件（`abc_test_sample_plugin.dll`），端到端验证 `PluginManager` 发现/启停/配置持久化/本地化/Profile/IPC/热重载/排空；`ScopedPlatformServices`；`SafeZip` 越界防护与 `SemVer` |
| `abc_test_ui_core` | `ui;fast` | `ABC_BUILD_UI` | `InputService` 热键与 UI 捕获仲裁、WIC RGBA8 解码、`PlatformSettingsStore` 版本冲突/校验/持久化；开启 `ABC_UI_BUILD_SHELL=ON` 时附带离屏 ImGui `PlatformHost` 生命周期验证 |
| `abc_test_render_dx` | `render;gpu` | `ABC_BUILD_RENDER` | `EmbeddedImeContext`、WARP D3D11 RGBA 纹理/SRV 创建、WARP D3D12 描述符分配器保留槽与回收 |
| `abc_test_engine_ue5` | `ue5;fast` | `ABC_ENGINE_ENABLE_UE5` | `LiveSymbolMemory` 合并已 Hook 原始字节、`SymbolResolver` 内置校验器与 `SignatureUpdater` 恢复、`ue5-streaming-source-layout-v1`、`Ue5BitReader` 与 `ReadPakModCatalog` |
| `abc_test_engine_unity` | `unity;fast` | `ABC_ENGINE_ENABLE_UNITY` | `UnityBuildProfile` 加载与入口字节校验、`DispatchTickHook` 真 MinHook 启停与失败诊断、`SplitMethodImageFilter` |

下载的依赖源码默认仅从当前构建目录的 `_deps/` 复用，不扫描兄弟产品仓。需要复用其他本地缓存时，可显式指定：

```powershell
cmake --preset windows-vs2022 `
  "-DABC_DEPS_SOURCE_DIR=C:/DependencyCache/_deps" `
  "-DABC_DEPS_SOURCE_DIRS=D:/SharedCache/_deps;E:/OfflineCache/_deps" `
  "-DABC_DEPS_SOURCE_PREFIXES=myproduct;otherproduct"
```

`ABC_DEPS_SOURCE_DIR` 保留单目录入口，`ABC_DEPS_SOURCE_DIRS` 接受分号分隔的额外目录，`ABC_DEPS_SOURCE_PREFIXES` 可选，用于识别 `<前缀>_<依赖名>-src` 形式的旧缓存。搜索顺序为单目录、额外目录、当前构建目录；各目录优先查找无前缀的源码。三个参数均可通过同名环境变量为首次配置提供默认值，也可写入已被 Git 忽略的 `CMakeUserPresets.json`。显式设置的 `FETCHCONTENT_SOURCE_DIR_<依赖名大写>` 始终优先；未命中时仍由 FetchContent 下载。

底座自行构建的 BLAKE3 在 MSVC x64 下默认启用 SSE2、SSE4.1、AVX2 与 AVX-512，通过上游运行时 CPU / 操作系统检测选择实现，仍保留便携回退。SIMD 使用 C intrinsics，不依赖汇编构建或加载器 TLS，兼容手工映射；AVX 编译选项仅用于对应实现文件。可用 `-DABC_BLAKE3_ENABLE_SIMD=OFF` 选择纯便携实现，其他工具链继续使用便携实现。产品仓已提供的 BLAKE3 target 沿用产品仓的配置。

### 版本与发布（CI/CD）

- **版本号唯一真源**：遵循语义化版本（`vMAJOR.MINOR.PATCH`，支持 `-alpha.N` / `-beta.N` / `-rc.N` 预发布后缀），由 Git Tag 统一驱动，不在仓库中维护易漂移的手工 `VERSION` 文件。[`cmake/ABCFrameworkVersion.cmake`](cmake/ABCFrameworkVersion.cmake) 支持通过 `-DABC_FRAMEWORK_VERSION=` 显式传入，未指定时自动回退到最近的 `v*` Git Tag（无 Tag 时默认 `0.0.0`），且不注入下游产品二进制。
- **持续集成与发布**：[`.github/workflows/windows.yml`](.github/workflows/windows.yml) 在每次推送与 PR 时自动执行：
  1. `static-checks`：运行 [`tools/check_framework_hygiene.ps1`](tools/check_framework_hygiene.ps1)（无裸 `thread_local`、SDK 模板清单一致、JSON Schema 模板语法校验与 `git diff --check`）。
  2. `build-and-test`：`headless-minimal`（4 套 CTest）与 `full-all-kits`（含 Shell、DX11/DX12 WARP、UE5、Unity 与编译期字面量加密，全部 7 套 CTest）双矩阵构建与测试。
  3. `subproject-smoke`：模拟外部自定义品牌 `add_subdirectory()` 链接出测试 Core DLL，校验 `ABC_BUILD_TESTS` 默认关闭、无 `.tls` 段且无品牌字面量泄漏。
  4. `release`：推送 `v*` Tag 且上述门禁全绿后，由 `git-cliff`（[`.github/cliff.toml`](.github/cliff.toml)）生成更新日志，自动打包干净源码归档（`.zip` / `.tar.gz` + `SHA256SUMS.txt`）并签发构建溯源证明发布 GitHub Release。

### 在产品仓中联调开发

产品仓默认通过锁定的 Git Submodule `third_party/ABCFramework` 构建，保证 CI 与发布 100% 可复现；本机同时修改底座与多个产品仓时，开启同级目录覆盖即可零延迟联调：

```powershell
# 在下游产品仓目录下执行：
cmake --preset windows-vs2022 -DABC_USE_SIBLING_CHECKOUT=ON
cmake --build --preset windows-relwithdebinfo
```

也可通过 `-DABC_SOURCE_DIR=<绝对路径>` 显式指定任意本地检出目录。产品仓 `tools/` 下的薄包装脚本同样会自动读取 `CMakeCache.txt` 中的 `ABC_SOURCE_DIR` / `ABC_USE_SIBLING_CHECKOUT` 路由到对应版本的共享脚本。

---

## 🧩 产品仓接入与编译期品牌体系

产品仓不共享预编译二进制，而是通过 `add_subdirectory()` 将 `ABCFramework` 静态编译进各自的构建树。产品仓在 `cmake/` 目录提供一组编译期配置文件即可完成全部定制：

| 产品仓配置文件 | 作用 |
| --- | --- |
| `cmake/BrandIdentity.cmake` | 声明 `ABC_BRAND_PASCAL` / `ABC_BRAND_UPPER` / `ABC_BRAND_LOWER`、`ABC_IMPL_NS`（真实符号命名空间）、`ABC_GAME_ID` 及 `ABC_ENABLE_LITERAL_OBFUSCATION` |
| `cmake/FrameworkFeatures.cmake` | 开关平台特性（MCP、抓包、启动器归档、`zh-TW`、遥测默认地址、配置项开关与仓储 Profile 类型等） |
| `cmake/LauncherIdentity.cmake` | 声明启动器手工映射策略（`STANDARD` / `COMPATIBILITY`）、目标进程名、发布仓库与代理工具开关 |
| `cmake/SchemaIdentity.cmake` | 声明各产品 JSON Schema 的 Draft、`$id` 前缀与 Profile 校验策略 |
| `cmake/UiIdentity.cmake` | 声明产品 UI 呈现与行为策略（布局、主题轮询、窗口材质、路由与设置 Schema 版本） |
| `cmake/RenderIdentity.cmake` | 选择 DX11 / DX12 / `frame_aux` 组合及渲染日志、IME 与 Hook Owner 标识 |
| `cmake/EngineIdentity.cmake` | 选择 `ABC_ENGINE_ENABLE_UE5` 或 `ABC_ENGINE_ENABLE_UNITY` |

**编译期代码替换机制**：
- `ABCFramework` 内部源码使用 `ABC_NAMESPACE_BEGIN` / `ABC_NAMESPACE_END` 展开到产品真实命名空间（如 `myproduct_fw`），通过 `namespace abc = ABC_IMPL_NS;` 保持源码统一书写体验；
- 服务 ID 等字面量经 `ABC_SERVICE_ID("interop.hook")` 在预处理期直接拼接成完整品牌字面量，再送入 `consteval` `ABC_TEXT(...)` 加密；
- 宿主内部通过 `.build/_abc_framework/generated/include/abc/brand_abi_aliases.hpp` 直接 `using` 映射到产品原生 C ABI 结构体，**零重复 C ABI 定义、零 `reinterpret_cast`**。

---

## 📦 SDK 与 Schema 模板同步

公共 SDK 头文件模板位于 [`sdk/templates/`](sdk/templates/ManagedSdk.cmake)，公共 Schema 模板位于 `schemas/templates/`。采用**模板真源 + 成品落盘提交 + Configure/CI 自动零漂移校验**的工作流：

- 外部与内建插件始终直接包含各自产品仓的原生头文件（如 `<myproduct/sdk/...>`），无需先跑 CMake 即可获得完整的 IDE 补全与 F12 跳转，且完全感知不到 `ABCFramework` 存在。
- 产品独有的游戏服务头继续保留在各产品仓本地，同步脚本仅管理清单内带 `AUTO-GENERATED` 标记的文件，绝不误删产品私有头。

修改模板后，可通过 CMake 脚本同步或校验下游产品仓的 SDK 与 Schema：

```powershell
# 同步单个产品仓的受管 SDK 头文件与 Schema
cmake -DPRODUCT_ROOT=../MyProduct -DMODE=SYNC -P cmake/SyncBrandSdk.cmake
cmake -DPRODUCT_ROOT=../MyProduct -DMODE=SYNC -P cmake/SyncBrandSchemas.cmake

# 校验单个产品仓是否零漂移（忽略 Windows CRLF/LF 行尾差异，同时校验受管清单）
cmake -DPRODUCT_ROOT=../MyProduct -DMODE=CHECK -P cmake/SyncBrandSdk.cmake
cmake -DPRODUCT_ROOT=../MyProduct -DMODE=CHECK -P cmake/SyncBrandSchemas.cmake

# 批量同步或校验：通过环境变量声明同级产品仓列表（分号分隔）
$env:ABC_SYNC_SIBLINGS = 'MyProduct;OtherProduct'
pwsh -NoProfile -File tools/sync_all_siblings.ps1 -Mode SYNC
pwsh -NoProfile -File tools/sync_all_siblings.ps1 -Mode CHECK

# 也可在当前 PowerShell 会话中显式传入列表，覆盖环境变量
& ./tools/sync_all_siblings.ps1 -Mode CHECK -Products MyProduct,OtherProduct
```

列表中的目录名相对于 `-SiblingRoot`（默认是底座仓的父目录）解析。未提供列表时脚本会报错；执行前会先检查所有产品目录及品牌、Schema 配置文件。真实产品列表只保留在本机环境中。

> [!TIP]
> 各产品仓同时提供 `sync_brand_sdk` CMake 自定义目标，并在每次 `cmake --preset windows-vs2022` 时自动执行 `MODE=CHECK`；若修改了受管文件却未从模板同步，configure 阶段会直接给出具体漂移文件与修复命令。

---

## 📁 目录结构

```text
ABCFramework/
├── .github/
│   ├── cliff.toml                     # git-cliff 变更日志配置
│   └── workflows/windows.yml          # CI 矩阵测试、子项目无 TLS 冒烟与 v* Tag 自动发布
├── CMakeLists.txt                     # 根编排、abc_static_library 与分层 Target 装配
├── CMakePresets.json                  # windows-vs2022 / windows-relwithdebinfo 构建与测试预设
├── cmake/                             # 依赖管理、SDK/Schema 同步脚本与各层 CMake 模块
├── core/
│   ├── base/                          # brand_config 模板、consteval ABC_TEXT、FLS、Core API 模板
│   ├── runtime/                       # Dispatcher、RuntimeSession、ServiceGraph、异常与适配器注册表
│   ├── hook/                          # 多 Hook 链引擎、W^X StubPool、Unhooker、FollowJmp、Quiesce
│   ├── platform/windows/              # 内存、签名扫描、配置、Web/WebSocket 服务、MemoryFiles
│   ├── services/                      # 存储、结构化日志、保留策略、签名更新、遥测、可选 MCP
│   ├── diagnostics/                   # 进程分析、崩溃报告、管道服务、可选 Npcap/UDP 抓包
│   ├── i18n/                          # 多语言解析、校验与嵌入式目录加载
│   ├── repository/                    # 仓储索引、加解密、SafeZip、原子更新事务与回滚
│   ├── plugin/                        # 插件宿主、PluginScope、SPI 扩展与 Win32/ManualMap 加载器
│   ├── ui/                            # 输入、UI 资源、设置/公告/主题、毛玻璃与 PlatformHost 壳
│   ├── launcher/                      # Standard/Compatibility 手工映射（含 MASM）、更新与代理安装
│   └── bootstrap/                     # 引导客户端、dwmapi 代理入口与代理生成器
├── engines/
│   ├── render_common/                 # 嵌入桥接、IME、输入、离线 HLSL 与 AOT ImGui 着色器垫片
│   ├── render_dx11/                   # D3D11 嵌入渲染、空帧校验、代理 SwapChain 与玻璃后端
│   ├── render_dx12/                   # D3D12 嵌入渲染、描述符分配、只读回读与可选 frame_aux
│   ├── ue5/                           # 通用 UE5 引擎、反射、资产、网络、Pak Mod 与插件扩展套件
│   └── unity/                         # 通用 Unity/IL2CPP、元数据、Dump、MethodSlot Hook 与扩展套件
├── schemas/templates/                 # 受管 JSON Schema 模板（Manifest / Profile / 仓储 / BuildProfile）
├── sdk/                               # 唯一真源纯 C11 + C++20 SDK 模板与 brand_abi_aliases 映射
├── tests/                             # 独立 CTest 集成测试套件与示例 C ABI 插件 DLL
└── tools/                             # 共享检查/打包/诊断脚本与 sync_all_siblings.ps1
```

---

## ❤️ 鸣谢

`ABCFramework` 在构建或运行时使用了以下优秀的开源项目与设计参考：

**Runtime、Hook 与界面**

- [Dear ImGui](https://github.com/ocornut/imgui) — 内嵌图形界面与平台管理壳
- [MinHook](https://github.com/TsudaKageyu/minhook)（含 Hacker Disassembler Engine 64）— 内联函数 Hook 后端与指令长度解码
- [nlohmann/json](https://github.com/nlohmann/json) 与 [JSON schema validator](https://github.com/pboettch/json-schema-validator) — JSON 解析与 Manifest / Profile / 仓储 Schema 校验
- [BLAKE3](https://github.com/BLAKE3-team/BLAKE3) — Mod 容器与内容指纹哈希
- [miniz](https://github.com/richgel999/miniz) — 插件包 ZIP 解析

**启动器归档（按需启用）**

- [libarchive](https://github.com/libarchive/libarchive)、[XZ Utils liblzma](https://github.com/tukaani-project/xz) 与 [zlib](https://zlib.net/) — 启动器 Mod 与运行包归档解压

**设计参考**

- [Dalamud](https://github.com/goatcorp/Dalamud) — 多 Hook 链、默认禁用防竞态、原始字节透视与插件托管设计参考
