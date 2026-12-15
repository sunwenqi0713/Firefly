#include "core/shutdown_manager.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

#include "core/instance_state.h"
#include "firefly/common/log.h"

namespace firefly {
namespace runtime {

#if !defined(_WIN32)
namespace {

// 信号处理器只允许调用异步信号安全函数：write() 是其中之一，互斥量、条件变量、
// 内存分配、日志都不是。处理器因此只把下面这个字节写进 self-pipe。
constexpr char kShutdownNotification = 1;
constexpr char kPumpStopNotification = 2;

// 写端在进程生命周期内始终有效：处理器可能在 Clear() 之后的任意时刻运行，
// 关闭再复用同一个 fd 编号会让处理器把字节写进无关文件。故只创建一次、永不关闭。
std::atomic<int> g_signal_write_fd{-1};
int g_signal_read_fd = -1;

void SignalHandler(int) {
  const int fd = g_signal_write_fd.load(std::memory_order_relaxed);
  if (fd < 0) return;
  const char byte = kShutdownNotification;
  // 写满（通知已堆积）时 EAGAIN 无害：至少有一条待处理的关停通知。
  // 其余错误同样忽略——处理器没有可安全上报错误的去处。
  (void)::write(fd, &byte, 1);
}

bool MakeSignalPipe(int* read_fd, int* write_fd) {
  int fds[2] = {-1, -1};
#if defined(__linux__)
  if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) return false;
#else
  if (::pipe(fds) != 0) return false;
  for (int fd : fds) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0 ||
        ::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
      ::close(fds[0]);
      ::close(fds[1]);
      return false;
    }
  }
#endif
  *read_fd = fds[0];
  *write_fd = fds[1];
  return true;
}

}  // namespace
#endif

// -------------- 信号处理 --------------
// 捕获 Ctrl+C（Windows）或 SIGINT / SIGTERM（POSIX），触发优雅关停。
#if defined(_WIN32)
BOOL WINAPI ConsoleCtrlHandler(DWORD fdwCtrlType) {
  if (fdwCtrlType == CTRL_C_EVENT || fdwCtrlType == CTRL_BREAK_EVENT ||
      fdwCtrlType == CTRL_CLOSE_EVENT || fdwCtrlType == CTRL_SHUTDOWN_EVENT) {
    ShutdownManager::instance().ShutdownAllInstancesAndWait();
    return TRUE;  // 已处理，避免被默认终止
  }
  return FALSE;
}
#endif

ShutdownManager& ShutdownManager::instance() {
  static ShutdownManager mgr;  // 进程级单例
  return mgr;
}

ShutdownManager::~ShutdownManager() {
#if !defined(_WIN32)
  // 进程退出时若未走 Clear()，仍有 joinable 的信号读取线程：必须在析构里
  // 停掉并 join，否则 std::thread 析构会直接 std::terminate。
  StopSignalPump();
#endif
}

bool ShutdownManager::Init(const char* binary_name) {
  (void)binary_name;
  if (inited_.exchange(true)) {
    return true;
  }
  shutdown_.store(false);

#if defined(_WIN32)
  // 仅主线程可以安装 Ctrl+C 处理器
  if (!SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE)) {
    FY_ERROR("SetConsoleCtrlHandler failed, err=%lu", GetLastError());
  }
#else
  // 1) 准备通知管道（进程级只建一次）。失败则不安装处理器，保持默认终止语义。
  if (g_signal_write_fd.load(std::memory_order_relaxed) < 0) {
    int read_fd = -1;
    int write_fd = -1;
    if (!MakeSignalPipe(&read_fd, &write_fd)) {
      FY_ERROR("signal self-pipe creation failed, errno=%d", errno);
      inited_.store(false);
      return false;
    }
    g_signal_read_fd = read_fd;
    g_signal_write_fd.store(write_fd, std::memory_order_relaxed);
  }

  // 2) 丢弃 Clear() 之后的休眠期攒下的旧通知：重新 Init 不应立刻处于关停态。
  DrainSignalNotifications();

  // 3) 先起读取线程再装处理器：处理器一旦可调用就必须有人消费管道。
  //    线程起不来就放弃安装处理器，宁可保持默认终止语义也不吞掉信号。
  if (!StartSignalPump()) {
    inited_.store(false);
    return false;
  }

  struct sigaction sa {};
  sa.sa_handler = SignalHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;  // 不让信号把阻塞 I/O 变成 EINTR
  if (sigaction(SIGINT, &sa, nullptr) != 0 ||
      sigaction(SIGTERM, &sa, nullptr) != 0) {
    FY_ERROR("sigaction failed, errno=%d", errno);
    StopSignalPump();
    inited_.store(false);
    return false;
  }
#endif
  FY_INFO("firefly runtime initialized");
  return true;
}

bool ShutdownManager::OK() const {
  return inited_.load() && !shutdown_.load();
}

bool ShutdownManager::IsShutdown() const { return shutdown_.load(); }

void ShutdownManager::RequestShutdown() {
  shutdown_.store(true);
  std::lock_guard<std::mutex> lock(cv_mutex_);
  cv_.notify_all();
}

bool ShutdownManager::WaitPredicateLocked() const {
  if (!shutdown_.load()) return false;
  // 编程接口（firefly::Shutdown）只置标志，语义与引入实例之前一致；
  // 信号路径级联关停，必须等所有实例真正停下（或预算耗尽被强制置停）。
  if (!cascade_.load()) return true;
  return detail::AllInstancesStopped();
}

