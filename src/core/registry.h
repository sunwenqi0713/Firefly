#ifndef FIREFLY_CORE_REGISTRY_H_
#define FIREFLY_CORE_REGISTRY_H_

// ===========================================================================
// 发现层 / 注册中心契约（Core ↔ 后端 Registry）
// ===========================================================================
// IRegistry 与记录模型只存在于 Core 内部：公共 API 不暴露 Registry 方法，
// 也不暴露任何 nng 类型。默认实现由构建开关选中的后端注入 object 提供
// （FIREFLY_WITH_NNG=ON 为 NNG，OFF 为内存）；两种后端实现同一组契约。
// ===========================================================================

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "firefly/common/types.h"

namespace firefly {
namespace detail {

// 绝对时间点，与 transport.h 的 Deadline 同一类型（重复别名合法）。
// 发现查询与数据连接共用一份预算，见 Query 的 deadline 参数。
using Deadline = std::chrono::steady_clock::time_point;

// 注册对象类型：writer(发布者)/reader(订阅者)/service(服务)。
enum class RegistryKind { kWriter, kReader, kService };

// 端点地址的不透明句柄：公共 API 只传递 shared_ptr，用户无法构造/解析 URL。
// DebugString() 仅供日志与诊断，不得用作控制流输入。
class EndpointId {
 public:
  const std::string& Url() const noexcept { return url_; }  // detail-only
  std::string DebugString() const;

