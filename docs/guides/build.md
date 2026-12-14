# 构建与验证

依赖安装、CMake target 拓扑、开关语义与验证入口。行为约束见 [../architecture/contracts.md](../architecture/contracts.md)，测试细节见 [testing.md](testing.md)，本轮决策见 [ADR-0008](../decisions/0008-build-runtime-baseline-batch1.md)。

## 1. 前置

| 依赖 | 版本 / 说明 |
| --- | --- |
| 编译器 | 支持 C++17（MSVC 2022、GCC 9+、Clang 10+） |
| CMake | ≥ 3.21（`CMakePresets.json` 的 `cmakeMinimumRequired` 为 3.21） |
| Protobuf | 含 `protoc`。优先按 CONFIG（`protobuf::libprotobuf`）查找，缺目标时回退 `FindProtobuf` 模块；CMake 找不到时用 `-DPROTOC_EXE=/path/to/protoc` 指定 |
| NNG | 仅 `FIREFLY_WITH_NNG=ON` 时需要；仅按 CONFIG 查找 |
| Python 3 | 仅跨进程测试与文档检查需要，只用标准库 |
| vcpkg | 可选，用于自动获取 protobuf/nng（manifest 在 `vcpkg.json`）。位置通过 `VCPKG_ROOT` 指定 |
| Ninja | 默认生成器；位置不再写死在预设里，取 PATH 或 vcpkg 下载的工具 |

`CMakePresets.json` 只保留**环境变量驱动**的路径：

| 变量 | 用途 | 默认来源 |
| --- | --- | --- |
| `VCPKG_ROOT` | `CMAKE_TOOLCHAIN_FILE` 前缀 | `scripts/build.ps1` 探测 `D:\vcpkg`、`C:\vcpkg`、`%USERPROFILE%\vcpkg` |
| `VCPKG_TRIPLET` | 安装 triplet | `scripts/build.ps1` 设为 `x64-windows` |
| `VSLANG` | MSVC 输出语言，固定 `1033` | 预设 `environment` 与 `verify.sh` 都设置 |

## 2. 常用命令

```bash
# 默认（NNG，Debug）：先导出 VCPKG_ROOT / VCPKG_TRIPLET
cmake --preset default
cmake --build --preset default
ctest --preset default

# 无 NNG（内存后端）
cmake -S . -B build-mem -G Ninja -DCMAKE_BUILD_TYPE=Debug -DFIREFLY_WITH_NNG=OFF
cmake --build build-mem --parallel
ctest --test-dir build-mem --output-on-failure
```

Windows 入口统一为 `scripts/build.ps1`（`vswhere` 定位 VS、直接注入 `INCLUDE`/`LIB`/`PATH`、固定 `VSLANG=1033`）：

```powershell
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Action all      # 配置 + 构建 + 测试
powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Action deps     # 构建 + 头文件依赖探针
```

