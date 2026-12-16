# 测试与验证

测试分组、运行入口与新增测试的规则。**契约与测试用例的对应关系只在 [../architecture/contracts.md](../architecture/contracts.md) 附录 A 维护**，本文不复述。

## 1. 目录与职责

| 路径 | 内容 |
| --- | --- |
| `tests/contract/` | 行为契约。`backend_contract_test.cpp` 是唯一跨后端共享的契约测试；`concurrency_contract_test`（生命周期/RPC 队列）、`registry_contract_test`（发现记录模型与诊断计数）、`follower_reconcile_test`（Follower 对账删除/查询失败/广播字段转义/发现预算）、`domain_isolation_test`（同名域地址约束、记录隔离、端点级数据面隔离）、`rpc_timing_test`（排队到期/提交点取消/关停唤醒，可控替身固定时序）、`message_size_test`（双后端尺寸上限）、`receive_limit_test`（NNG 传输层接收硬上限）、`fake_transport_test`（角色状态映射与接收侧尺寸守卫）、`creation_failure_test`、`endpoint_lifecycle_test`（DeleteXxx 与 Node 所有权）、`callback_contract_test`（回调异常日志与回调/Observe 互斥） |
| `tests/integration/` | 端到端与跨进程。`e2e_test`、`reader_test`、`client_test`、`discovery_test`、`port_allocation_test`（操作系统分配端口）、`rpc_reconnect_test`（真实 NNG 的重连、一次投递与服务重建恢复）、`signal_shutdown_test`（POSIX 信号，仅 POSIX 构建）、`interop_helper.cpp` + `run_interop_pair.py` / `run_failover.py` / `run_resync.py` / `run_reclaim.py`（跨进程互测与主从故障转移/重同步/连接回收编排） |
| `tests/downstream/` | 安装/集成门禁的消费者工程（不是 CTest 用例），由 `scripts/check_install.sh` 驱动 |
| `tests/support/` | `test_messages.proto` 等共享消息定义 |
| `tests/`（根） | 单点语义：`error_code`、`write_status`、`message_traits`、`callback_context`、`stats`、`shutdown`、`runtime_shutdown`（实例级关停与有界排空）、`clear_wait`、`duplicate`、`empty_message`、`request_cancel`、`rpc_error`、`deprecated_compat`、`header_check`、`lifecycle_regression` |

约定：**文件名不用批次号、阶段号**；新增测试按语义命名（`<主题>_test.cpp`）。落位规则：根目录只放单点类型/工具语义测试（错误码、traits、日志、统计口径等不驱动多组件时序的用例）；涉及端点生命周期、回调/派发、跨组件行为与并发时序的放 `tests/contract/`；起真实进程、端到端与跨进程的放 `tests/integration/`。

## 2. 运行

```bash
# 全量
ctest --preset default

# 并行（CI 与验收口径）
ctest --test-dir build -j6 --output-on-failure

# 只跑某个用例或某组
ctest --test-dir build -R '^backend_contract'
ctest --test-dir build -R '^cross_'
```

- 无 NNG 构建：`ctest --test-dir build-mem --output-on-failure`。
- 契约用例失败时以 `*_FAILED at line N` 定位；`--output-on-failure` 必加。
- 涉及发现端口的用例带 `RESOURCE_LOCK firefly_registry_port`，不要在 `-j` 并行时移除该属性。
- Linux 上并行跑 NNG 用例前先收紧临时端口范围：`sudo sysctl -w net.ipv4.ip_local_port_range="49152 65535"`（CI 的 Linux 作业已做）。发行版默认 32768–60999 与测试固定端口（全部低于 38400）重叠，并行用例的出站连接可能恰好占住某个测试端口，表现为监听时 `Address in use`，或注册中心回落 follower 后 `Connection refused` / `is held but nobody answers`。

## 3. 分组语义

| 分组 | 何时构建 | 说明 |
| --- | --- | --- |
| `core-tests` | 两种开关 | 不直接依赖 NNG；OFF 时默认注入为内存后端 |
| `nng-tests` | 仅 ON | `discovery_test`、`port_allocation_test`、`interop_helper`、共享契约的 NNG 实例 |
| `posix-signals` | 仅 POSIX | `signal_shutdown_test`：子进程 SIGINT/SIGTERM、重复信号、`Clear()` 后重新 `Init()`、信号级联到显式实例、排空预算兜底 |
| `shared-backend-contract` | 内存实例始终；NNG 实例仅 ON | `backend_contract_memory` / `backend_contract_nng` 两份实例 |
| `cross-process` | 仅 ON | 9 个两进程用例（含 `cross_domain_pair` / `cross_domain_clash`） |

