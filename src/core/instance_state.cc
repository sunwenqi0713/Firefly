#include "core/instance_state.h"

#include <algorithm>
#include <utility>

#include "firefly/common/log.h"

namespace firefly {
namespace detail {
namespace {

// 进程级登记表用「永不析构」的单例：InstanceState 可能在静态析构阶段被销毁
// （默认上下文是别的 TU 的静态对象，释放顺序不可控），此时若这张表已经析构，
// 析构函数里的清理就是 use-after-destroy。
std::mutex& LiveMutex() {
  static std::mutex* mutex = new std::mutex();
  return *mutex;
}
std::vector<std::weak_ptr<InstanceState>>& LiveTable() {
  static auto* table = new std::vector<std::weak_ptr<InstanceState>>();
  return *table;
}
std::uint64_t& NextInstanceId() {
  static auto* next = new std::uint64_t(1);
  return *next;
}

std::mutex& DefaultMutex() {
  static std::mutex* mutex = new std::mutex();
  return *mutex;
}
std::shared_ptr<InstanceState>& DefaultState() {
  static auto* state = new std::shared_ptr<InstanceState>();
  return *state;
}

// 当前线程正在执行的回调所属实例。用 vector 而非计数：同线程可能嵌套不同
// 实例的回调（一个实例的 handler 里驱动另一个实例），只按实例匹配才不会误判。
thread_local std::vector<const InstanceState*> t_callback_stack;

}  // namespace

const char* ToString(InstancePhase phase) {
  switch (phase) {
    case InstancePhase::kRunning:
      return "running";
    case InstancePhase::kStopping:
      return "stopping";
    case InstancePhase::kDraining:
      return "draining";
    case InstancePhase::kStopped:
      return "stopped";
  }
  return "unknown";
}

InstanceState::InstanceState(std::string domain, std::string id)
    : domain_(std::move(domain)), id_(std::move(id)) {}

InstanceState::~InstanceState() {
  // 走到这里说明最后一个持有者已释放；从活实例表摘掉自己，避免信号级联
  // 反复扫描一堆失效弱引用。
  std::lock_guard<std::mutex> lock(LiveMutex());
  auto& live = LiveTable();
  live.erase(std::remove_if(live.begin(), live.end(),
                            [](const std::weak_ptr<InstanceState>& w) {
                              return w.expired();
                            }),
             live.end());
}

std::shared_ptr<InstanceState> InstanceState::Create(std::string domain) {
  std::string id;
  {
    std::lock_guard<std::mutex> lock(LiveMutex());
    id = "i" + std::to_string(NextInstanceId()++);
  }
  auto state =
      std::shared_ptr<InstanceState>(new InstanceState(std::move(domain), id));
  {
    std::lock_guard<std::mutex> lock(LiveMutex());
    LiveTable().emplace_back(state);
  }
  return state;
}

InstancePhase InstanceState::phase() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return phase_;
}

bool InstanceState::AcceptingWork() const {
  return phase() == InstancePhase::kRunning;
}

bool InstanceState::Stopping() const { return phase() != InstancePhase::kRunning; }

bool InstanceState::Stopped() const { return phase() == InstancePhase::kStopped; }

InstanceDeadline InstanceState::deadline() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return deadline_;
}

void InstanceState::SetPhase(InstancePhase phase) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (phase_ != phase) {
      phase_ = phase;
      changed = true;
    }
  }
  if (changed) {
    FY_INFO("instance[%s] phase -> %s%s%s", id_.c_str(), ToString(phase),
            domain_.empty() ? "" : " domain=", domain_.c_str());
    cv_.notify_all();
  }
}

void InstanceState::ShutdownUntil(InstanceDeadline deadline) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (phase_ == InstancePhase::kStopped) return;
    if (phase_ == InstancePhase::kRunning) {
      phase_ = InstancePhase::kStopping;
      deadline_ = deadline;
    } else if (deadline < deadline_) {
      // 截止时间只能缩短：卡住的 handler 不能靠后来者反复续命。
      deadline_ = deadline;
    }
  }
  cv_.notify_all();

  InstanceDeadline wait_until;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    wait_until = deadline_;
  }

  // 只有第一个进入者驱动排空；其余线程等待即可，否则会重复 StopEndpoints。
  if (driving_.exchange(true)) {
    WaitForStoppedUntil(wait_until);
    return;
  }

  StopEndpoints();
  SetPhase(InstancePhase::kDraining);
  if (!InCallbackFor(this)) {
    // 回调内触发关停时不等自己：handler 就是当前栈，继续等只会耗到预算。
    WaitForDrainableCallbacks(wait_until);
  } else {
    FY_INFO("instance[%s]: shutdown from callback, skipping drain wait",
            id_.c_str());
  }
  ShutdownEndpoints();
  SetPhase(InstancePhase::kStopped);
}

