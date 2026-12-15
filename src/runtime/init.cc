#include "firefly/init.h"

#include <atomic>

#include "core/injection.h"
#include "core/instance_state.h"
#include "core/shutdown_manager.h"
#include "firefly/common/log.h"

namespace firefly {
namespace {

// 默认实例的域租约状态：Init 只取得一次，Clear 归还一次。Init 是幂等的，
// 不能用 once_flag——Clear 之后要求能重新 Init。
std::atomic<bool> g_default_leased{false};

}  // namespace

bool Init(const char* binary_name) {
  bool ok = runtime::ShutdownManager::instance().Init(binary_name);
  if (!ok) {
    return false;
  }
  // 运行时入口一次组装默认端点工厂 + 该域的 Registry；Core 只接收已解析依赖。
  detail::BootstrapDefaultInjection();
  if (!g_default_leased.exchange(true)) {
    // 默认实例与显式 Runtime 一样持有一份域租约：Clear 时它会归还，
    // 发现中心的端口才能被别的进程接任。
    auto ctx = detail::DefaultInjection();
    if (ctx) detail::AcquireDomainLease(ctx->domain);
  }
  // 注册中心惰性启动：第一次 Register/Query/Watch 时才真正 bind/dial
  return true;
}

bool OK() { return runtime::ShutdownManager::instance().OK(); }

bool IsShutdown() { return runtime::ShutdownManager::instance().IsShutdown(); }

void Shutdown() {
  // 只置进程标志、不级联（ADR-0010 第 14 条）：程序内调用常被用来安排关停
  // 顺序，级联会夺走顺序控制权。信号路径才级联。
  runtime::ShutdownManager::instance().RequestShutdown();
}

void WaitForShutdown() { runtime::ShutdownManager::instance().WaitForShutdown(); }

bool WaitForShutdownFor(std::chrono::milliseconds timeout) {
  return runtime::ShutdownManager::instance().WaitForShutdownFor(timeout);
}

void Clear() {
  auto ctx = detail::DefaultInjection();
  auto state = ctx ? ctx->state : nullptr;
  if (state) {
    // 1) 走完整的实例关停：拒绝新建 → 停止派发 → 排空 RPC handler。
    state->Shutdown(detail::kDefaultDrainBudget);
    // 2) 兼容既有 Clear 契约：还要等「调用时刻已在途」的订阅回调返回。
    //    订阅回调不是 drainable（没有等待方），排空阶段不等它；这里用同一
    //    截止时间再补一次等待，不额外延长关停预算。
    state->WaitForAllCallbacks(state->deadline());
  }
  if (g_default_leased.exchange(false) && ctx) {
    detail::ReleaseDomainLease(ctx->domain);
  }
  detail::ResetDefaultInjection();      // 停默认 Registry 并清空默认组装
  detail::ResetDefaultInstanceState();  // 下一次 Init 拿到全新实例状态
  // 仍挂在进程级等待点上的端点（早于实例状态引入的路径）一并收口。
  runtime::ShutdownManager::instance().WaitForInFlightCallbacks();
  runtime::ShutdownManager::instance().Clear();
  FY_INFO("firefly runtime cleared");
}

}  // namespace firefly
