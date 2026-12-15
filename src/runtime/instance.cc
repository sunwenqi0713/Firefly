#include "firefly/runtime.h"

#include <atomic>
#include <utility>

#include "core/domain.h"
#include "core/injection.h"
#include "core/instance_state.h"
#include "core/shutdown_manager.h"
#include "firefly/common/log.h"

namespace firefly {
namespace {

RuntimeState MapPhase(detail::InstancePhase phase) {
  switch (phase) {
    case detail::InstancePhase::kRunning:
      return RuntimeState::kRunning;
    case detail::InstancePhase::kStopping:
      return RuntimeState::kStopping;
    case detail::InstancePhase::kDraining:
      return RuntimeState::kDraining;
    case detail::InstancePhase::kStopped:
      return RuntimeState::kStopped;
  }
  return RuntimeState::kStopped;
}

}  // namespace

const char* ToString(RuntimeState state) {
  switch (state) {
    case RuntimeState::kRunning:
      return "running";
    case RuntimeState::kStopping:
      return "stopping";
    case RuntimeState::kDraining:
      return "draining";
    case RuntimeState::kStopped:
      return "stopped";
  }
  return "unknown";
}

struct Runtime::Impl {
  std::string domain;
  std::chrono::milliseconds drain_budget{2000};
  std::shared_ptr<detail::InjectionContext> ctx;
  std::shared_ptr<detail::InstanceState> state;
  // 域租约只能归还一次；重复 Shutdown 与析构都可能走到这里。
  std::atomic<bool> lease_released{false};

  void ReleaseLease() {
    if (lease_released.exchange(true)) return;
    // 先松开本实例对发现中心的引用，再归还租约：租约归零是「停发现中心」
    // 的唯一信号，而端口能否释放取决于引用与租约两者都不再持有。
    ctx.reset();
    detail::ReleaseDomainLease(domain);
  }
};

Runtime::Runtime() : impl_(new Impl) {}

Runtime::~Runtime() {
  // 未显式关停时按默认预算收尾：实例的析构必须留下干净状态（端口、注册记录）。
  if (impl_ && impl_->state) Shutdown();
}

Result<std::shared_ptr<Runtime>> Runtime::Create(const RuntimeOptions& options) {
  using R = Result<std::shared_ptr<Runtime>>;
  // 幂等的进程级初始化（日志、信号通路）。显式实例不要求先调 Init()。
  if (!runtime::ShutdownManager::instance().Init(nullptr)) {
    return R{nullptr, ErrorCode::kTransport,
             "Runtime::Create: process runtime initialization failed"};
  }

  detail::DomainRequest request;
  request.domain = options.domain;
  request.discovery_rep_url = options.discovery_rep_url;
  request.discovery_pub_url = options.discovery_pub_url;
  detail::ResolvedDomain resolved;
  std::string error;
  if (!detail::ResolveDomain(request, &resolved, &error)) {
    return R{nullptr, ErrorCode::kInvalidConfig, "Runtime::Create: " + error};
  }

  auto state = detail::InstanceState::Create(resolved.name);
  auto ctx = detail::MakeInjection(resolved, state, &error);
  if (!ctx) {
    return R{nullptr, ErrorCode::kInvalidConfig, "Runtime::Create: " + error};
  }

  auto runtime = std::shared_ptr<Runtime>(new Runtime);
  runtime->impl_->domain = resolved.name;
  if (options.drain_budget.count() > 0) {
    runtime->impl_->drain_budget = options.drain_budget;
  }
  runtime->impl_->ctx = std::move(ctx);
  runtime->impl_->state = std::move(state);
  FY_INFO("runtime[%s] created%s%s", runtime->impl_->state->id().c_str(),
          runtime->impl_->domain.empty() ? "" : " domain=",
          runtime->impl_->domain.c_str());
  return R{runtime, ErrorCode::kOk, ""};
}

const std::string& Runtime::domain() const { return impl_->domain; }

RuntimeState Runtime::state() const {
  if (!impl_ || !impl_->state) return RuntimeState::kStopped;
  return MapPhase(impl_->state->phase());
}

bool Runtime::OK() const { return impl_ && impl_->state && impl_->state->AcceptingWork(); }

Result<std::unique_ptr<Node>> Runtime::CreateNode(
    const std::string& node_name, const std::string& name_space) const {
  if (!impl_ || !impl_->ctx) {
    return {nullptr, ErrorCode::kNotReady, "Runtime::CreateNode: runtime is gone"};
  }
  return firefly::CreateNode(node_name, name_space, impl_->ctx);
}

void Runtime::Shutdown() {
  if (!impl_ || !impl_->state) return;
  Shutdown(impl_->drain_budget);
}

void Runtime::Shutdown(std::chrono::milliseconds budget) {
  if (!impl_ || !impl_->state) return;
  if (budget.count() <= 0) budget = impl_->drain_budget;
  // 状态机自己保证幂等与「截止时间只能缩短」：重复调用取更早的截止时间。
  impl_->state->Shutdown(budget);
  impl_->ReleaseLease();
}

bool Runtime::WaitForStopped() {
  if (!impl_ || !impl_->state) return true;
  return impl_->state->WaitForStoppedUntil((detail::InstanceDeadline::max)());
}

bool Runtime::WaitForStoppedFor(std::chrono::milliseconds timeout) {
  if (!impl_ || !impl_->state) return true;
  return impl_->state->WaitForStopped(timeout);
}

}  // namespace firefly