void InstanceState::Shutdown(std::chrono::milliseconds budget) {
  ShutdownUntil(std::chrono::steady_clock::now() + budget);
}

bool InstanceState::WaitForStopped(std::chrono::milliseconds timeout) {
  return WaitForStoppedUntil(std::chrono::steady_clock::now() + timeout);
}

bool InstanceState::WaitForStoppedUntil(InstanceDeadline deadline) {
  std::unique_lock<std::mutex> lock(mutex_);
  return cv_.wait_until(lock, deadline,
                        [this] { return phase_ == InstancePhase::kStopped; });
}

bool InstanceState::RegisterNode(const std::string& name) {
  std::lock_guard<std::mutex> lock(nodes_mutex_);
  if (std::find(nodes_.begin(), nodes_.end(), name) != nodes_.end()) {
    return false;
  }
  nodes_.push_back(name);
  return true;
}

void InstanceState::UnregisterNode(const std::string& name) {
  std::lock_guard<std::mutex> lock(nodes_mutex_);
  nodes_.erase(std::remove(nodes_.begin(), nodes_.end(), name), nodes_.end());
}

bool InstanceState::HasNode(const std::string& name) const {
  std::lock_guard<std::mutex> lock(nodes_mutex_);
  return std::find(nodes_.begin(), nodes_.end(), name) != nodes_.end();
}

InstanceState::RegistrationToken InstanceState::RegisterEndpoint(
    std::weak_ptr<void> owner, EndpointHooks hooks) {
  std::lock_guard<std::mutex> lock(endpoints_mutex_);
  const RegistrationToken token = ++next_endpoint_token_;
  endpoints_.push_back(EndpointEntry{token, std::move(owner), std::move(hooks)});
  // 兜底清扫：正常路径由 UnregisterEndpoint 即时回收，只有"token 没交回来"的
  // 异常路径会留下条目。按 256 的倍数触发，摊到每次登记是常数开销。
  if (endpoints_.size() >= 256 && endpoints_.size() % 256 == 0) {
    endpoints_.erase(
        std::remove_if(endpoints_.begin(), endpoints_.end(),
                       [](const EndpointEntry& entry) {
                         return entry.owner.expired();
                       }),
        endpoints_.end());
  }
  return token;
}

void InstanceState::UnregisterEndpoint(RegistrationToken token) {
  if (token == 0) return;
  std::lock_guard<std::mutex> lock(endpoints_mutex_);
  const auto it = std::find_if(
      endpoints_.begin(), endpoints_.end(),
      [token](const EndpointEntry& entry) { return entry.token == token; });
  if (it != endpoints_.end()) endpoints_.erase(it);
}

void InstanceState::StopEndpoints() {
  std::vector<EndpointHooks> hooks;
  {
    std::lock_guard<std::mutex> lock(endpoints_mutex_);
    auto out = endpoints_.begin();
    for (auto it = endpoints_.begin(); it != endpoints_.end(); ++it) {
      if (it->owner.expired()) continue;
      hooks.push_back(it->hooks);
      // 只在位置不同时移动：自我移动赋值会把 std::function 置空，
      // 而 ShutdownEndpoints 之后还要用同一批钩子。
      if (out != it) *out = std::move(*it);
      ++out;
    }
    endpoints_.erase(out, endpoints_.end());
  }
  // 锁外调用：stop 会关闭 socket，可能唤醒正在回调里等锁的线程。
  for (auto& hook : hooks) {
    if (hook.stop) hook.stop();
  }
}

void InstanceState::ShutdownEndpoints() {
  std::vector<EndpointHooks> hooks;
  {
    std::lock_guard<std::mutex> lock(endpoints_mutex_);
    for (auto& entry : endpoints_) {
      if (entry.owner.expired()) continue;
      hooks.push_back(entry.hooks);
    }
    endpoints_.clear();
  }
  for (auto& hook : hooks) {
    if (hook.shutdown) hook.shutdown();
  }
}

InstanceState::RegistrationToken InstanceState::RegisterCallbackWaiter(
    std::weak_ptr<void> owner, std::function<void(InstanceDeadline)> wait,
    bool drainable) {
  std::lock_guard<std::mutex> lock(waiters_mutex_);
  const RegistrationToken token = ++next_waiter_token_;
  waiters_.push_back(
      WaiterEntry{token, std::move(owner), std::move(wait), drainable});
  if (waiters_.size() >= 256 && waiters_.size() % 256 == 0) {
    waiters_.erase(std::remove_if(waiters_.begin(), waiters_.end(),
                                  [](const WaiterEntry& entry) {
                                    return entry.owner.expired();
                                  }),
                   waiters_.end());
  }
  return token;
}

