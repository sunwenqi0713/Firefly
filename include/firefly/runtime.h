#ifndef FIREFLY_RUNTIME_H_
#define FIREFLY_RUNTIME_H_

/// @file runtime.h
/// @brief 实例级运行时：独立装配、独立关停。
///
/// 一个 Runtime 是一个独立生命周期单位：它拥有自己的通信域、节点名表与
/// 关停状态。同进程可以并存多个 Runtime——它们互不可见（不同域），关停一个
/// 不影响其余（ADR-0010）。
///
/// @par 与进程门面的关系
/// firefly::Init()/Clear() 操作的是一份**默认实例**：签名与默认域不变，
/// 因此既有代码无需改动。显式 Runtime 不要求先调用 Init()。
///
/// @code
/// firefly::RuntimeOptions options;
/// options.domain = "sim-a";
/// auto runtime = firefly::Runtime::Create(options);
/// if (!runtime) return 1;
/// auto node = runtime.value->CreateNode("planner");
/// // ... 创建端点、收发 ...
/// runtime.value->Shutdown();          // 默认 2 秒排空预算
/// @endcode
///
/// @sa docs/decisions/0010-instance-scoped-runtime-domains-and-drain.md
/// @sa examples/runtime_domain.cpp（多域独立关停、预算内排空、存活句柄返回码）

#include <chrono>
#include <memory>
#include <string>

#include "firefly/common/types.h"
#include "firefly/node/node.h"

namespace firefly {

/// @brief 创建实例的选项。全部字段留空表示默认域、默认端口。
struct RuntimeOptions {
  /// 通信域名字。空串 = 默认域（与 firefly::Init() 同一个发现中心，但关停
  /// 彼此独立）。命名域使用按名字派生的一对端口；同机任何进程都能加入同名
  /// 域——域是隔离标识，不是安全边界。
  std::string domain;
  /// 显式指定发现中心地址；命名域必须成对给出，只给一个会被拒绝。
  std::string discovery_rep_url;
  /// 发现中心的 PUB 地址；命名域显式配置时须与 discovery_rep_url 成对提供。
  std::string discovery_pub_url;
  /// 关停时的排空预算，默认 2 秒。预算只能缩短，不能延长。
  std::chrono::milliseconds drain_budget{2000};
};

/// @brief 实例的关停阶段。
enum class RuntimeState {
  kRunning,   ///< 接受新建端点与新请求。
  kStopping,  ///< 拒绝新建；Pub/Sub 停止派发；未开始的 RPC 已就地取消。
  kDraining,  ///< 等待已进入 handler 的请求在预算内完成并回复。
  kStopped,   ///< 端点已清理完毕；仍然存活的句柄给出确定的错误码。
};

/// @brief 转换阶段为可读名字（日志与诊断用）。
/// @param[in] state 要转换的关停阶段。
/// @return 阶段的可读名称。
const char* ToString(RuntimeState state);

/// @brief 实例级运行时。
///
/// @par 线程安全
/// 除 Shutdown/WaitForStopped 之外的方法可在任意线程调用；CreateNode 可并发。
/// Shutdown 可重复调用，也允许在回调内调用（此时不等自己）。
class Runtime {
 public:
  /// @brief 创建一个实例。
  /// @param[in] options 域、发现地址与排空预算。
  /// @return 成功时 value 为实例；失败时 code 为 kInvalidConfig（地址不合法、
  ///         同域已绑定另一对地址）或 kTransport（发现中心不可用）。
  static Result<std::shared_ptr<Runtime>> Create(
      const RuntimeOptions& options = RuntimeOptions{});

  /// @brief 析构实例；未显式 Shutdown 时等价于 Shutdown()（默认预算）。
  ~Runtime();

  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  /// @brief 通信域名；默认实例为空串。
  /// @return 实例的通信域名；默认域返回空字符串。
  const std::string& domain() const;

  /// @brief 当前关停阶段。
  /// @return 调用时观察到的关停阶段。
  RuntimeState state() const;

  /// @brief 是否仍在接受新建端点（等价于 state()==kRunning）。
  /// @return 实例仍在运行时返回 true，否则返回 false。
  bool OK() const;

  /// @brief 在本实例内创建节点。
  /// @param[in] node_name 节点名。
  /// @param[in] name_space 节点命名空间，默认为空。
  /// @return 失败时 code 为 kNotReady（实例已进入关停）或 kDuplicate（同实例
  ///         内已有同名节点）。不同实例可以同名。
  Result<std::unique_ptr<Node>> CreateNode(
      const std::string& node_name,
      const std::string& name_space = std::string()) const;

  /// @brief 用默认预算（创建时给出的 drain_budget）关停并等待至 kStopped。
  void Shutdown();

  /// @brief 用给定预算关停；重复调用时取更早的截止时间，不会延长。
  /// @param[in] budget 排空预算；非正值使用实例的默认预算。
  void Shutdown(std::chrono::milliseconds budget);

  /// @brief 阻塞至实例到达 kStopped。
  /// @return 已在 kStopped 时返回 true。
  bool WaitForStopped();

  /// @brief 带期限等待实例到达 kStopped。
  /// @param[in] timeout 最多等待的时长。
  /// @return 已停止返回 true；超时返回 false。
  bool WaitForStoppedFor(std::chrono::milliseconds timeout);

 private:
  Runtime();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace firefly

#endif  // FIREFLY_RUNTIME_H_