`registry_contract_test` 两种开关都构建，NNG 相关部分用 `FIREFLY_WITH_NNG` 条件编译。

## 4. 共享契约测试的机制

`tests/contract/backend_contract_test.cpp` 是**一份源码两个实例**：`argv[1]` 选择后端，通过 `backend_access.h` 的 `Make<Nng|Memory>EndpointFactory()` / `Make<Nng|Memory>Registry()` 显式构造，不依赖 `Default*` 的后端选择。

**新增后端时不许复制这个文件**，只加一个后端分支并在 CMake 注册新实例（见 [adding-backend.md](adding-backend.md)）。复制会让两份断言逐渐分叉，而分叉的契约等于没有契约。

## 5. 环境相关的两组回归

| 用例 | 触发条件 | 断言 |
| --- | --- | --- |
| `port_allocation_test` | 仅 NNG 后端 | 并行创建 4 Writer + 3 Service 后，发现层地址都是 `tcp://127.0.0.1:PORT`；Reader/Client 真实拨号成功；释放端点后同一地址可重新监听；`Bind` 失败时 `error` 非空，回读解析拒绝 0 端口与不可解析串 |
| `signal_shutdown_test` | 仅 POSIX | 子进程进入等待后收 SIGINT/SIGTERM，`WaitForShutdownFor()` 在有限时间内返回 true；重复信号不终止进程；`Clear()` 后重新 `Init()` 能再次等待关停；信号级联到同进程内的显式实例（它必须到 `kStopped`、端点拒绝写入、实例拒绝新建）；handler 卡住时等待在排空预算附近返回，不陪它耗到底 |

两者都带 `RESOURCE_LOCK firefly_registry_port`：`port_allocation_test` 会启动发现主实例，
`signal_shutdown_test` 会 `fork` 子进程，避免与其它发现端口用例互相干扰。

`signal_shutdown_test` 在 Windows 上不构建：没有可移植的「向子进程发送 Ctrl+C」路径，
Windows 仍由 `shutdown_test` 覆盖 API 语义，控制台事件由 `SetConsoleCtrlHandler` 处理。

## 6. 跨进程互测

`tests/integration/run_interop_pair.py` 用标准库启动两个进程，以 stderr 的 `*_READY` 标记作为启动屏障：

| 用例 | 方向 | 端口对 |
| --- | --- | --- |
| `cross_pubsub_legacy_to_new` | 旧发布 → 新订阅 | 37501 / 37502 |
| `cross_pubsub_new_to_legacy` | 新发布 → 旧订阅 | 37503 / 37504 |
| `cross_rpc_legacy_to_new` | 旧应答 → 新请求 | 37505 / 37506 |
| `cross_rpc_new_to_legacy` | 新应答 → 旧请求 | 37507 / 37508 |
| `cross_registry_legacy_follower_new_primary` | 旧 Follower → 新主实例 | 37509 / 37510 |
| `cross_registry_new_follower_legacy_primary` | 新 Follower → 旧主实例 | 37511 / 37512 |
| `cross_pubsub_writer_first_reader_late` | 先起 Writer、后起 Reader | 37513 / 37514 |
| `cross_registry_failover` | 强杀主实例，从实例接任 | 37515 / 37516 |
| `cross_registry_failover_race` | 两个从实例同时竞选，只允许一个当选 | 37517 / 37518 |
| `cross_registry_failover_resync` | 新主实例是另一个进程（空表），从实例重同步 | 37519 / 37520 |
| `cross_registry_reclaim` | 登记方被强杀，主实例按连接归属回收记录 | 37521 / 37522 |
| `cross_domain_pair` | 两个命名域跨进程同通道名，互不发现 | 37523 / 37524（A 域）、37525 / 37526（B 域） |
| `cross_domain_clash` | 两个域被指到同一对端口：后到者 `kInvalidConfig`，先到者不受影响 | 37527 / 37528（两侧共用） |

