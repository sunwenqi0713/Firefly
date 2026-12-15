#ifndef FIREFLY_BACKENDS_NNG_REGISTRY_INTERNAL_H_
#define FIREFLY_BACKENDS_NNG_REGISTRY_INTERNAL_H_

// NNG 发现实现内部共享声明：registry*.cc 各翻译单元共用的常量、数据模型、
// 内部辅助函数与 Registry::Impl 定义。本头不对外安装，只在
// src/backends/nng/ 内使用。

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nng/nng.h>

#include "backends/nng/registry.h"

namespace firefly {
namespace discovery {

// 2.1 阶段 B：REP 连接归属。
// pipe 事件回调运行在 NNG 自己的任务上下文里，不能调用任何 NNG 函数
// （会与 socket 锁重入死锁），也不适合在这里分配内存或阻塞。因此回调只做
// 两处原子自增加一次定长环写入；队列满时置 lost，REP 线程放弃本轮回收。
// 策略是"宁可残留一条记录，也不误删别人的记录"：漏掉的 REMOVE 还能靠
// 从实例的定时重同步补回来，误删则会让活着的端点从发现里消失。
constexpr std::size_t kPipeEventCapacity = 64;
struct PipeEvent {
  std::uint32_t pipe = 0;
  std::uint32_t seq = 0;
  bool removed = false;
};

struct WatchEntry {
  int id;
  Kind kind;
  std::string name;
  std::string backend;  // 空串=不过滤；非空时只回传该后端的记录
  WatchCallback cb;
};

// 嵌套类定义（私有，仅在实现中使用）
struct Registry::Impl {
  bool primary = false;
  // 两个线程各有开关：竞选成功时只停从实例，不能把主实例的 REP 线程一起关掉。
  std::atomic<bool> running_{false};
  std::atomic<bool> sub_running_{false};
  // mutable：StartFailure 是 const 方法（IRegistry 契约），但要读这组字段。
  mutable std::mutex start_mutex_;
  // 启动失败的可区分原因（受 start_mutex_ 保护）：域冲突时置 kInvalidConfig，
  // start_detail_ 记「该地址属于哪个域」。Start 成功与每次重试前都清空。
  ErrorCode start_error_ = ErrorCode::kOk;
  std::string start_detail_;

  nng_socket rep_sock_{0};
  nng_socket pub_sock_{0};
  nng_socket req_sock_{0};
  nng_socket sub_sock_{0};

  // 锁序恒为 dispatch_mutex_ → data_mutex_ → sub_mutex_。回调在持有
  // dispatch_mutex_ 时派发，保证 Watch 的初始快照与后续变更顺序一致。
  std::mutex dispatch_mutex_;
  std::mutex data_mutex_;
  std::map<EndpointRecordId, EndpointRecord> records_;
  std::map<std::string, std::set<EndpointRecordId>> by_key_;
  // 本进程自己登记过的 id（从实例重同步用）。与 records_ 分开存放：records_
  // 里的镜像记录属于别的进程，重同步时不能替它们"认领"。
  std::set<EndpointRecordId> local_ids_;
  // 记录 → 到达它的 REP 连接（受 data_mutex_ 保护）。主实例自己 Register
  // 的记录没有归属（不会被连接事件回收）：它们的生命周期归本进程。
  std::map<EndpointRecordId, std::uint32_t> owner_pipe_;
  // 连接事件环：回调是唯一生产者，REP 线程是唯一消费者。
  std::array<PipeEvent, kPipeEventCapacity> pipe_events_{};
  std::atomic<std::uint32_t> pipe_event_write_{0};
  std::atomic<std::uint32_t> pipe_event_read_{0};
  // 事件代际：单调递增且不复位。nng_pipe id 会 wrap 复用，迟到的 REMOVE
  // 必须按代际丢弃，否则会删掉后来同一个 id 上的新记录。
  std::atomic<std::uint32_t> pipe_event_seq_{0};
  std::atomic<bool> pipe_events_lost_{false};
  // 每条连接最近一次 ADD 事件的代际；只由 REP 线程读写，不需要额外加锁。
  std::map<std::uint32_t, std::uint32_t> pipe_last_add_seq_;
  // 修订号（均受 data_mutex_ 保护）：id_revision_ 记录某个 id 最近一次本地
  // 变更；removed_revision_ 记录注销广播（即便本地原本没有该记录），用于
  // 判断远端快照是否陈旧，避免"快照覆盖其后到达的增删"。
  std::uint64_t revision_ = 0;
  std::map<EndpointRecordId, std::uint64_t> id_revision_;
  std::map<EndpointRecordId, std::uint64_t> removed_revision_;
  const std::uint32_t process_tag_ = static_cast<std::uint32_t>(
      std::chrono::steady_clock::now().time_since_epoch().count() &
      0x7fffffffULL);
  std::uint32_t next_local_id_ = 1;