void InstanceState::UnregisterCallbackWaiter(RegistrationToken token) {
  if (token == 0) return;
  std::lock_guard<std::mutex> lock(waiters_mutex_);
  const auto it = std::find_if(
      waiters_.begin(), waiters_.end(),
      [token](const WaiterEntry& entry) { return entry.token == token; });
  if (it != waiters_.end()) waiters_.erase(it);
}

void InstanceState::WaitForDrainableCallbacks(InstanceDeadline deadline) {
  std::vector<std::function<void(InstanceDeadline)>> waits;
  {
    std::lock_guard<std::mutex> lock(waiters_mutex_);
    auto out = waiters_.begin();
    for (auto it = waiters_.begin(); it != waiters_.end(); ++it) {
      if (it->owner.expired()) continue;
      if (it->drainable) waits.push_back(it->wait);
      // 同上：避免自我移动赋值把等待点清空。
      if (out != it) *out = std::move(*it);
      ++out;
    }
    waiters_.erase(out, waiters_.end());
  }
  for (auto& wait : waits) {
    if (wait) wait(deadline);
  }
}

void InstanceState::WaitForAllCallbacks(InstanceDeadline deadline) {
  std::vector<std::function<void(InstanceDeadline)>> waits;
  {
    std::lock_guard<std::mutex> lock(waiters_mutex_);
    auto out = waiters_.begin();
    for (auto it = waiters_.begin(); it != waiters_.end(); ++it) {
      if (it->owner.expired()) continue;
      waits.push_back(it->wait);
      if (out != it) *out = std::move(*it);
      ++out;
    }
    waiters_.erase(out, waiters_.end());
  }
  for (auto& wait : waits) {
    if (wait) wait(deadline);
  }
}

bool InstanceState::InCallbackFor(const InstanceState* state) {
  for (const auto* entry : t_callback_stack) {
    if (entry == state) return true;
  }
  return false;
}

InstanceState::CallbackScope::CallbackScope(const InstanceState* state)
    : state_(state) {
  if (state_ != nullptr) t_callback_stack.push_back(state_);
}

InstanceState::CallbackScope::~CallbackScope() {
  if (state_ == nullptr) return;
  auto it = std::find(t_callback_stack.rbegin(), t_callback_stack.rend(), state_);
  if (it != t_callback_stack.rend()) {
    t_callback_stack.erase(std::next(it).base());
  }
}

InstanceState::Stats InstanceState::Snapshot() const {
  Stats stats;
  {
    std::lock_guard<std::mutex> lock(endpoints_mutex_);
    for (const auto& entry : endpoints_) {
      if (!entry.owner.expired()) ++stats.endpoints;
    }
  }
  {
    std::lock_guard<std::mutex> lock(waiters_mutex_);
    for (const auto& entry : waiters_) {
      if (entry.owner.expired()) continue;
      ++stats.callbacks;
      if (entry.drainable) ++stats.drain_pending;
    }
  }
  return stats;
}

std::vector<std::shared_ptr<InstanceState>> LiveInstances() {
  std::vector<std::shared_ptr<InstanceState>> live;
  std::lock_guard<std::mutex> lock(LiveMutex());
  auto& table = LiveTable();
  auto out = table.begin();
  for (auto it = table.begin(); it != table.end(); ++it) {
    if (auto locked = it->lock()) {
      live.push_back(std::move(locked));
      *out++ = std::move(*it);
    }
  }
  table.erase(out, table.end());
  return live;
}

void ShutdownAllInstances(std::chrono::milliseconds budget) {
  const InstanceDeadline deadline = std::chrono::steady_clock::now() + budget;
  // 串行驱动、共享同一绝对截止时间：总耗时约等于最慢的那个 handler，
  // 而不是实例数 × 预算。已过期的实例立即转 kStopped。
  for (auto& instance : LiveInstances()) {
    instance->ShutdownUntil(deadline);
  }
}

bool AllInstancesStopped() {
  for (auto& instance : LiveInstances()) {
    if (!instance->Stopped()) return false;
  }
  return true;
}

std::shared_ptr<InstanceState> DefaultInstanceState() {
  std::lock_guard<std::mutex> lock(DefaultMutex());
  auto& state = DefaultState();
  if (!state) state = InstanceState::Create(std::string());
  return state;
}

void ResetDefaultInstanceState() {
  std::shared_ptr<InstanceState> old;
  {
    std::lock_guard<std::mutex> lock(DefaultMutex());
    old = std::move(DefaultState());
  }
  // 在锁外释放：若这是最后一个引用，析构会去拿登记表的锁。
  old.reset();
}

}  // namespace detail
}  // namespace firefly