后四条不是两进程对，由 `tests/integration/run_failover.py`（`followers` 参数控制从实例个数）、`run_resync.py` 与 `run_reclaim.py` 编排：起主实例 → 起从实例/客户端 → `kill()` 目标进程（`TerminateProcess`/`SIGKILL`，不跑任何清理）→ 等从实例察觉失联，或等主实例回收记录。失败时打印每个子进程的完整输出与各阶段耗时。

`cross_domain_pair` 走同一对进程脚本，但两侧各用一个**命名域**与自己的发现地址：A 侧在自己的域里先建订阅者再发布（`Write` 只有在有订阅者时才会真正发出，否则 `kNoSubscriber`），B 侧在另一个域里订阅同名通道，4.5 秒内一帧都不该收到。两侧域同名同端口时会立刻失败并打印 `CROSS_DOMAIN_LEAK`——这条负向对照可以随时手工构造（把 A/B 的域名与地址设成同一组），用来确认断言不是空转。

`cross_domain_clash` 是同一件事的另一半：两侧域名不同、发现地址相同。owner 先起并占住端口（`DOMAIN_OWNER_READY`），intruder 随后用另一个域名连同一对端口，第一个端点创建就必须以 `kInvalidConfig` 失败，且报错里带出 `belongs to domain '<owner>'`（只报"注册失败"运维无从判断撞的是谁）。owner 在 intruder 失败并退出之后复核两件事：自己的记录还在（`HasReader()` 仍为真）、主实例身份没让出去（能在新通道上完成注册）。把 intruder 的地址改成另一对端口，它就会打印 `DOMAIN_CLASH_UNEXPECTED_OK` 并以 172 退出——这条负向对照说明断言不是恒真。

`cross_registry_reclaim` 起两个不注销的客户端各登记一条 Writer 与一条 Service，杀掉其中一个，要求主实例回收该连接的记录、保留另一个客户端的记录，并让该键的 Watch 快照变空。三个反例分别报 `RECLAIM_COLLATERAL`（误删活进程记录）、`RECLAIM_WATCH_STALE`（快照没更新）与 `RECLAIM_FAIL`（记录残留）。

`cross_registry_failover_resync` 的时点是刻意的：先等从实例的**注册中心探活**失败一次（`Stats().probe_failed > 0`），再起新进程抢端口——从实例要连续 3 轮失败才会竞选，所以新进程必然先占下监听；新主实例表是空的，原记录只能靠重同步补回。反向验证（把重同步提前 return）会让该用例报 `the record did not reach the new primary`。

各对端口互不重叠，因此不加共享锁；`interop_helper <mode>` 按模式承担旧版、新版与故障转移脚本里的各个角色，用例只做组合调用。用例总数由 `scripts/verify.sh` 从 CTest 注册表读取（`-N -R '^cross_'`），新增用例不需要改脚本。

屏障等待上限 60 秒；但被等待的进程若在打出 `*_READY` 之前就退出（典型是加载失败，Windows 上缺依赖 DLL 即 `0xc0000135`），脚本立刻以非 0 结束并报出退出码，不再等满 60 秒——否则一次「所有用例都没起来」的失败要白烧 2 分钟（7 组 × 60 秒 ÷ `-j4` 两轮），日志里还看不出原因。

**失败处置**：`cross_pubsub_legacy_to_new` 在并行高负载下可能因 follower registry REQ 3 秒超时而缺 `LEGACY_PUB_OK`（见 [known-gaps.md](../architecture/known-gaps.md) EV1）。`verify.sh` 只对这类失败做最多 3 次有限重试并留日志。**不得**通过放宽断言、加大超时或删除用例让流水变绿。

## 7. 安装与消费门禁

`scripts/check_install.sh` 不是 CTest 用例：它安装构建产物，再驱动 `tests/downstream`
以四种组合配置/构建/运行消费者工程（`find_package` × `firefly::firefly`、
`find_package` × `firefly::core`、`add_subdirectory` × `firefly::firefly`，以及 NNG OFF
的 `find_package` 消费）。消费者工程自身断言 `INTERFACE_COMPILE_FEATURES` 含
`cxx_std_17`，`BUILD_TESTING=OFF` 时断言 CMakeCache 无 `PROTOC_EXE` 且注册测试数为 0。

## 8. sanitizer 门禁与基线作业