  std::mutex sub_mutex_;
  std::vector<WatchEntry> watches_;
  int next_watch_id_ = 1;

  std::string rep_url;
  std::string pub_url;
  // 通信域名（空串 = 默认域）。构造时确定，之后只读。
  std::string domain;

  std::mutex req_mutex_;

  std::thread rep_thread_;
  std::thread sub_thread_;
  std::thread campaign_thread_;

  // 诊断计数（见 RegistryStats）：只由对应的串行化域持有者递增，读取侧用
  // relaxed 原子量，允许与记录表存在极短的观测偏差。
  std::atomic<std::uint64_t> registered_{0};
  std::atomic<std::uint64_t> unregistered_{0};
  std::atomic<std::uint64_t> query_ok_{0};
  std::atomic<std::uint64_t> query_failed_{0};
  std::atomic<std::uint64_t> watch_dispatched_{0};
  std::atomic<std::uint64_t> reconcile_ok_{0};
  std::atomic<std::uint64_t> reconcile_failed_{0};
  std::atomic<std::uint64_t> probe_failed_{0};
  // 2.1：因失联而当选的次数（首次启动即为主实例不计），以及当选时重放的
  // 本地记录条数。都在竞选线程内递增。
  std::atomic<std::uint64_t> elections_{0};
  std::atomic<std::uint64_t> replayed_{0};
  // 2.1 阶段 B：因连接断开而回收的记录条数（只计主实例主动删的）。
  std::atomic<std::uint64_t> reclaimed_{0};
};

namespace internal {

constexpr char kDefaultBackend[] = "nng";
constexpr int kReqTimeoutMs = 500;
// 从实例的失联检测与竞选（2.1）。探活用 QLIST 查一个不会被注册的名字：
// 无副作用，旧版主实例也支持，成功即为"主实例能应答"。
constexpr char kProbeName[] = "__firefly_registry_probe__";

enum class RemoteStatus { kOk, kTimeout, kUnavailable };

// 记录键与兼容 id。
std::string Key(Kind kind, const std::string& name);
EndpointRecordId LegacyId(Kind kind, const std::string& name,
                          const std::string& address);
bool KindFromString(const std::string& s, Kind* out);
bool ParseIdField(const std::string& text, EndpointRecordId* out);
void CloseSocket(nng_socket& s);

// 记录表、Watch 派发与广播（调用前锁前提见各函数定义处）。
std::vector<EndpointRecord> SnapshotLocked(
    Registry::Impl& impl, Kind kind, const std::string& name,
    const std::string& backend = std::string());
void DispatchLocked(Registry::Impl& impl, Kind kind,
                    const std::string& name);
EndpointRecordId ApplyLocked(Registry::Impl& impl, const EndpointRecord& in,
                             bool added, bool* changed = nullptr,
                             std::uint32_t owner_pipe = 0);
void Broadcast(Registry::Impl& impl, const EndpointRecord& rec, bool added);

// 线协议（主实例命令执行与从实例远端请求/对账）。
std::string Execute(Registry::Impl& impl, const std::string& req,
                    std::uint32_t owner_pipe = 0, bool from_remote = false);
RemoteStatus ExchangeRemote(Registry::Impl& impl, const std::string& line,
                            Deadline deadline, std::string* resp);
std::string RemoteRequest(Registry::Impl& impl, const std::string& line);
RemoteStatus QueryRemote(Registry::Impl& impl, Kind kind,
                         const std::string& name, const std::string& backend,
                         Deadline deadline,
                         std::vector<EndpointRecord>* out);
bool MergeSnapshotLocked(Registry::Impl& impl, Kind kind,
                         const std::string& name, const std::string& backend,
                         const std::vector<EndpointRecord>& remote,
                         std::uint64_t query_revision);
void ReconcileWatches(Registry::Impl& impl);

// 主实例 REP 连接回收。
void OnPipeEvent(nng_pipe pipe, nng_pipe_ev ev, void* arg);
void ProcessPipeEvents(Registry::Impl& impl);

}  // namespace internal

}  // namespace discovery
}  // namespace firefly

#endif  // FIREFLY_BACKENDS_NNG_REGISTRY_INTERNAL_H_
