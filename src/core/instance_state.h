#ifndef FIREFLY_CORE_INSTANCE_STATE_H_
#define FIREFLY_CORE_INSTANCE_STATE_H_

// ===========================================================================
// 实例状态（detail 层）：所有权与有界排空的状态机
// ===========================================================================
// ADR-0010 把「实例」定义为框架的最小独立生命周期单位：一个 Runtime 拥有
// 一份该状态，Node 与四个端点都从 InjectionContext 拿到同一个指针。
//
// 状态迁移只有一条路径（关停不可逆）：
//   kRunning → kStopping → kDraining → kStopped
//
// - kRunning   ：接受新建端点与新请求。
// - kStopping  ：拒绝新建端点；Pub/Sub 停止派发；未开始的 RPC 以 kCancelled
//                兑现；已进入 handler 的请求继续跑。
// - kDraining  ：等待「有等待方」的在途回调在预算内完成（RPC handler）。
// - kStopped   ：端点清理完毕，发现资源可以释放。仍存活的句柄给出确定答案。
//
// 截止时间第一次公布后只能缩短（ADR-0010 第 11 条）：卡住的 handler 不该靠
// 后来者反复续命。所有等待都用同一绝对时间点，因此「信号级联多个实例」的
// 总耗时约等于最慢的那个 handler，而不是实例数 × 预算。
// ===========================================================================

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace firefly {
namespace detail {

using InstanceDeadline = std::chrono::steady_clock::time_point;

enum class InstancePhase {
  kRunning,
  kStopping,
  kDraining,
  kStopped,
};

// 无参 Shutdown() 与信号路径使用的默认排空预算。
constexpr auto kDefaultDrainBudget = std::chrono::milliseconds(2000);

const char* ToString(InstancePhase phase);

// 实例级状态：节点名表、端点停/停完钩子、回调等待点、关停阶段。
// 全部成员可跨线程调用；析构要求已无端点引用（端点持有 shared_ptr）。
class InstanceState {
 public:
  // 工厂是唯一构造入口：构造后要登记到进程内活实例表（信号级联用）。
  static std::shared_ptr<InstanceState> Create(std::string domain);

  ~InstanceState();

  InstanceState(const InstanceState&) = delete;
  InstanceState& operator=(const InstanceState&) = delete;

  const std::string& domain() const { return domain_; }
  // 日志与诊断用的短标识（进程内唯一、单调递增）。
  const std::string& id() const { return id_; }

  InstancePhase phase() const;
  // 仅 kRunning。进 kStopping 之后 CreateNode/CreateXxx 一律 kNotReady。
  bool AcceptingWork() const;
  // 非 kRunning（含 kStopped）。收/发循环的退出条件用这个。
  bool Stopping() const;
  bool Stopped() const;

  // 关停入口：推进状态并驱动排空，直到 kStopped 或截止时间。
  // 幂等；并发调用者中只有一个驱动，其余只等待。回调内调用时不等自己。
  void ShutdownUntil(InstanceDeadline deadline);
  void Shutdown(std::chrono::milliseconds budget = kDefaultDrainBudget);

  InstanceDeadline deadline() const;
  // 等待到达 kStopped。返回 true=已停止，false=超时。
  bool WaitForStopped(std::chrono::milliseconds timeout);
  bool WaitForStoppedUntil(InstanceDeadline deadline);

  // ---------------- 节点名表（实例内查重） ----------------
  bool RegisterNode(const std::string& name);
  void UnregisterNode(const std::string& name);
  bool HasNode(const std::string& name) const;

  // ---------------- 端点钩子 ----------------
  // stop    ：关停开始时调用，必须「停止接单且可跨线程调用」，不得 join 线程。
  // shutdown：排空结束后调用，必须是幂等的完整清理。两个都可能在回调线程上
  //           执行，因此同样不得等待当前线程。
  struct EndpointHooks {
    std::function<void()> stop;
    std::function<void()> shutdown;
  };
  // 登记返回的令牌：端点在**正常销毁**时用它注销，条目不会留到下次关停。
  // 长寿命实例反复建拆端点（动态通道、插件热插拔）时，这是唯一的回收时机。
  using RegistrationToken = std::uint64_t;
  RegistrationToken RegisterEndpoint(std::weak_ptr<void> owner,
                                     EndpointHooks hooks);
  // 幂等：令牌为 0 或已注销时什么也不做。
  void UnregisterEndpoint(RegistrationToken token);

  // ---------------- 回调等待点 ----------------
  // wait 必须自己按截止时间返回，不得无限等待；drainable 表示「有调用方在等
  // 回复」（RPC handler），排空阶段只等这一类。
  RegistrationToken RegisterCallbackWaiter(
      std::weak_ptr<void> owner, std::function<void(InstanceDeadline)> wait,
      bool drainable);
  void UnregisterCallbackWaiter(RegistrationToken token);
  void WaitForDrainableCallbacks(InstanceDeadline deadline);
  void WaitForAllCallbacks(InstanceDeadline deadline);

  // ---------------- 回调内关停检测 ----------------
  // 线程局部记录「当前线程正在哪些实例的回调里」，用于避免 Shutdown 等待自己。
  static bool InCallbackFor(const InstanceState* state);
  class CallbackScope {
   public:
    explicit CallbackScope(const InstanceState* state);
    ~CallbackScope();
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;

   private:
    const InstanceState* state_;
  };

  struct Stats {
    std::uint64_t endpoints = 0;   // 当前登记的存活端点数
    std::uint64_t callbacks = 0;   // 当前登记的回调等待点（含已失效）
    std::uint64_t drain_pending = 0;  // 排空结束时仍未返回的 drainable 回调
  };
  Stats Snapshot() const;

 private:
  InstanceState(std::string domain, std::string id);

  // 调用前不持锁。
  void SetPhase(InstancePhase phase);
  void StopEndpoints();
  void ShutdownEndpoints();

  const std::string domain_;
  const std::string id_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  InstancePhase phase_ = InstancePhase::kRunning;
  InstanceDeadline deadline_ = (InstanceDeadline::max)();
  std::atomic<bool> driving_{false};

  mutable std::mutex nodes_mutex_;
  std::vector<std::string> nodes_;

  struct EndpointEntry {
    RegistrationToken token = 0;
    std::weak_ptr<void> owner;
    EndpointHooks hooks;
  };
  mutable std::mutex endpoints_mutex_;
  std::vector<EndpointEntry> endpoints_;
  RegistrationToken next_endpoint_token_ = 0;  // 受 endpoints_mutex_ 保护

  struct WaiterEntry {
    RegistrationToken token = 0;
    std::weak_ptr<void> owner;
    std::function<void(InstanceDeadline)> wait;
    bool drainable = false;
  };
  mutable std::mutex waiters_mutex_;
  std::vector<WaiterEntry> waiters_;
  RegistrationToken next_waiter_token_ = 0;  // 受 waiters_mutex_ 保护
};

// ---------------- 进程内活实例表 ----------------
// 供信号级联与 WaitForShutdown* 判定使用。这里只存弱引用，不延长生命周期。
std::vector<std::shared_ptr<InstanceState>> LiveInstances();
// 对全部存活实例发起关停并驱动排空，共享同一绝对截止时间。
void ShutdownAllInstances(std::chrono::milliseconds budget);
bool AllInstancesStopped();
// 默认实例的状态：Init() 之前惰性创建，Clear() 之后换新。
std::shared_ptr<InstanceState> DefaultInstanceState();
// 丢弃默认实例状态；下一次 DefaultInstanceState() 会创建新的。
void ResetDefaultInstanceState();

}  // namespace detail
}  // namespace firefly

#endif  // FIREFLY_CORE_INSTANCE_STATE_H_
