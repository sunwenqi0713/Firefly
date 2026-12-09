# ADR-0008: 构建与运行基础收口（数据端口、POSIX 信号、消费门禁）

- **状态**：Accepted
- **日期**：2026-12-02
- **决策者**：构建与运行时 owner
- **关联代码**：`src/backends/nng/net.h`、`src/backends/nng/transport.cc`、`src/core/transport.h`、`src/runtime/runtime.cc`、`scripts/{build.ps1,verify.sh,check_header_deps.sh,check_install.sh}`、`CMakeLists.txt`、`cmake/FireflyFindProtobuf.cmake`、`cmake/fireflyConfig.cmake.in`
- **取代**：—

## 背景

以 `b2f67c6` 为基线时，四项可独立验证的基础问题同时存在：

1. **Windows 头文件依赖跟踪不可信。** 中文语言包下 `cl.exe` 的 `/showIncludes`
   前缀是 `注意: 包含文件:`，Ninja 无法据此建立依赖记录，`ninja -t deps` 对
   实际包含项目头的对象报告 `#deps 0`；构建入口把 VS、vcpkg、ninja 路径写死
   在脚本与 `CMakePresets.json` 中，换机器即失效。
2. **数据端口靠猜。** Writer/Service 在 20000–60000 里随机试 20 次绑定，端口
   冲突表现为无可诊断的 `kTransport`，并行创建时失败率随负载上升。
3. **POSIX 信号处理器不满足异步信号安全。** 处理器直接调用
   `RequestShutdown()`：加锁、唤醒条件变量都不是信号安全操作，可能死锁。
4. **安装产物不完整。** 导出目标没有 `cxx_std_17`，消费者必须自己设标准；
   顶层只要 `protobuf CONFIG`，而发行版开发包常只提供 `FindProtobuf` 模块。

## 决策

决定把上述四点作为「构建与运行基础」一次性收口，每项都可独立回退：

1. **数据端口一律由操作系统分配。** 监听 `tcp://127.0.0.1:0`，用
   `NNG_OPT_URL` 回读实际端口，再从端口重建规范地址
   `tcp://127.0.0.1:PORT` 发布。保留既有「TCP 地址即不透明串」的发现契约，
   不改线协议；回读失败或端口不可解析时**关闭已打开的监听器**再返回失败。
2. **绑定失败必须可诊断。** `Publisher::Bind` / `RpcResponder::Bind` 增加
   `std::string* error` 出参，后端写入具体传输错误（含 NNG 错误码与文案），
   Core 把它拼进 `Result::message` 并记日志；成功时不得写 error。
3. **POSIX 信号只做通知。** 处理器仅向进程级非阻塞 self-pipe 写 1 字节；普通
   线程读出后调用 `RequestShutdown()`。管道只创建一次、写端永不关闭（避免
   fd 复用后误写），`Clear()` 停止消费线程但保留处理器，`Init()` 先丢弃休眠
   期旧通知再启动消费线程；线程或 `sigaction` 安装失败时 `Init()` 返回 false
   且不安装处理器，保留默认终止语义。
4. **构建事实以工具记录为准。** Windows 入口用 `vswhere` 定位工具链、直接注入
   `INCLUDE`/`LIB`/`PATH`（不调用 `vcvars64.bat`），并固定 `VSLANG=1033`；
   预设中的 vcpkg/ninja 改为环境变量驱动。依赖跟踪用
   `scripts/check_header_deps.sh` 验收：`ninja -t deps` 必须记录项目头，改
   mtime 必重编译，随后无改动构建无工作可做。
5. **消费契约由 target 接口承担。** 三个公开 target 各自
   `target_compile_features(... PUBLIC cxx_std_17)`；Protobuf 查找抽成
   `cmake/FireflyFindProtobuf.cmake`，顶层与包配置共用「CONFIG → MODULE，
   以 `protobuf::libprotobuf` 为唯一成功判据」。下游消费由
   `tests/downstream` + `scripts/check_install.sh` 验证
   `find_package` 与 `add_subdirectory`、默认聚合与 core target、
   `BUILD_TESTING=OFF` 不查 `protoc`、NNG OFF 不查 NNG。

## 后果

- **正面**：并行创建端点不再受随机端口冲突影响；创建失败能直接看到 NNG 原因；
  Ctrl+C/SIGTERM 在任何线程都能安全关停；换机器只需环境变量；消费者只靠
  `firefly::*` target 就能编译。
- **负面 / 成本**：`Bind` 内部接口签名变更（4 个实现 + 5 处测试替身同步修改），
  这是私有边界，不影响公开 API 与线协议；`check_install.sh` 会连带构建 4 个
  消费者工程，验收时间增加数分钟；Windows CI 需要固定 `VSLANG` 才能保住依赖
  跟踪，若上游 MSVC 改变输出语言策略需回来调整。
- **中性**：POSIX 信号在 `Clear()` 之后到达会被丢弃（记录为旧通知，下一次
  `Init()` 开始时清空），不再影响下一代运行时；Windows 仍是
  `SetConsoleCtrlHandler`，路径未变。
- **如何验证仍被遵守**：
  - `port_allocation_test`（并行创建、真实拨号、端口回收、失败细节、回读解析）；
  - `signal_shutdown_test`（POSIX 子进程 SIGINT/SIGTERM、重复信号、Clear 后重新 Init）；
  - `scripts/check_header_deps.sh`（`ninja -t deps` + mtime + 无工作构建）；
  - `scripts/check_install.sh` + `tests/downstream`（两种接入、C++17、protobuf 回退、BUILD_TESTING=OFF、NNG OFF）；
  - `.github/workflows/ci.yml` 的 Windows/Linux/系统包/sanitizer 作业。

## 备选方案

| 方案 | 未采纳原因 |
| --- | --- |
| 保留随机端口 + 更多重试次数 | 冲突概率只降低不消除，失败仍不可诊断，且并行创建会放大重试开销 |
| 用 `NNG_OPT_TCP_BOUND_PORT` 取端口 | 该选项与 TCP 传输绑定；`NNG_OPT_URL` 是传输无关的通用回读，也是 NNG 自身端口的验收方式 |
| 处理器里置 `std::atomic<bool>` 后直接返回，等待方轮询 | 等待方需要在条件变量上阻塞，轮询会改变 `WaitForShutdown()` 语义并引入延迟 |
| 处理器里调用 `sem_post` | 可移植性依赖具体实现，仍需额外线程兑现关停；self-pipe 在 POSIX 上无语义争议 |
| 继续用 `vcvars64.bat` | 受限 shell 会拦截其中的 `reg.exe`，脚本无法在自动化环境稳定运行 |
| 给消费者文档加「请自行设置 C++17」 | 违反「target 自描述」原则，安装产物无法自证可用 |

## 修订记录

| 日期 | 变更 | 原因 |
| --- | --- | --- |
| 2026-12-02 | 初稿 | 第一批构建与运行基础收口 |
