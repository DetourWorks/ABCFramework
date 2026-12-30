# ABCFramework Agent 协作约定

本文件是面向所有 AI 编码 Agent 的协作约定，遵循通用的 `AGENTS.md` 规范。多数 Agent
（Codex、Claude Code、Cursor、Gemini CLI 等）会自动读取层级中的 `AGENTS.md`；不自动加载的
Agent 请在会话开始时手动引用本文件。

在修改源码、CMake 装配、SDK/Schema 模板、测试或 CI/发布配置前，先阅读本文件。它补充项目文档，
不能覆盖更高优先级的平台指令或用户请求。

## 信息来源

- `README.md`：项目定位、核心能力、三层架构与快速接入说明。
- `CMakeLists.txt` 与 `cmake/`：模块装配、编译期品牌化、依赖复用、版本解析与模板同步脚本。
- `CMakePresets.json`：独立构建与测试受支持的预设入口（`windows-vs2022` / `windows-relwithdebinfo`）。
- `sdk/templates/ManagedSdk.cmake` 与 `schemas/templates/`：受管插件 SDK 与 JSON Schema 模板真源。
- `.github/workflows/windows.yml` 与 `tools/check_framework_hygiene.ps1`：CI 矩阵、冒烟门禁与仓库卫生检查。

`.build/`、`.temp/`、`.local/` 都是本机或生成状态，不能作为源码输入。不要修改生成的 CMake 文件、
生成头文件或构建产物来掩盖源码问题。

## 必经交付流程

1. 开始前执行 `git status --short --branch`，保留与当前任务无关的已修改和未跟踪文件。
2. 编辑前明确功能所属层级（`core/`、`engines/`、`sdk/`、`schemas/`、`cmake/`、`tests/`、`tools/`）
   与公开边界。以最小改动完成需求，不夹带无关重构或格式化。
3. 行为变化必须在所属层补充或更新验证。验证范围以实际改动和依赖关系为准：构建直接受影响的
   target，运行对应的 CTest 套件与 `pwsh -NoProfile -File tools/check_framework_hygiene.ps1`；
   仅在跨共享模块边界、修改构建图/公开 SDK 模板/Schema 模板/CI 发布流程，或用户明确要求时扩大到
   全量矩阵（`full-all-kits`、`subproject-smoke` 或下游产品仓联调）。
4. 完成前执行 `git diff --check`，检查暂存差异，并说明实际执行的验证或未执行原因。
5. `.local/` 保存本机私有输入，`.temp/` 保存一次性脚本、临时构建日志、探索性 fixture 与诊断产物；
   两者禁止暂存、提交或通过 `git add -f` 强制加入。正式离线集成测试放在受版本控制的 `tests/`。

提交不是每项修改的必需步骤。只有用户或任务流程明确要求提交时才创建 Git commit；需要提交时，
使用 Conventional Commit 风格，例如 `fix(hook): drain active frames before detach`、
`feat(ci): add subproject brand leak verification`。只暂存明确文件，禁止 `git add -A`；不要改写
他人的提交，也不要用 `reset --hard` 或强制 checkout 隐藏工作。

除非用户明确要求，不生成额外的审计记录、补丁副本、`.bak` 或回滚脚本；验证结果直接在任务回复中说明。

## 实现与测试纪律

- 正式测试放 `tests/`（仅测试公开契约与跨模块行为，不依赖真实游戏进程或外部网络），临时 fixture、
  实验脚本与 smoke 放 `.temp/` 且禁止提交。
- 禁止过度防御代码。只为已知合同、明确故障模型或可复现问题增加校验；同一事实在同一同步调用中
  不得反复验证，不得为纯假设竞态堆叠状态机、重试、缓存或分支。新增防御分支时，必须能说明它
  防止的具体故障、所属边界以及为何现有边界不能处理。
- 禁止构建自圆其说的测试。测试必须从公开合同、纯 C ABI 或独立观察到的行为出发，并能在实现错误时
  失败；不得复制实现算法、为测试专门开放生产路径，或用与实现相同的假设同时构造夹具和预期结果。
