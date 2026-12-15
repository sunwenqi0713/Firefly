#ifndef FIREFLY_CORE_SHUTDOWN_MANAGER_H_
#define FIREFLY_CORE_SHUTDOWN_MANAGER_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace firefly {
namespace runtime {

// 全局运行状态：Init / OK / Shutdown 标志与等待原语。
// 全部为单例（进程内只有一个实例），实现见 runtime.cc。
class ShutdownManager {
 public:
  static ShutdownManager& instance();

  ShutdownManager(const ShutdownManager&) = delete;
  ShutdownManager& operator=(const ShutdownManager&) = delete;
  ~ShutdownManager();

  bool Init(const char* binary_name);
  void Clear();

  // 进程级关停标志：置位后 OK() 返回 false，收/发循环应尽快退出
  void RequestShutdown();
  bool IsShutdown() const;
  bool OK() const;

  // 阻塞至 RequestShutdown() 被触发（用于 main 主线程等待信号）
  void WaitForShutdown();
  // 带超时的等待：返回 true=已关停，false=超时。供优雅关停设置退出期限。
  bool WaitForShutdownFor(std::chrono::milliseconds timeout);

  // 信号路径专用：置进程标志后级联关停全部存活实例，共享同一截止时间
  // （ADR-0010 第 14 条）。编程接口 firefly::Shutdown() 不走这里。
  void ShutdownAllInstancesAndWait();

  // 阶段三：端点在途回调等待点。core 用 weak_ptr<void> 登记自身与等待函数；
  // 已释放的端点自动剔除。Clear() 会遍历当前存活的等待点并阻塞至返回。
  void RegisterCallbackWaiter(std::weak_ptr<void> owner,
                              std::function<void()> waiter);
  void WaitForInFlightCallbacks();

  // 进程内节点名注册表（阶段二：CreateNode 查重，返回 kDuplicate）。
  // 复用本单例，避免第二套进程级状态机。true=名字此前未占用（已登记）。
  bool RegisterNode(const std::string& node_name);
  void UnregisterNode(const std::string& node_name);
  bool HasNode(const std::string& node_name) const;

 private:
  ShutdownManager() = default;

  // 等待谓词：信号路径要等「标志已置且所有实例已停」，编程路径只看标志。
  bool WaitPredicateLocked() const;
  void NotifyWaiters();

#if !defined(_WIN32)
  // POSIX 信号路径：处理器只向非阻塞 self-pipe 写 1 字节（异步信号安全），
  // 由普通线程读出后调用 RequestShutdown()，绝不在处理器里加锁或唤醒条件变量。
  bool StartSignalPump();
  void StopSignalPump();
  void DrainSignalNotifications();
  void SignalPumpLoop();

  std::thread signal_pump_;
  std::atomic<bool> signal_pump_running_{false};
#endif

  std::atomic<bool> shutdown_{false};
  // 进程标志是否由信号触发。只有信号路径会级联关停实例，等待语义因此不同。
  std::atomic<bool> cascade_{false};
  std::atomic<bool> inited_{false};
  std::mutex cv_mutex_;
  std::condition_variable cv_;

  mutable std::mutex node_names_mutex_;
  std::set<std::string> node_names_;

  mutable std::mutex callback_waiters_mutex_;
  std::vector<std::pair<std::weak_ptr<void>, std::function<void()>>>
      callback_waiters_;
};

}  // namespace runtime
}  // namespace firefly

#endif  // FIREFLY_CORE_SHUTDOWN_MANAGER_H_