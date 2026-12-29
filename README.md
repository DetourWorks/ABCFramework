<div align="center">

# ABCFramework

**稳定、模块化、编译期品牌化的 Windows x64 游戏插件框架底座**

<p align="center">
  <a href="#-核心能力">核心能力</a> ·
  <a href="#-架构概览">架构概览</a> ·
  <a href="#-快速开始">快速开始</a> ·
  <a href="#-版本与质量保障">版本与保障</a> ·
  <a href="#-鸣谢">鸣谢</a>
</p>

<p align="center">
  <a href="https://github.com/DetourWorks/ABCFramework/actions/workflows/windows.yml"><img src="https://github.com/DetourWorks/ABCFramework/actions/workflows/windows.yml/badge.svg" alt="Windows CI" /></a>
  <a href="https://github.com/DetourWorks/ABCFramework/releases"><img src="https://img.shields.io/github/v/release/DetourWorks/ABCFramework?include_prereleases" alt="Release" /></a>
  <img src="https://img.shields.io/badge/platform-Windows%20x64-0078D6?logo=windows" alt="Platform" />
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus" alt="C++20" />
</p>

</div>

---

## ✨ 核心能力

- 🏷️ **编译期品牌化，零底座指纹**：以静态源码方式编入下游产品，在编译期完成品牌标识、命名空间与字面量替换，产物中不残留框架名称，也无运行时拼串开销。
- 🪝 **多 Hook 链引擎**：单物理锚点承载有序 Hook 链，支持优先级编排、默认禁用防启动竞态、原始字节透视、IAT / 影子虚表与分级安全回收。
- 🧩 **高隔离插件宿主**：内置插件发现、依赖解析、热重载、资源账本自动回收与异常隔离，并通过纯 C ABI 模板为下游产品生成原生、无感的插件 SDK。
- 🪟 **共享游戏内管理界面**：开箱即用的游戏内插件管理、插件市场、设置与公告、多语言与毛玻璃主题面板，产品只需按需挂载自有业务页。
- 🎨 **DX11 / DX12 嵌入渲染**：统一输入、IME、资源上传与离屏/嵌入渲染管线；所有着色器离线预编译，生产镜像零运行期编译器依赖。
- ⚙️ **按需装配引擎套件**：内置 UE5 与 Unity / IL2CPP 公共能力套件，新产品无需重复造轮子，仅编写极薄的游戏适配层与 Profile 即可落地。

---

## 🏗️ 架构概览

`ABCFramework` 采用清晰的三层解耦设计：通用底座完全游戏无关，渲染与引擎套件按需开启，下游产品仓只需关注自身业务与游戏适配。

```mermaid
flowchart LR
    L1["Layer 1 · Core 通用底座<br/>Runtime · Hook 链 · 插件宿主 · 服务 · 界面 · 启动器"]
    L2["Layer 2 · Engine Kits 引擎套件<br/>DX11 / DX12 渲染 · UE5 套件 · Unity / IL2CPP 套件"]
    L3["Layer 3 · 下游产品仓<br/>品牌配置 · 游戏适配器 · Profile · 插件生态"]

    L1 --> L2 --> L3
    L1 -. 按需仅用核心层 .-> L3
```

| 层级 | 包含能力 | 特点 |
| --- | --- | --- |
| **Core 通用底座** | 生命周期与线程调度、多 Hook 链、插件宿主与热重载、内存与签名扫描、存储/日志/多语言、插件市场、游戏内管理界面、双模式手工映射启动器 | 100% 游戏与引擎无关，满足手工映射零静态 TLS 约束 |
| **Engine Kits 套件** | DX11 / DX12 嵌入渲染与离线着色器、UE5 反射/资产/网络/Pak 运行时、Unity / IL2CPP 元数据与方法槽位 Hook | 全部通过 CMake 开关按需链接，不引入未使用依赖 |
| **SDK 与 Schema 模板** | 唯一真源纯 C11 / C++20 SDK 与 JSON Schema 模板 | 自动渲染为各产品原生头文件与校验规则，外部插件作者完全无感 |

<details>
<summary>查看仓库顶层目录</summary>

```text
ABCFramework/
├── core/        # 通用核心底座（Runtime、Hook、插件宿主、服务、UI、启动器与引导）
├── engines/     # 按需引擎与渲染套件（DX11 / DX12、UE5、Unity / IL2CPP）
├── sdk/         # 唯一真源 C11 / C++20 插件 SDK 模板
├── schemas/     # 插件清单、Profile 与仓储 JSON Schema 模板
├── tests/       # 离线 CTest 集成测试套件与示例插件
├── cmake/       # 装配、依赖管理、版本解析与模板同步脚本
└── tools/       # 仓库检查与协作工具脚本
```

</details>

---

## 🚀 快速开始

> 环境要求：Windows x64 · Visual Studio 2022（MSVC）· CMake 3.22+

### 独立构建与自检

```powershell
cmake --preset windows-vs2022
cmake --build --preset windows-relwithdebinfo
ctest --preset windows-relwithdebinfo
```

默认以无头核心模式构建并运行基础集成测试；如需一并构建管理界面、DX11/DX12 渲染与 UE5/Unity 套件，可按需开启对应开关（`ABC_UI_BUILD_SHELL`、`ABC_BUILD_RENDER`、`ABC_ENGINE_ENABLE_UE5`、`ABC_ENGINE_ENABLE_UNITY`）。

### 作为产品底座接入

将 `ABCFramework` 作为 Git Submodule 放入产品仓，提供产品品牌与特性配置后通过 `add_subdirectory()` 静态编入即可：

```cmake
set(ABC_BRAND_PASCAL MyPlatform)
set(ABC_BRAND_UPPER  MYPLATFORM)
set(ABC_BRAND_LOWER  myplatform)
set(ABC_IMPL_NS      myplatform_fw)
set(ABC_GAME_ID      mygame)

add_subdirectory(third_party/ABCFramework)
```

以子项目接入时，底座测试目标默认关闭，不会污染产品构建产物。

---

## ❤️ 鸣谢

`ABCFramework` 站在以下优秀开源项目与设计实践的肩膀上：

- [Dear ImGui](https://github.com/ocornut/imgui) — 内嵌图形界面
- [MinHook](https://github.com/TsudaKageyu/minhook) — 内联函数 Hook 与 HDE64 指令解码
- [nlohmann/json](https://github.com/nlohmann/json) & [json-schema-validator](https://github.com/pboettch/json-schema-validator) — JSON 与 Schema 校验
- [BLAKE3](https://github.com/BLAKE3-team/BLAKE3) & [miniz](https://github.com/richgel999/miniz) — 内容指纹与压缩包解析
- [libarchive](https://github.com/libarchive/libarchive)、[XZ Utils](https://github.com/tukaani-project/xz) & [zlib](https://zlib.net/) — 启动器归档解压（按需启用）
- [Dalamud](https://github.com/goatcorp/Dalamud) — 多 Hook 链、原始字节透视与插件托管设计参考