- 实现复杂度应与当前需求成比例。未经需求或证据支持，不提前实现兼容层、未来版本、恢复策略或
  极端场景框架；发现这些代码时应先删除或收敛，再继续叠加功能。

## 架构与品牌边界

`ABCFramework` 是游戏无关、编译期品牌化的共享底座，采用 `core/` → `engines/` → 下游产品仓三层
单向依赖。以下边界不可突破：

- **严禁耦合具体游戏或特定下游产品**：`core/` 必须保持 100% 游戏与引擎无关，不得包含 `engines/`
  头文件；整个仓库不得包含任何具体游戏的偏移、签名、逆向 Profile、绕过逻辑、私有插件或特定产品名称。
- **编译期品牌化与零指纹**：内部实现位于 `ABC_NAMESPACE_BEGIN` / `ABC_NAMESPACE_END` 中；品牌标识、
  服务 ID 与受保护字面量必须经 `brand_config.hpp`、`ABC_SERVICE_ID(...)` 与 `ABC_TEXT(...)` 处理。
  禁止在运行期可见字面量、默认服务前缀或公开符号中硬编码 `"ABCFramework"`、`"AbcTest"` 或任何下游品牌名。
- **手工映射零静态 TLS（强制）**：所有经 `abc_static_library` 及 `abc_tls_free_compile_options` 链接进
  手工映射 Core 的代码禁止裸 `thread_local`，也禁止会拉入 `_Init_thread_epoch` 的函数级动态初始化局部静态；
  线程本地状态一律使用 `core/base/include/abc/thread_local_value.hpp` 的 FLS 封装，新增静态库需确保不引入
  `.tls` 段且 TLS 目录为空。
- **生命周期与线程域隔离**：`core/runtime/` 负责 `RuntimeSession` 状态、停止传播、`ServiceGraph`
  反序回滚与 `RuntimeDispatchers` 线程域所有权；跨线程域工作必须经由 Dispatcher。`core/bootstrap/`
  与启动入口必须保持极薄，在 Loader Lock 外异步启动 Core。
- **多 Hook 链（HookV2）模型**：`core/hook/` 统一承载多 Hook 链、优先级排序、默认禁用防启动竞态、
  W^X 分离跳板池、原始字节透视与分级线程静默回收，禁止回退为单点覆写模型。
- **插件宿主与隔离边界**：`core/plugin/` 负责包发现、依赖解析、阴影加载、热重载、超时隔离（Quarantine）
  与 SPI 扩展点（`IPluginServiceExtension` / `IPluginModuleLoader`）。每个插件可见资源必须登记到
  `PluginScope` / `ResourceLedger`，回调不得超出其 generation lease。
- **渲染与 UI 边界**：`core/ui/` 与 `engines/render_*` 负责 Present/Resize/输入/IME/界面生命周期。
  Render 回调不得扫描插件包、加载 DLL、等待生命周期任务或执行同步文件/网络 I/O。所有 HLSL 着色器
  必须离线预编译为字节码数组，生产 Core 镜像不得引入 `d3dcompiler*.dll` 运行期导入。
- **引擎套件按需装配**：`engines/ue/`（`ue4`/`ue5` 共享底座）、`engines/ue4/`、`engines/ue5/`、`engines/unity/` 与 `engines/render*` 均通过 CMake 选项按需启用，
  未启用时不得引入对应依赖或破坏最小核心构建。

## SDK 与 Schema 模板（强制）

- `sdk/templates/` 是公开纯 C11 / C++20 插件 SDK 的唯一真源：DLL 边界仅允许纯 C ABI、定宽类型、
  opaque handle、清晰所有权以及 version / `struct_size` 检查；不得暴露 STL、异常、RTTI 对象、
  裸引擎对象、`ImGuiContext*` 或宿主内部头文件。
- `schemas/templates/` 是插件清单、Profile、仓储与 BuildProfile 的公共 JSON Schema 唯一真源。
- 增删 `sdk/templates/` 中的 `.in` 模板时必须同步更新 `sdk/templates/ManagedSdk.cmake`，并保证
  `tools/check_framework_hygiene.ps1` 与下游 `cmake/SyncBrandSdk.cmake` / `cmake/SyncBrandSchemas.cmake`
  零漂移校验全绿。

