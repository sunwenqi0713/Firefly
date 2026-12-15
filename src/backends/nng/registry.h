#ifndef FIREFLY_DETAIL_DISCOVERY_H_
#define FIREFLY_DETAIL_DISCOVERY_H_

// ===========================================================================
// 注册中心（detail 层）
// ===========================================================================
// 本文件已从公共边界 firefly/discovery.h 移入 detail/：用户代码不得依赖
// Registry::Register/Unregister/List/Subscribe，也不得构造/解析端点地址。
// 测试可以通过 detail 路径 include（这是测试的特权）。
// 依赖方向：backends/nng/registry.h -> core/registry.h；公共头只经
// endpoint_api.h 依赖 core/{transport,registry,injection}.h，不会传递包含本文件
// 或 Registry 定义。
// 线程安全契约：
//   - Start/Stop 由 start_mutex_ 保护；Register/Unregister/List/Has 经
//     data_mutex_（主）或 req_mutex_（从）串行化；Subscribe/Unsubscribe
//     由 sub_mutex_ 保护。上述公共方法均可从多线程并发调用（@threadsafe）。
//   - 订阅回调在 sub_mutex_ 持有期间派发（NotifyLocal）。契约：禁止在订阅
//     回调内调用 Subscribe/Unsubscribe/Stop —— 会自锁死锁。派发回调不得抛出。
// ===========================================================================

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/registry.h"

namespace firefly {
namespace discovery {

// 兼容别名：Kind/Event 的定义已上提到 core/registry.h。
using Kind = firefly::detail::RegistryKind;
using Event = firefly::detail::RegistryEvent;
using firefly::detail::Deadline;
using firefly::detail::EndpointId;
using firefly::detail::EndpointRecord;
using firefly::detail::EndpointRecordId;
using firefly::detail::IRegistry;
using firefly::detail::MakeEndpointId;
using firefly::detail::QueryResult;
using firefly::detail::QueryStatus;
using firefly::detail::RegistryKind;
using firefly::detail::RegistryStats;
using firefly::detail::WatchCallback;

const char* KindToString(Kind k);

// 轻量注册中心客户端（每个通信域一个实例；detail 层由 NngRegistry 适配成
// IRegistry）。域与地址在构造时确定，之后冻结，不能改：
// - 第一个成功 bind 的进程为主注册中心（REP 服务端 + PUB 广播）；
// - 其余进程为从实例（REQ 查询/注册 + SUB 接收广播）；
// - 空域名表示默认域，请求不带域声明行，与旧版线协议逐字节一致。
// 实现见同目录 registry*.cc（基于 NNG）。记录模型与 Watch 快照语义见
// core/registry.h 的 IRegistry 契约注释；Stop 保留给发现层单测与 Clear 使用。
class Registry final : public IRegistry {
 public:
  // 地址必须已解析完毕（空串会按默认端口补齐，仅用于默认域）。
  Registry(std::string domain, std::string rep_url, std::string pub_url);
  ~Registry() override;

  // 实现细节（定义于 registry.cc），仅用于 pimpl
  struct Impl;

  Registry(const Registry&) = delete;
  Registry& operator=(const Registry&) = delete;

  /// @brief 本实例所属的通信域名（空串为默认域）。
  const std::string& domain() const;
  /// @brief 冻结后的发现 REP 地址。
  const std::string& rep_url() const;
  /// @brief 冻结后的发现 PUB 地址。
  const std::string& pub_url() const;

  // 启动注册中心（幂等；失败返回 false，不抛出）
  bool Start();
  // 停止注册中心：退出服务线程并关闭所有内部 socket
  void Stop();

  // IRegistry 记录模型
  EndpointRecordId Register(const EndpointRecord& record) override;
  bool Unregister(EndpointRecordId id) override;
  QueryResult Query(RegistryKind kind, const std::string& name,
                    const std::string& backend = std::string(),
                    Deadline deadline = Deadline::max()) override;
  bool Has(RegistryKind kind, const std::string& name,
           const std::string& backend = std::string()) override;
  int Watch(RegistryKind kind, const std::string& name,
            const std::string& backend, WatchCallback&& cb) override;
  void Unwatch(int id) override;
  void Clear() override { Stop(); }
  RegistryStats Stats() override;
  ErrorCode StartFailure(std::string* detail = nullptr) const override;

 private:
  // 角色装配（定义于 registry.cc）：调用方必须已持有 start_mutex_。
  // kAddressInUse 表示端口被别的实例占着，是“可以去当从实例”的正常分支；
  // kFailed 表示绑定本身出错，Start 应当失败而不是降级。
  enum class RoleResult { kPrimary, kAddressInUse, kFailed };
  RoleResult StartAsPrimaryLocked();
  bool StartAsFollowerLocked();
  // 从实例失联检测与竞选：探活失败到阈值后尝试抢占端口，抢到即接任。
  void RunCampaignLoop();
  // 从实例启动时的域校验：主实例属于别的域（端口碰撞）或旧版主实例不理解
  // 域声明时返回 false，调用方据此让 Start 失败。
  bool ProbeDomainLocked();
  // 把本进程登记过的记录重发给当前主实例（幂等），用于主实例换代后的收敛。
  void ResyncLocalRecords();
  // 退出从实例角色（停 SUB 线程、关 req/sub），只由竞选线程在抢到端口后调用。
  void StopFollowerLocked();

  std::unique_ptr<Impl> impl_;
};

}  // namespace discovery
}  // namespace firefly

#endif  // FIREFLY_DETAIL_DISCOVERY_H_