| 作业 | 内容 | 是否阻断 |
| --- | --- | --- |
| `windows-msvc` / `linux-vcpkg` / `linux-system` | ON 与 OFF 两套构建 + 全量 CTest + 安装门禁 | 阻断 |
| `linux-sanitizers` | ASan + UBSan，内存后端全量（含泄漏检出） | 阻断 |
| `linux-tsan` | TSan，内存后端全量（OFF 构建注册的全部用例，单线程跑） | 阻断 |
| `bench-baseline` | Release + 三轮矩阵（含跨进程），产物上传 | 手动触发，不阻断 |

两条 sanitizer 作业的判定有三层，缺一层就会出现「作业绿着、报告在 artifact 里躺着」：

1. `halt_on_error=1`：第一条报告即中止该用例，退出码非零。基线阶段用的
   `halt_on_error=0` 只适合「一次收集全部清单」，不适合门禁。
2. `-fno-sanitize-recover=all`（ASan 作业）：编译期即禁止从 UB 检查中恢复，
   环境变量被改回 recover 也不影响判定。TSan 没有可恢复检查，不加这条。
3. `tools/check_sanitizer_log.sh <ctest 日志>`：扫 `ctest` 日志里的报告行。
   退出码在这里不可靠——跨进程用例的 Python 驱动自己判定子进程结果、测试框架
   可能把 abort 记成断言失败再正常退出，都可能把红变成绿。日志里的
   `ERROR: AddressSanitizer` / `runtime error:` / `WARNING: ThreadSanitizer`
   才是事实。

作业还会断言构建图（`build.ninja` 与 `CMakeFiles/rules.ninja`，标志对全部目标
一致时 CMake 会把 `FLAGS` 下沉到后者）里确实有 `-fsanitize=address` /
`-fsanitize=thread`：标志没传进构建图时，门禁会全绿但什么都没检查。

**本地复现**（与 CI 同一套参数）：

```bash
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
    -DFIREFLY_WITH_NNG=OFF -DCMAKE_DISABLE_FIND_PACKAGE_nng=TRUE \
    -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:print_stacktrace=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
    ctest --test-dir build-asan --output-on-failure -j 2 --timeout 300 2>&1 | tee ctest-asan.log
bash tools/check_sanitizer_log.sh ctest-asan.log
```

TSan 同样跑全量，测完前先数一遍注册用例（Linux OFF 构建当前 30 个，见下）：

```bash
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
    -DFIREFLY_WITH_NNG=OFF -DCMAKE_DISABLE_FIND_PACKAGE_nng=TRUE \
    -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan --parallel
ctest --test-dir build-tsan -N | grep -cE '^ *Test +#[0-9]+'    # 应为 30
TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1 \
    ctest --test-dir build-tsan --output-on-failure -j 1 --timeout 300 2>&1 | tee ctest-tsan.log
bash tools/check_sanitizer_log.sh ctest-tsan.log
```

**范围与抑制项。** 两条 sanitizer 作业都跑内存后端全量：OFF 构建的用例集就是
「Core + 内存后端」能跑到的一切（`backend_contract_nng`、`cross_*`、registry 选主
与对账这些只在 NNG 下注册），所以全量是这条构建路径的自然边界，不是挑选。NNG 是
未插桩的 C 依赖，它的线程模型由 `linux-vcpkg` 与跨进程用例覆盖，拉进来只会让首错
淹没在依赖噪音里。

TSan 单线程跑：sanitizer 的判定依赖 happens-before 图，`-j` 只省墙钟时间，而并发
用例本身已慢一档，`-j2` 的额外负载会给带 deadline 的用例（RPC 时限、等待服务就绪）
多加一个偶发红源。注册用例数被断言过下限（28）：配置期漏注册时，门禁会「全绿但只
跑了一部分」。

抑制项必须由本项目的复现与依赖版本证明，不接受"为了绿而 suppress"；确认属于依赖
噪声的，登记 [known-gaps.md](../architecture/known-gaps.md) 并把复现写进用例注释，
而不是只在 CI 里关掉。

基线作业只跑结构 smoke 与固定矩阵，不设吞吐/延迟阈值；口径见 [benchmarks.md](benchmarks.md)。

## 9. 新增测试的规则