 private:
  friend std::shared_ptr<const EndpointId> MakeEndpointId(const std::string&);
  explicit EndpointId(std::string url) : url_(std::move(url)) {}
  std::string url_;
};

std::shared_ptr<const EndpointId> MakeEndpointId(const std::string& url);

// 注册表变更事件：端点地址以不透明句柄传递。
struct RegistryEvent {
  RegistryKind kind;
  std::string name;
  std::shared_ptr<const EndpointId> endpoint;  // reader 为空串占位
  bool added;
};

// ---------------- 发现层记录模型（第 3 批契约）----------------
// EndpointRecord{id, kind, name, backend, address} 是一次注册的不可变快照：
//   id      —— 注册成功返回的不透明整数句柄（EndpointRecordId），注销只认它；
//              同一次注册在 Watch 快照与 Query 结果里 id 不变。
//   kind/name —— 发现键；同一 kind+name 下允许多条记录（多 Writer、多 Reader、
//              多 Service 实例并存），Query 必须全部返回，不得相互覆盖。
//   backend —— 数据面后端标识（如 "nng"/"memory"/"fake"）。Core 注册时写入
//              自己 IEndpointFactory::BackendName()，并在 Query/Has/Watch 用
//              同一标识过滤；空串表示不过滤（旧路径与测试用）。缺字段的旧
//              记录由 Registry 按自身默认后端补齐，所以旧版进程注册的端点仍
//              能被同名后端的新版 Core 看见。
//   address —— 监听地址串；Reader 没有监听地址时以空串占位独立登记，不能被
//              同通道其他 Reader 的占位记录合并，删除其中一个不影响其余。
// 注意区分两个 id：本记录的 EndpointRecordId 是“注册句柄”；已有的 EndpointId
// 类是“地址不透明句柄”（RegistryEvent::endpoint），仅用于日志/诊断与 Core 内
// 部 dial，不参与注销。
//
// Watch(kind, name, cb) 的快照语义：
//   1) 注册回调与计算初始快照在同一个串行化域内完成，回调先收到一份一致的
//      当前记录集合（按 id 排序），不会漏掉注册之前已存在的记录；
//   2) 之后该键任何 Register/Unregister 都会再次以“该键的完整当前快照”派发；
//   3) 回调内禁止调用任何 IRegistry 方法（派发持有内部串行锁）；回调不得抛
//      出异常。Unwatch 后不再派发。
// Follower 补充契约（P1 修复）：Watch 的初始快照由 IRegistry 实现负责从
// Primary 对账，不能只依赖本进程启动后收到的 PUB 广播。
//
// Clear()/生命周期：Clear 幂等，清空所有记录与 Watch 订阅；Clear 之后到达的
// 迟到 Unregister(id) 为 no-op 并返回 true；再次 Register/Watch 可以重启发现
// 中心，且不得看到 Clear 之前的任何旧记录。Clear 同时停掉注册中心的工作线程
// 与监听端点；Register 失败不得留下线程或监听器。
//
// 线协议兼容：注册/注销命令与广播在末尾追加可选 id/backend 字段；旧版进程
// 忽略新增字段，新版进程对缺失字段按 kind+name+address 派生稳定的兼容 id，
// 且对 4 字段旧请求保留 "OK\n" 响应。新旧混跑时地址与 FFRP 帧格式均不变。
using EndpointRecordId = std::uint64_t;

// 注册中心持有的单条端点记录。Register 入参允许 id==0、backend 为空，由
// Registry 分配 id 并填入默认 backend；其余字段由调用方给出。
struct EndpointRecord {
  EndpointRecordId id = 0;
  RegistryKind kind = RegistryKind::kWriter;
  std::string name;
  std::string backend;
  std::string address;
};

using WatchCallback =
    std::function<void(const std::vector<EndpointRecord>& snapshot)>;

// 发现查询结果：必须能区分「查询成功但没有记录」与「查询本身失败」，否则
// Client 无法把"服务确实不存在"和"发现层超时/不可达"分开上报。
enum class QueryStatus {
  kOk,          // 权威快照：records 是当前全部（可能为空）
  kTimeout,     // 在 deadline 之前没有拿到结果
  kUnavailable  // 注册中心不可达，或响应无法解析
};

struct QueryResult {
  QueryStatus status = QueryStatus::kOk;
  std::vector<EndpointRecord> records;
};

// ---------------- 注册中心诊断计数 ----------------
// 只统计实现方能真正观测到的事件；观测不到的类别宁可留 0，也不给近似值。
// - records：快照时刻本实例持有的记录数（含从远端广播/对账补充的记录）。
// - registered / unregistered：本实例成功落表、移除的累计条数。
// - query_ok / query_failed：`IRegistry::Query` 的结局计数；failed 覆盖
//   kTimeout 与 kUnavailable 两种失败。Watch 内部的初始快照查询与定期对账
//   不在此列，它们各自有计数。
// - watch_dispatched：向订阅者成功派发的快照次数（初始快照也计一次/每订阅者）。
// - reconcile_ok / reconcile_failed：Follower 对账轮次的结局（主实例恒为 0）。
// - probe_failed：Follower 失联探活失败的轮数（主实例恒为 0）。探活不走
//   `Query`，因此不计入 query_failed；它只反映"主实例这一轮没应答"，成功
//   的轮次不计数。
// - elections / replayed：因失联而当选的次数（首次启动即为主实例不计）与
//   当选后重发的本地记录条数。
// 「断连」在本层没有独立信号：只能通过远端交互失败（query_failed /
// reconcile_failed / probe_failed）间接观察，故不单独设字段。
//
// 重置时机：计数属于注册中心实例。`Clear()`/`Stop()` 清空记录时一并归零；
// 单次查询、单轮对账都不重置。
struct RegistryStats {
  std::uint64_t records = 0;
  std::uint64_t registered = 0;
  std::uint64_t unregistered = 0;
  std::uint64_t query_ok = 0;
  std::uint64_t query_failed = 0;
  std::uint64_t watch_dispatched = 0;
  std::uint64_t reconcile_ok = 0;
  std::uint64_t reconcile_failed = 0;
  std::uint64_t probe_failed = 0;
  std::uint64_t elections = 0;
  std::uint64_t replayed = 0;
  // 因登记方连接断开而回收的记录条数（仅主实例会递增）。
  std::uint64_t reclaimed = 0;
};

// ---------------- IRegistry ----------------
class IRegistry {
 public:
  virtual ~IRegistry() = default;
  // 成功返回非零 id；失败返回 0。注册不替换已有记录。失败原因用
  // StartFailure() 区分：域冲突是 kInvalidConfig，其余折叠为普通失败。
  virtual EndpointRecordId Register(const EndpointRecord& record) = 0;
  // 按 id 精确注销；Clear 后的迟到调用返回 true 且不做任何事。
  virtual bool Unregister(EndpointRecordId id) = 0;
  // 按 kind+name 返回记录；backend 为空串表示不过滤。deadline 是绝对时间点，
  // 与随后的连接/发送/接收共用同一份预算：到期返回 kTimeout，不可达返回
  // kUnavailable，两者都不得折叠成"没有记录"。
  virtual QueryResult Query(RegistryKind kind, const std::string& name,
                            const std::string& backend = std::string(),
                            Deadline deadline = Deadline::max()) = 0;
  // 按 kind+name 判断存在性；backend 非空时只统计该后端的记录。
  virtual bool Has(RegistryKind kind, const std::string& name,
                   const std::string& backend = std::string()) = 0;
  // 注册即回传当前一致快照（backend 非空时只含该后端的记录），此后该键
  // 每次变更再回传该订阅者视角的完整快照。backend 与 Query/Has 同一规则。
  virtual int Watch(RegistryKind kind, const std::string& name,
                    const std::string& backend, WatchCallback&& cb) = 0;
  virtual void Unwatch(int id) = 0;
  // 幂等：停线程/监听器，清空记录与订阅；可再次 Register/Watch 重启。
  virtual void Clear() = 0;
  // 诊断计数快照。默认实现返回全零：观测不到的实现如实返回 0，不得伪造。
  // 计数只增不减，`Clear()`/`Stop()` 之后归零（见 RegistryStats 注释）。
  virtual RegistryStats Stats() { return RegistryStats{}; }
  // 注册中心「起不来」的原因，只在 Register 返回 0 之后有意义。
  // 域冲突（同一地址已被另一个域的主实例占用，或命名域遇到不理解域声明的
  // 主实例）返回 kInvalidConfig，并把「该地址属于哪个域」写进 detail；其余
  // 失败保持 kOk，由 Register 的返回值本身表达。
  // 允许按实例记忆而不是逐次传入，是因为域冲突是实例级属性：一旦判定，本
  // 实例此后每次注册都以同一原因失败，不存在"这一次失败那一次成功"。
  virtual ErrorCode StartFailure(std::string* detail = nullptr) const {
    (void)detail;
    return ErrorCode::kOk;
  }
};

// 注册失败 → 公开错误码。域冲突必须原样上报（kInvalidConfig + 对方域名），
// 否则调用方拿到的只是"注册没成功"，会当成传输抖动重试，等于静默混域；
// 其余失败仍折叠为 kTransport（映射表见 docs/architecture/contracts.md）。
inline ErrorCode MapRegisterFailure(const IRegistry& registry,
                                    std::string* detail) {
  const ErrorCode code = registry.StartFailure(detail);
  return code == ErrorCode::kOk ? ErrorCode::kTransport : code;
}

}  // namespace detail
}  // namespace firefly

#endif  // FIREFLY_CORE_REGISTRY_H_