void ShutdownManager::NotifyWaiters() {
  std::lock_guard<std::mutex> lock(cv_mutex_);
  cv_.notify_all();
}

void ShutdownManager::WaitForShutdown() {
  std::unique_lock<std::mutex> lock(cv_mutex_);
  cv_.wait(lock, [this] { return WaitPredicateLocked(); });
}

bool ShutdownManager::WaitForShutdownFor(std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(cv_mutex_);
  return cv_.wait_for(lock, timeout, [this] { return WaitPredicateLocked(); });
}

void ShutdownManager::ShutdownAllInstancesAndWait() {
  // 先置级联标记再置标志：等待者一旦看到标志就会去检查实例状态，
  // 顺序反过来会让他们在实例还没开始关停时就返回。
  cascade_.store(true, std::memory_order_release);
  RequestShutdown();
  detail::ShutdownAllInstances(detail::kDefaultDrainBudget);
  NotifyWaiters();
}

#if !defined(_WIN32)
void ShutdownManager::SignalPumpLoop() {
  const int read_fd = g_signal_read_fd;
  while (signal_pump_running_.load(std::memory_order_acquire)) {
    struct pollfd pfd {};
    pfd.fd = read_fd;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 200);
    if (ready < 0) {
      if (errno == EINTR) continue;
      FY_ERROR("signal self-pipe poll failed, errno=%d", errno);
      return;
    }
    if (ready == 0) continue;  // 超时：回到循环检查运行标志
    if ((pfd.revents & POLLIN) == 0) continue;

    char buffer[64];
    const ssize_t n = ::read(read_fd, buffer, sizeof buffer);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
      FY_ERROR("signal self-pipe read failed, errno=%d", errno);
      return;
    }
    if (n == 0) return;  // 写端在进程内常驻，理论上不会见到 EOF

    bool stop = false;
    for (ssize_t i = 0; i < n; ++i) {
      if (buffer[i] == kPumpStopNotification) {
        stop = true;
      } else if (buffer[i] == kShutdownNotification) {
        // 重复信号幂等：实例关停只会驱动一次，其余调用者只等待。
        ShutdownAllInstancesAndWait();
      }
    }
    if (stop) return;
  }
}

bool ShutdownManager::StartSignalPump() {
  if (signal_pump_.joinable()) return true;
  signal_pump_running_.store(true, std::memory_order_release);
  try {
    signal_pump_ = std::thread([this] { SignalPumpLoop(); });
  } catch (...) {
    signal_pump_running_.store(false, std::memory_order_release);
    FY_ERROR("signal pump thread creation failed");
    return false;
  }
  return true;
}

void ShutdownManager::StopSignalPump() {
  signal_pump_running_.store(false, std::memory_order_release);
  if (!signal_pump_.joinable()) return;
  const char byte = kPumpStopNotification;
  (void)::write(g_signal_write_fd.load(std::memory_order_relaxed), &byte, 1);
  // 即使停止字节因管道写满未能写入，poll 的 200ms 超时也会让线程看到标志退出。
  signal_pump_.join();
}

void ShutdownManager::DrainSignalNotifications() {
  const int read_fd = g_signal_read_fd;
  if (read_fd < 0) return;
  char buffer[64];
  for (;;) {
    const ssize_t n = ::read(read_fd, buffer, sizeof buffer);
    if (n > 0) continue;
    if (n < 0 && errno == EINTR) continue;
    return;  // n == 0 或 EAGAIN：没有更多旧通知
  }
}
#endif

bool ShutdownManager::RegisterNode(const std::string& node_name) {
  std::lock_guard<std::mutex> lock(node_names_mutex_);
  return node_names_.insert(node_name).second;
}

void ShutdownManager::UnregisterNode(const std::string& node_name) {
  std::lock_guard<std::mutex> lock(node_names_mutex_);
  node_names_.erase(node_name);
}

bool ShutdownManager::HasNode(const std::string& node_name) const {
  std::lock_guard<std::mutex> lock(node_names_mutex_);
  return node_names_.count(node_name) != 0;
}

void ShutdownManager::RegisterCallbackWaiter(std::weak_ptr<void> owner,
                                             std::function<void()> waiter) {
  std::lock_guard<std::mutex> lock(callback_waiters_mutex_);
  callback_waiters_.emplace_back(std::move(owner), std::move(waiter));
}

void ShutdownManager::WaitForInFlightCallbacks() {
  std::vector<std::function<void()>> waiters;
  {
    std::lock_guard<std::mutex> lock(callback_waiters_mutex_);
    auto out = callback_waiters_.begin();
    for (auto it = callback_waiters_.begin(); it != callback_waiters_.end();
         ++it) {
      if (it->first.expired()) continue;
      waiters.push_back(it->second);
      *out++ = std::move(*it);
    }
    callback_waiters_.erase(out, callback_waiters_.end());
  }
  for (auto& waiter : waiters) {
    if (waiter) waiter();
  }
}

void ShutdownManager::Clear() {
  if (!inited_.exchange(false)) {
    return;
  }
  // 新一代运行时从「非级联」状态开始：上一轮信号不该影响 Clear 之后的等待语义。
  cascade_.store(false, std::memory_order_release);
  RequestShutdown();
#if !defined(_WIN32)
  // 处理器保持安装（写端常驻），但停止消费：Clear 之后到达的信号被记为
  // 旧通知，在下一次 Init 的 Drain 阶段丢弃。
  StopSignalPump();
#endif
}

}  // namespace runtime
}  // namespace firefly