## 界面文案与本地化（强制）

- **克制的界面信息密度**：`core/ui/` 共享宿主界面禁止添加无意义的静态描述文本、重复标题或“正常运行”
  “正在等待”等占位提示；静态文本必须简短明确并直接帮助用户完成当前操作，诊断细节写入日志。
- **统一走本地化**：所有用户可见文本经 `core/i18n/` 与本地化服务获取，C++ 字符串字面量仅保留英文回退，
  禁止在 C++ 源码中硬编码中文用户可见文案（中文注释不受限制）。
- **禁止中文句号**：所有 i18n 文案（含默认目录与测试夹具）禁止使用中文句号 `。`（U+3002）。
- **占位符契约**：占位符仅允许 `{0}`..`{7}`，字面花括号写作 `{{` / `}}`，并与英文回退集合逐字一致。

## 构建、测试与版本发布约定

- 独立构建统一使用 `CMakePresets.json` 的 `windows-vs2022` 与 `windows-relwithdebinfo`，并配合
  `ctest --preset windows-relwithdebinfo` 运行离线集成测试；禁止在仓库根新建临时 `build/` 或按阶段命名的
  构建目录。
- `ABC_BUILD_TESTS` 在独立构建时默认 `ON`，作为子项目被 `add_subdirectory()` 引入时必须保持默认 `OFF`，
  不得污染下游产品仓的构建目标或发布产物。
- 修改构建脚本、依赖配置或 CI 工作流时，需确认 `headless-minimal`、`full-all-kits`（含
  `ABC_ENABLE_LITERAL_OBFUSCATION=ON`）以及 `subproject-smoke`（零 `.tls`、零品牌泄漏）均可正常通过。
- 版本号以 Git Tag（`vMAJOR.MINOR.PATCH`，支持预发布后缀）为唯一真源，由 `cmake/ABCFrameworkVersion.cmake`
  解析，不得引入手工维护的 `VERSION` 文件，也不得将框架版本号注入下游产品二进制。

## 冗余清理约定

清理冗余时：
删除必须有调用图或链接级证据，不能仅凭“看起来没用”移除公开 ABI 契约、向后兼容 accessor、schema getter、
Retry API 或测试验证路径；集中安全原语后，reparse、原子性、路径越界拦截、超时、rollback 与 quarantine
测试不得弱化；ABI `struct_size`/version 检查、`PluginScope` generation/lease/ledger、ABI/线程/回调最外层
`catch (...)`、Dispatcher 锁外销毁 callback 等属于有意设计，不得为缩减行数删除。

## 快速导航

| 目标 | 首先阅读 |
| --- | --- |
| 根装配、品牌化与零 TLS 规则 | `CMakeLists.txt`、`cmake/ABCFrameworkInfrastructure.cmake`、`core/base/` |
| Runtime 生命周期与线程域 | `core/runtime/runtime_session.cpp`、`core/runtime/service_graph.cpp`、`core/runtime/runtime_dispatchers.cpp` |
| 多 Hook 链与安全回收 | `core/hook/` |
| 插件宿主、隔离与仓储 | `core/plugin/`、`core/repository/` |
| 平台服务、本地化与诊断 | `core/platform/windows/`、`core/services/`、`core/i18n/`、`core/diagnostics/` |
| 共享界面、启动器与引导 | `core/ui/`、`core/launcher/`、`core/bootstrap/` |
| 渲染与引擎套件 | `engines/render/`、`engines/render_dx11/`、`engines/render_dx12/`、`engines/ue/`、`engines/ue4/`、`engines/ue5/`、`engines/unity/` |
| SDK / Schema 模板与同步 | `sdk/templates/`、`schemas/templates/`、`cmake/SyncBrandSdk.cmake`、`cmake/SyncBrandSchemas.cmake` |
| 集成测试、版本与 CI 门禁 | `tests/`、`cmake/ABCFrameworkVersion.cmake`、`tools/check_framework_hygiene.ps1`、`.github/workflows/windows.yml` |
