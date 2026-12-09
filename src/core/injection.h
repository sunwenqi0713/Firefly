#ifndef FIREFLY_CORE_INJECTION_H_
#define FIREFLY_CORE_INJECTION_H_

// ===========================================================================
// 默认组装与注入载体（detail 层）
// ===========================================================================
// 每个 Runtime 持有一个 InjectionContext：端点工厂 + 该域的发现中心 + 域名。
// Core 只经 ResolveInjection(ctx) 取得补齐后的依赖，不自行选择后端。
// 进程门面 Init/Clear 操作的是「默认域」的那一个上下文；显式 Runtime 各自
// 组装，互不影响。测试可传入部分或全部注入字段覆盖默认后端。
// ===========================================================================

#include <memory>
#include <string>

#include "core/domain.h"
#include "core/instance_state.h"

namespace firefly {
namespace detail {

struct IEndpointFactory;
class IRegistry;

// 注入载体。字段为空时由 ResolveInjection 从默认组装补齐。
struct InjectionContext {
  std::shared_ptr<IEndpointFactory> endpoints;
  std::shared_ptr<IRegistry> registry;
  // 该组装所属的通信域（空串 = 默认域）。日志与诊断靠它区分实例。
  std::string domain;
  // 该组装所属实例的状态（所有权、关停阶段、节点名表）。四个 Core 与 Node
  // 都从这里取；为空时 ResolveInjection 补默认实例的状态。
  std::shared_ptr<InstanceState> state;
};

// 默认域配置；须在首次 Init/Start 前设置。空串表示保留当前值。
struct DiscoveryConfig {
  std::string domain;
  std::string rep_url;
  std::string pub_url;
};
void ConfigureDiscovery(const DiscoveryConfig& config);

void BootstrapDefaultInjection();
void ResetDefaultInjection();
// 默认实例的注入载体；惰性组装。Clear 之后再次调用会得到新的上下文。
std::shared_ptr<InjectionContext> DefaultInjection();
std::shared_ptr<InjectionContext> ResolveInjection(
    const std::shared_ptr<InjectionContext>& ctx);

std::shared_ptr<IEndpointFactory> DefaultEndpointFactory();

// 默认域当前使用的注册中心（等价于 DefaultInjection()->registry）。惰性引导
// 默认组装；Clear 后再取会得到一个新的实例。
std::shared_ptr<IRegistry> DefaultRegistry();

// 取（或创建）某域的发现中心：同域共享同一实例，最后一个持有者释放时实例
// 析构、端点关闭、端口释放。地址与本进程已有实例不一致，或创建失败时返回
// nullptr 并写 *error。
std::shared_ptr<IRegistry> RegistryForDomain(const ResolvedDomain& domain,
                                             std::string* error);

// 按给定域与实例状态组装一份独立上下文（Runtime 用）。失败返回 nullptr 并
// 写 *error。state 必须非空：实例状态是关停与查重的唯一依据。
// 成功时自动取得一份该域的租约，调用方关停时必须配 ReleaseDomainLease。
std::shared_ptr<InjectionContext> MakeInjection(const ResolvedDomain& domain,
                                                std::shared_ptr<InstanceState> state,
                                                std::string* error);

// 域租约：标记「还有实例在使用这个域」。计数归零时显式停止该域的发现中心并
// 释放端口。不能只靠 shared_ptr 引用计数——Node 与端点也持有 registry，
// 纯引用计数会让端口活到最后一个句柄，违背「实例独占端口最终释放」。
void AcquireDomainLease(const std::string& domain);
void ReleaseDomainLease(const std::string& domain);

}  // namespace detail
}  // namespace firefly

#endif  // FIREFLY_CORE_INJECTION_H_
