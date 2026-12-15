#include "core/injection.h"
#include "core/registry.h"
#include "core/transport.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "backends/nng/registry.h"
#include "core/backend_access.h"
#include "core/domain.h"
#include "firefly/common/log.h"

namespace firefly {
namespace detail {
namespace {

using discovery::Registry;

// 域 → 发现中心。这里刻意只存弱引用：最后一个 Runtime 释放后 Registry 析构
// 并 Stop，端口随之释放（别的进程才能接任）；之后再创建同名域会重新
// bind/dial。存强引用会让端口活到进程结束，与「实例生命周期」冲突。
std::mutex g_domains_mutex;
std::map<std::string, std::weak_ptr<Registry>> g_domains;

std::mutex g_assembly_mutex;
DiscoveryConfig g_discovery_config;
std::shared_ptr<InjectionContext> g_default_ctx;

// 域租约：还有几个 Runtime 在使用该域。归零时显式停发现中心，端口才会释放。
std::mutex g_lease_mutex;
std::map<std::string, int> g_leases;

// 解析失败时退回默认域默认端口：Init() 的契约是「恒返回 true」，而非法配置
// 已经在解析处记了错误。显式 Runtime 走 MakeInjection，那里会把失败返回给
// 调用方，不会静默降级。
ResolvedDomain FallbackDomain() {
  ResolvedDomain domain;
  domain.name.clear();
  domain.rep_url = kDefaultDiscoveryRepUrl;
  domain.pub_url = kDefaultDiscoveryPubUrl;
  return domain;
}

// 调用前持有 g_assembly_mutex。
void BootstrapLocked() {
  DomainRequest request;
  request.domain = g_discovery_config.domain;
  request.discovery_rep_url = g_discovery_config.rep_url;
  request.discovery_pub_url = g_discovery_config.pub_url;
  ResolvedDomain resolved;
  std::string error;
  if (!ResolveDomain(request, &resolved, &error)) {
    FY_ERROR("firefly: %s; falling back to the default domain", error.c_str());
    resolved = FallbackDomain();
  }
  auto registry = RegistryForDomain(resolved, &error);
  if (!registry) {
    FY_ERROR("firefly: %s; falling back to the default domain", error.c_str());
    resolved = FallbackDomain();
    registry = RegistryForDomain(resolved, &error);
  }
  auto ctx = std::make_shared<InjectionContext>();
  ctx->endpoints = DefaultEndpointFactory();
  ctx->registry = std::move(registry);
  ctx->domain = resolved.name;
  ctx->state = DefaultInstanceState();
  g_default_ctx = std::move(ctx);
}

}  // namespace

void ConfigureDiscovery(const DiscoveryConfig& config) {
  std::lock_guard<std::mutex> lock(g_assembly_mutex);
  if (!config.domain.empty()) g_discovery_config.domain = config.domain;
  if (!config.rep_url.empty()) g_discovery_config.rep_url = config.rep_url;
  if (!config.pub_url.empty()) g_discovery_config.pub_url = config.pub_url;
}

void BootstrapDefaultInjection() {
  std::lock_guard<std::mutex> lock(g_assembly_mutex);
  BootstrapLocked();
}

void ResetDefaultInjection() {
  std::shared_ptr<InjectionContext> old;
  {
    std::lock_guard<std::mutex> lock(g_assembly_mutex);
    old = std::move(g_default_ctx);
  }
  // 最后一个引用在这里消失：Registry 析构 → Stop → 端口释放。
  if (old && old->registry) old->registry->Clear();
}

std::shared_ptr<InjectionContext> DefaultInjection() {
  std::lock_guard<std::mutex> lock(g_assembly_mutex);
  if (!g_default_ctx) BootstrapLocked();
  return g_default_ctx;
}

std::shared_ptr<InjectionContext> ResolveInjection(
    const std::shared_ptr<InjectionContext>& ctx) {
  // 三项齐全时直接返回：显式实例不依赖默认组装，也就不会因为"顺手"创建
  // 默认域而把默认端口占掉（那会让同进程的默认域实例无法换用显式地址）。
  if (ctx && ctx->endpoints && ctx->registry && ctx->state) return ctx;
  auto defaults = DefaultInjection();
  auto resolved = std::make_shared<InjectionContext>();
  resolved->endpoints =
      (ctx && ctx->endpoints) ? ctx->endpoints : defaults->endpoints;
  resolved->registry =
      (ctx && ctx->registry) ? ctx->registry : defaults->registry;
  resolved->domain = (ctx && !ctx->domain.empty()) ? ctx->domain : defaults->domain;
  resolved->state = (ctx && ctx->state) ? ctx->state : defaults->state;
  return resolved;
}

std::shared_ptr<IEndpointFactory> DefaultEndpointFactory() {
  static auto factory = MakeNngEndpointFactory();
  return factory;
}

std::shared_ptr<IRegistry> DefaultRegistry() {
  return DefaultInjection()->registry;
}

std::shared_ptr<IRegistry> MakeNngRegistry() { return DefaultRegistry(); }

std::shared_ptr<IRegistry> RegistryForDomain(const ResolvedDomain& domain,
                                             std::string* error) {
  std::lock_guard<std::mutex> lock(g_domains_mutex);
  auto it = g_domains.find(domain.name);
  if (it != g_domains.end()) {
    if (auto live = it->second.lock()) {
      // 同一域在一个进程内只能有一对地址：否则「域」就不再是隔离单位。
      if (live->rep_url() != domain.rep_url ||
          live->pub_url() != domain.pub_url) {
        if (error != nullptr) {
          *error = "domain '" + domain.name + "' is already bound to " +
                   live->rep_url() + " / " + live->pub_url() +
                   "; one domain can only use one pair of addresses";
        }
        return nullptr;
      }
      return live;
    }
    g_domains.erase(it);  // 上一个实例已释放，按新地址重建
  }
  auto created =
      std::make_shared<Registry>(domain.name, domain.rep_url, domain.pub_url);
  g_domains.emplace(domain.name, created);
  return created;
}

std::shared_ptr<InjectionContext> MakeInjection(const ResolvedDomain& domain,
                                                std::shared_ptr<InstanceState> state,
                                                std::string* error) {
  auto registry = RegistryForDomain(domain, error);
  if (!registry) return nullptr;
  auto ctx = std::make_shared<InjectionContext>();
  ctx->endpoints = DefaultEndpointFactory();
  ctx->registry = std::move(registry);
  ctx->domain = domain.name;
  ctx->state = std::move(state);
  AcquireDomainLease(domain.name);
  return ctx;
}

void AcquireDomainLease(const std::string& domain) {
  std::lock_guard<std::mutex> lock(g_lease_mutex);
  ++g_leases[domain];
}

void ReleaseDomainLease(const std::string& domain) {
  std::shared_ptr<Registry> to_stop;
  {
    std::lock_guard<std::mutex> lock(g_lease_mutex);
    auto it = g_leases.find(domain);
    if (it == g_leases.end()) return;
    if (--it->second > 0) return;
    g_leases.erase(it);
    std::lock_guard<std::mutex> domains(g_domains_mutex);
    auto live = g_domains.find(domain);
    if (live != g_domains.end()) {
      to_stop = live->second.lock();
      g_domains.erase(live);
    }
  }
  // 锁外停：Clear() 会 join 发现线程，持锁会与查询/注册路径互锁。
  if (to_stop) to_stop->Clear();
}

}  // namespace detail
}  // namespace firefly