本机已验证的等价手工环境（受限 shell 拦 `vcvars64.bat` 时使用）：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=x64-windows -DFIREFLY_WITH_NNG=ON
```

## 3. target 拓扑

| target | 类型 | 内容 |
| --- | --- | --- |
| `firefly_core_objects` | OBJECT | 四 Core、`node.cc`、`endpoint_id.cc`、`log.cc`、`src/runtime/*.cc`。**不含** `<nng/...>`，不引用 NNG 符号 |
| `firefly_memory_role_objects` | OBJECT | `src/backends/memory/{transport,registry}.cc` |
| `firefly_memory_injection_objects` | OBJECT | `src/backends/memory/injection.cc` |
| `firefly_nng_role_objects` | OBJECT（仅 ON） | `src/backends/nng/{transport,registry}.cc` |
| `firefly_nng_injection_objects` | OBJECT（仅 ON） | `src/backends/nng/injection.cc` |
| `firefly_core` | STATIC | Core object + 内存角色 + 内存注入；**无 NNG**，可独立检查 |
| `firefly_nng` | STATIC（仅 ON） | NNG 角色 + NNG 注入 |
| `firefly` / `firefly::firefly` | STATIC | Core object + **一个**后端的角色与注入 object |

设计原因：注入符号每个后端各一份、最终链接只能出现一份；角色 object 需要被同一测试进程显式链接多次，以便共享契约测试同时构造内存与 NNG 实例。聚合库直接复用 object，避免同一静态库被归档两次导致符号冲突。

`configure_firefly_object(target)` 为 object 目标设置**私有** include 根（`include/`、`src/`）与编译选项；聚合库取哪套对象由 `FIREFLY_BACKEND_OBJECTS` 决定。

对外边界只有 `include/`：`firefly`、`firefly_core`、`firefly_nng` 的 `INTERFACE_INCLUDE_DIRECTORIES` 不含 `src/`，消费者无法包含 `core/*.h`、`backends/*`。需要内部头的测试与辅助程序显式链接 `firefly_internal`（`use_firefly_internal(<target>)`），这是测试特权。配置阶段有断言守着这条边界：把 `src/` 加回 PUBLIC 会直接配置失败。

三个公开 target 都 `target_compile_features(... PUBLIC cxx_std_17)`：消费者只链接 target 即可获得 C++17，无需自己 `set(CMAKE_CXX_STANDARD 17)`。MSVC 下它们还向消费者传播 `/utf-8`：公共头含中文注释，缺这一项时中文代码页（936）会把 UTF-8 字节当成本地编码解析。

## 4. 开关语义

| 开关 | 默认 | ON | OFF |
| --- | --- | --- | --- |
| `FIREFLY_WITH_NNG` | `ON` | `find_package(nng CONFIG REQUIRED)`，构建 `firefly_nng*`，默认注入 NNG | **不调用** `find_package(nng)`；默认注入内存后端；跳过直接依赖 NNG 的测试与示例 |
| `BUILD_TESTING` | `ON` | 生成测试、契约用例与三个示例（示例复用 `tests/support` 的 proto） | **不查找 `protoc`**，不生成 `test_messages`、测试与示例，只产出 `firefly` / `firefly_core` / `firefly_nng` 三个库 |
| `FIREFLY_BUILD_BENCHMARKS` | `OFF` | 生成 `firefly_bench_*` 与独立的 `bench_messages`；开启时会查找 `protoc`。`BUILD_TESTING` 同时开启时注册 `bench_smoke` | 不生成任何基准目标，也不查找 `protoc`（除非 `BUILD_TESTING=ON`）。详见 [benchmarks.md](benchmarks.md) |

配置日志必须出现对应一行，这是排查「链接到了预期后端之外的东西」的第一判据：

- ON：`Firefly: NNG backend ENABLED`
- OFF：`Firefly: NNG backend DISABLED (in-memory backend selected)`

## 5. 后端注入入口

`src/core/interfaces.h` 声明、每个后端各实现一次，最终链接只出现一份：

| 函数 | 职责 |
| --- | --- |
| `ConfigureDiscovery(const DiscoveryConfig&)` | 首次 `Init` 前设置发现地址；空串保留当前值 |
| `BootstrapDefaultInjection()` | `Init()` 调用一次，组装默认工厂与 Registry |
| `ResetDefaultInjection()` | `Clear()` 调用，清空默认 ctx 并 `registry->Clear()` |
| `DefaultInjection()` | 懒组装兜底 |
| `ResolveInjection(ctx)` | 只补齐空字段，**不做后端选择** |
| `DefaultEndpointFactory()` / `DefaultRegistry()` | 返回本后端的工厂与注册中心 |

后端还导出 `Make<Nng|Memory>EndpointFactory()` / `Make<Nng|Memory>Registry()`，供 `src/core/backend_access.h` 的显式构造使用；测试据此在同一进程内构造两个后端，不依赖 `Default*` 的选择。

## 6. 数据端口的地址来源

Writer 与 Service 绑定 `tcp://127.0.0.1:0`，由操作系统分配端口，再用
`NNG_OPT_URL` 回读实际端口，重建规范地址 `tcp://127.0.0.1:PORT` 发布到发现层。
消费者只把地址当不透明串使用，因此发布/查询/拨号契约不变。

绑定失败时 `Publisher::Bind` / `RpcResponder::Bind` 的 `error` 出参携带具体
NNG 错误（`nng_listen` 或 `NNG_OPT_URL` 回读步骤与错误码），创建路径把它拼进
`Result::message`；回读不可解析时先关闭监听器再返回失败，不把 `:0` 发布出去。

### 6.1 通信域与发现地址

上一节是数据端口；这里讲**发现端口**（控制面）。域只改变发现中心的地址，
不改变数据端点——数据端点始终绑定回环 `:0`。

`Runtime::Create(RuntimeOptions)` 与默认门面 `firefly::Init()` 走同一套解析
（`src/core/domain.cc`）：

| 输入 | 解析结果 | 说明 |
| --- | --- | --- |
| `domain` 空、地址空 | `tcp://127.0.0.1:37221` / `:37222` | 默认域 |
| `domain` 空、地址显式 | 用显式地址 | 各项**独立**覆盖 |
| `domain` 空、只设环境变量 | 用 `FIREFLY_DISCOVERY_REP_URL` / `..._PUB_URL` | 环境变量仅作用于默认域 |
| `domain` 命名、地址空 | `37600 + 2*slot + (PUB?1:0)` | `slot = FNV1a64(name) % 400`，即 37600–38399，REP 取偶、PUB 取奇 |
| `domain` 命名、地址成对 | 用显式地址 | 仍校验域身份与 REP/PUB 不同址 |
| `domain` 命名、只给一个地址 | `kInvalidConfig` | 会让两个域共用另一半通道，直接拒绝 |

所以优先级是 **显式地址 > 命名域派生 > 默认域默认值**。环境变量只参与第二、
三行；显式 `Runtime` 实例不读环境变量。

约束与失败点：

- 域名 1–64 个可打印 ASCII（`0x21`–`0x7e`，不含空格），否则 `kInvalidConfig`。
  域是隔离标识，**不是安全边界**：同机任何进程都能加入同名域。
- 默认域与命名域的 REP、PUB 都不得同址。
- 默认门面与显式实例可以并存，各自关停互不影响；要隔离就换域名（见
  [runtime.h](../../include/firefly/runtime.h)）。
- **端口冲突的报错不在 `Runtime::Create`**：`IRegistry::Start()` 是懒启动，
  首次 `Register`/`Watch`/`Has` 才真正占端口。因此两个域映射到同一对端口时，
  失败出现在第一个端点创建处，`code` 为 `kInvalidConfig` 并带归属域名。
  看到 `kTransport` 且伴随绑不上端口，先确认是不是冲突被折叠成了传输错误。

同机多域的最小用法：

```cpp
firefly::RuntimeOptions opts;
opts.domain = "team-a";                     // 空串 = 默认域
auto rt = firefly::Runtime::Create(opts);   // 想指定端口就同时给 rep/pub
auto node = rt.value->CreateNode("worker"); // Result 上取 value，再取成员
// ... 在本实例内建端点、收发 ...
rt.value->Shutdown();                       // 只关这个实例
```

域声明行的线格式见 [wire-protocol.md](../architecture/wire-protocol.md)，实例
状态与关停语义见 [contracts.md](../architecture/contracts.md)。

## 7. 测试分组

| 分组 | 何时构建 | 内容 |
| --- | --- | --- |
| `core-tests` | 两种开关 | 不直接依赖 NNG 的测试；OFF 时默认注入为内存 |
| `nng-tests` | 仅 ON | `discovery_test`、`port_allocation_test`、`interop_helper`、共享契约的 NNG 实例 |
| `posix-signals` | 仅 POSIX | `signal_shutdown_test`：子进程收 SIGINT/SIGTERM、重复信号、`Clear()` 后重新 `Init()`、信号级联到显式实例、排空预算兜底 |
| `shared-backend-contract` | 内存实例始终；NNG 实例仅 ON | 同一份 `tests/contract/backend_contract_test.cpp` 两实例 |
| `cross-process` | 仅 ON | 9 个两进程 CTest：端口对 37501–37514 与 37523–37528，`*_READY` 启动屏障，计数由 `scripts/verify.sh` 从 CTest 注册表读取 |

`-DBUILD_TESTING=OFF` 时以上分组全部不生成，`ctest` 显示 `Total Tests: 0`。

细节与运行方式见 [testing.md](testing.md)。

## 8. Windows 头文件依赖跟踪

中文语言包下 `cl.exe` 的 `/showIncludes` 前缀是 `注意: 包含文件:`，Ninja 因此
建不成立依赖记录。`scripts/build.ps1`、`scripts/verify.sh` 与
`CMakePresets.json` 统一设置 `VSLANG=1033`，让前缀回到 `Note: including file:`。

验收不看配置日志，看工具记录：

```bash
bash scripts/check_header_deps.sh build
```

1. `ninja -t deps <writer_core.cc.obj>` 必须列出 `include/firefly/common/types.h`，
   且 `#deps` 大于 0；
2. 只 `touch` 该头文件，目标文件 mtime 必须变化（即真的重编译）；
3. 紧接着再跑构建，必须输出 `no work to do`。

CI 的 Windows 作业在构建后、测试前重复执行该探针。

## 9. 一条命令验收

```bash
bash scripts/verify.sh
```

脚本在干净检出上依次跑六条路径，任一阶段失败即非 0：

1. **默认 ON**：vcpkg 配置（日志 `NNG backend ENABLED`）+ 构建 + 全量 `ctest -j6`。
2. **跨进程确认**：从全量日志核对全部 `cross_*` 通过，不重复启动进程。
3. **头文件依赖探针**：`scripts/check_header_deps.sh`（见 §8）。
4. **无 NNG 独立前缀**：从 `vcpkg_installed` 只复制非 NNG 内容到独立前缀（不删除任何东西），断言前缀中无 `*nng*` 头/库/包配置。
5. **OFF（内存）**：不使用 vcpkg 工具链，配置日志确认 `NNG backend DISABLED`，构建 + 全量 `ctest`。
6. **安装与下游消费**：`scripts/check_install.sh`（见 §11）。

日志位置：`build/configure-on.log`、`build/ctest-on.log`、`build-no-nng/configure-off.log`。

| 变量 / 选项 | 默认 | 用途 |
| --- | --- | --- |
| `VCPKG_ROOT` | `D:/vcpkg` | vcpkg toolchain 与 ninja 位置 |
| `VCPKG_TRIPLET` | `x64-windows` | 安装的 triplet |
| `MSVC_TOOLS` | `vswhere` 推导的最新版本 | `VC/Tools/MSVC/<版本>` 目录 |
| `WINSDK_ROOT` / `WINSDK_VER` | 本机版本（`Include` 下最新） | Windows SDK 目录与版本 |
| `NINJA` | vcpkg 下载的最新 ninja | `CMAKE_MAKE_PROGRAM` |
| `JOBS` | `6` | 构建与 `ctest` 并行度 |
| `FIREFLY_SKIP_MSVC_ENV=1` | 未设置 | 已在 VS 开发环境中时跳过环境注入 |
| `FIREFLY_DEPS_DIR` | `build-no-nng/deps` | 在全新目录验证「从零构造前缀」 |
| `--skip-on` / `--skip-off` / `--skip-interop` / `--skip-deps` / `--skip-install` | 未设置 | 单跑某条路径 |

脚本直接注入 MSVC `INCLUDE` / `LIB` / `PATH`，不调用 `vcvars64.bat`（受限 shell 中该脚本会触发 `reg.exe` 拦截），并设置 `VSLANG=1033`。

## 10. 构建自检

改动构建或公共头后，逐条确认：

- [ ] 默认 `firefly::firefly` 存在，内部为 Core object + 一个后端；对外链接接口未变。
- [ ] `firefly_core` 不链接 NNG、`no_leak_check` 通过。
- [ ] OFF 跳过 `find_package(nng)`，配置日志为 `DISABLED`。
- [ ] 无 NNG 环境完成配置、构建、链接与测试（独立前缀中无 `*nng*`）。
- [ ] 同一套上层调用在 NNG / 内存两种组装下通过同一套契约测试。
- [ ] `ctest -j6` 连续两轮稳定；三个示例（`firefly_pubsub_example`、`firefly_rpc_example`、`firefly_runtime_example`）退出码 0。
- [ ] 公共 API 签名、FFRP 帧、发现文本协议、payload 格式均未变。
- [ ] `-DBUILD_TESTING=OFF` 的配置不查找 `protoc`，`ctest -N` 为 0 个用例。
- [ ] `cmake --install` 产出头、三个库与包配置，独立工程 `find_package(firefly CONFIG)` 能构建并运行（`scripts/check_install.sh`）。
- [ ] Windows 上 `scripts/check_header_deps.sh` 通过（`ninja -t deps` 记录项目头）。

测试抖动与环境限制见 [../architecture/known-gaps.md](../architecture/known-gaps.md) §三。

## 11. 集成与安装

两种接入方式共用同一份消费者代码，target 名一致；门禁工程在 `tests/downstream`：

| 方式 | 用法 | 说明 |
| --- | --- | --- |
| `add_subdirectory` | `set(BUILD_TESTING OFF)` 后 `add_subdirectory(Firefly)`，链接 `firefly::firefly` | 不要求 `protoc`；`firefly_internal` 只对测试可见 |
| `find_package` | `cmake --install build --prefix <prefix>`，再 `find_package(firefly CONFIG REQUIRED)` | 安装头、`lib/firefly{,_core,_nng}.lib` 与 `lib/cmake/firefly/` 包配置 |

```cmake
find_package(firefly CONFIG REQUIRED)
target_link_libraries(app PRIVATE firefly::firefly)   # 默认后端
# target_link_libraries(app PRIVATE firefly::core)    # 只含内存后端，从不依赖 NNG
```

包配置会 `find_dependency(Threads)`，并按与顶层相同的规则查找 Protobuf：先
CONFIG，缺 `protobuf::libprotobuf` 时回退 MODULE（发行版开发包）；NNG ON 时再
`find_dependency(nng CONFIG)`。消费方需自备这些依赖（vcpkg 工具链或系统包）。

`scripts/check_install.sh` 覆盖：ON 安装后 `find_package` 消费 `firefly::firefly`
与 `firefly::core`；`add_subdirectory` + `BUILD_TESTING=OFF`（断言未查 `protoc`、
未注册测试）；OFF 安装在只有非 NNG 依赖前缀的环境中消费（`-DCMAKE_DISABLE_FIND_PACKAGE_nng=TRUE`）。
两种接入都断言目标接口带 `cxx_std_17`。

**不要同时链接 `firefly::firefly` 与 `firefly::core`**：两者都包含 Core object，会重复定义符号；同理不要同时链接 `firefly::firefly` 与 `firefly::nng`。

## 12. CI 矩阵

`.github/workflows/ci.yml` 与文档门禁（`.github/workflows/docs.yml`）并行：

| 作业 | 内容 | 是否阻断 |
| --- | --- | --- |
| `windows-msvc` | MSVC + vcpkg：ON 配置/构建、依赖探针、全量测试、OFF 构建/测试、安装消费 | 是 |
| `linux-vcpkg` | Linux + vcpkg：ON/OFF 构建与测试、安装消费 | 是 |
| `linux-system` | 只有 `libprotobuf-dev` + `libnng-dev`：验证 CONFIG → MODULE 回退与系统 NNG 包 | 是 |
| `linux-sanitizers` | ASan + UBSan，内存后端全量 | 是 |
| `linux-tsan` | TSan，内存后端全量（OFF 构建注册的全部用例） | 是 |

失败时保留 `ctest-*.log`、`configure-*.log` 与跨进程输出为构建产物。两个
sanitizer 作业的判定是**退出码 + 日志扫描**（`scripts/check_sanitizer_log.sh`）：
`halt_on_error=1` 让第一条报告就中止用例，日志扫描兜住「子进程崩溃被驱动忽略」
这类退出码不可靠的情况。抑制项与 `continue-on-error` 都不作为变绿手段——真出现
依赖级噪声时，先给出本项目的复现与依赖版本，再登记到
[known-gaps.md](../architecture/known-gaps.md)，判定口径见
[testing.md](testing.md) §8。

## 13. API 文档生成

```bash
doxygen Doxyfile          # 输出到 docs/api/，不入版本控制
```

`Doxyfile` 只扫描 `include/firefly`，`WARN_AS_ERROR=YES`：文档告警即失败，本地跑一次就能看到第一条问题。CI 侧为了不必一轮一条地修，会先关掉「立即中止」跑完整轮，把全部告警逐条打成注记再整体失败；判定标准不变。注释规范见 [documentation.md](documentation.md) 第三步。门禁镜像固定在 Ubuntu 24.04（Doxygen 1.9.x 基线），版本漂移会先于文档生成失败。

门禁只依赖 doxygen 本身，不需要 Graphviz：`Doxyfile` 显式写了 `HAVE_DOT=NO`。这一项不能省——官方 1.9.8 的默认是 `NO`，Ubuntu 24.04 的 doxygen 包却按 `YES` 走，同一个配置文件在本地与门禁上行为不同；后者没装 `dot` 时，每个类图都会报 `Problems running dot: exit code=127`，被当成文档告警让门禁失败。代价是不生成 dot 渲染的继承/协作图，HTML 的分类与索引不受影响。要恢复类图，需在本地与门禁两侧都安装 graphviz，再把这一项改成 `YES`。