| 场景 | 放哪 | 必须 |
| --- | --- | --- |
| 新端点行为 / 新错误码路径 | `tests/contract/`（跨组件行为）或 `tests/` 根（单点语义） | 断言具体 `ErrorCode`，不写「非零即失败」 |
| 新后端 | `backend_contract_test.cpp` 加分支 | 与既有实例并列注册，不复制逻辑 |
| 改动线协议 | `tests/integration/` + `cross_*` | 补一条旧版↔新版用例 |
| 修复已知差距 | 对应分组 | 用例名体现该场景，并在 [known-gaps.md](../architecture/known-gaps.md) 删行、在 [contracts.md](../architecture/contracts.md) 附录 A 登记 |
| 公共头变更 | `header_check` + `no_leak_check` | 两条都必须通过 |
| 构建 / 安装契约 | `scripts/check_install.sh` + `tests/downstream` | 两种接入方式都覆盖，不只验 `find_package` |
| 信号 / 端口等环境相关行为 | 对应分组（仅该平台构建） | 在用例注释里写明为何只在该平台构建 |

命名与断言原则：用例名描述**可观察行为**（`service_release_stops_old_client`），不描述实现；不用 `sleep` 等待，改用 future/条件变量控制时序（`backend_contract_test` 的 deadline 用例是参考写法）。

## 10. 排障

| 现象 | 先查 |
| --- | --- |
| 链接到非预期后端 | 配置日志的 `NNG backend ENABLED/DISABLED` |
| Windows 上用例秒退、`ctest` 一片红但看不到任何断言 | 测试进程找不到依赖 DLL（`0xc0000135`）：`VCPKG_APPLOCAL_DEPS=OFF` 时不把 DLL 拷到产物旁，需把 `vcpkg_installed/<triplet>/debug/bin` 加进 `PATH` |
| Windows 上用例无输出、`ctest` 逐个 `Timeout`，跨进程子进程打不出 `STAGE`/`READY` | `PATH` 同时混入 Release 与 Debug 依赖：`GITHUB_PATH` 逐行前插（后写的行在前），同时写 `debug/bin` 与 `bin` 时 Release 的 `abseil_dll.dll`/`nng.dll` 会排在 Debug 前面，与只有 Debug 版的 `libprotobufd.dll` 混用后进程启动即挂住；只注入 `debug/bin` |
| Linux 固定测试端口报 `Address in use`，或注册中心 `Connection refused` / `is held but nobody answers` | Linux 默认临时端口范围（32768–60999）覆盖测试固定端口（全部低于 38400），并行用例的出站连接占用了该端口；按 §2 收紧 `net.ipv4.ip_local_port_range` 到 49152 以上再复跑 |
| 全新构建目录一配置就失败：`Could not find PROTOC_EXE` | 关掉 NNG 不等于关掉 Protobuf；新目录必须显式给依赖来源（vcpkg toolchain 或 `CMAKE_PREFIX_PATH`） |
| 契约用例在 OFF 构建下 SegFault | 是否在同一构建目录切换过 `CMAKE_PREFIX_PATH`（EV2），换全新目录 |
| 跨进程用例偶发缺 `*_OK` | 是否 `-j6` 高负载（EV1）；单跑 `-R '^cross_'` 复现 |
| 回调用例偶发失败且日志显示回调没进入 | 单次 `Write` 可能落在订阅握手之前被丢弃（EV5 相关）；用「观察到达再退出」的重发，不要加 sleep |
| TSan 报竞态 | 先看是否本项目的无锁计数/回调派发，再看依赖；确认后登记 known-gaps，不 suppress |
| sanitizer 作业红，但 ctest 汇总里没有失败用例 | 先看「扫描 sanitizer 报告」那步的输出：报告可能来自被驱动忽略的子进程；按里面的 `file:line` 去 artifact 取完整栈 |
| sanitizer 作业在「配置 + 构建」就失败，报没有 `-fsanitize=*` | `CMAKE_CXX_FLAGS` 被预设或缓存覆盖；删该构建目录重配 |
| 发现相关用例串扰 | 是否漏了 `RESOURCE_LOCK firefly_registry_port` |
| 公共头泄漏后端符号 | `python tools/check_no_leak.py` |
| 改了项目头但对象没重编译 | `bash scripts/check_header_deps.sh <build>`；确认 `VSLANG=1033` 且构建在 MSVC 环境中 |
| 下游 `find_package(firefly)` 缺 C++17 | 目标接口是否仍有 `cxx_std_17`；用 `tests/downstream` 复现 |
