#include "backends/nng/registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>
#include <nng/protocol/pubsub0/sub.h>
#include <nng/protocol/reqrep0/rep.h>
#include <nng/protocol/reqrep0/req.h>

#include "core/domain.h"
#include "core/runtime.h"
#include "firefly/common/log.h"

namespace firefly {
namespace discovery {

const char* KindToString(Kind k) {
  switch (k) {
    case Kind::kWriter:
      return "writer";
    case Kind::kReader:
      return "reader";
    case Kind::kService:
      return "service";
  }
  return "unknown";
}

namespace {

constexpr char kDefaultBackend[] = "nng";
constexpr int kPollTimeoutMs = 200;
constexpr int kReqTimeoutMs = 500;
// Follower 定期与主实例对账：弥补启动时错过的广播、SUB 重连期间的漏报。
constexpr auto kReconcileInterval = std::chrono::seconds(3);

// 从实例的失联检测与竞选（2.1）。探活用 QLIST 查一个不会被注册的名字：
// 无副作用，旧版主实例也支持，成功即为"主实例能应答"。
constexpr char kProbeName[] = "__firefly_registry_probe__";
constexpr auto kProbeInterval = std::chrono::milliseconds(1000);
constexpr auto kProbeBudget = std::chrono::milliseconds(500);
constexpr int kFailedProbesBeforeCampaign = 3;
constexpr auto kCampaignBackoffMax = std::chrono::milliseconds(8000);
// 从实例定期把自己的注册重发给当前主实例：兜底"广播丢失且主实例换代快到
// 探活没察觉"的情况。正常路径由探活恢复即时触发，这一条只是保险。
constexpr auto kResyncInterval = std::chrono::seconds(30);

// 主实例的 REP 轮询间隔：既是"多久检查一次断连事件"的上界，也决定空闲时
// 的唤醒频率。100ms 与竞选/探活的量级一致，不额外占用 CPU。
constexpr int kRepPollMs = 100;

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

// 域声明行：从实例在每条请求前加一行 `DOMAIN\t<name>\n`，主实例据它拒收
// 别的域的请求。默认域不发该行，因此旧版线协议与旧版进程完全不受影响。
constexpr char kDomainLinePrefix[] = "DOMAIN\t";

struct WatchEntry {
  int id;
  Kind kind;
  std::string name;
  std::string backend;  // 空串=不过滤；非空时只回传该后端的记录
  WatchCallback cb;
};

std::string Key(Kind kind, const std::string& name) {
  return std::string(KindToString(kind)) + "\t" + name;
}

// 旧版（无 id 字段）记录派生稳定兼容 id：最高位为 1，与本地分配的 id 不冲突。
EndpointRecordId LegacyId(Kind kind, const std::string& name,
                          const std::string& address) {
  const std::string text = Key(kind, name) + "\t" + address;
  std::uint64_t hash = 1469598103934665603ULL;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return (std::uint64_t{1} << 63) | (hash & 0x7fffffffffffffffULL);
}

bool KindFromString(const std::string& s, Kind* out) {
  if (s == "writer") {
    *out = Kind::kWriter;
  } else if (s == "reader") {
    *out = Kind::kReader;
  } else if (s == "service") {
    *out = Kind::kService;
  } else {
    return false;
  }
  return true;
}

// 广播字段转义。公开的名称校验只拒绝控制字符与空格（见 node.h 的
// IsLegalEndpointName），因此 '|' 与 '\' 都是合法名称字符，但 '|' 正是广播
// 的字段分隔符。编码侧必须自己保证字段边界：'\' 与 '|' 前统一加 '\'。
std::string EscapeField(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (char c : in) {
    if (c == '\\' || c == '|') out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

// 与 EscapeField 对称：按 '|' 切分并把 '\x' 还原成 'x'。旧版主实例（不做
// 转义）发来的字段不含 '\'，切分结果与原样一致；只有本来就无法正确解析的
// 名称会出现差异。
std::vector<std::string> SplitEscaped(const std::string& line) {
  std::vector<std::string> fields;
  std::string current;
  for (std::size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (c == '\\' && i + 1 < line.size()) {
      current.push_back(line[++i]);
      continue;
    }
    if (c == '|') {
      fields.push_back(std::move(current));
      current.clear();
      continue;
    }
    current.push_back(c);
  }
  fields.push_back(std::move(current));
  return fields;
}

// id 字段解析：远端可能发来空串或非法文本（旧版/被截断的帧）。解析失败时
// 返回 false，调用方据此走兼容派生路径，绝不让异常逃出发现线程。
bool ParseIdField(const std::string& text, EndpointRecordId* out) {
  if (text.empty()) return false;
  try {
    *out = std::stoull(text);
  } catch (...) {
    return false;
  }
  return true;
}

void CloseSocket(nng_socket& s) {
  if (s.id != 0) {
    nng_close(s);
    s.id = 0;
  }
}

std::string RecvToString(nng_socket s) {
  void* data = nullptr;
  size_t size = 0;
  int r = nng_recv(s, &data, &size, NNG_FLAG_ALLOC);
  if (r != 0) {
    if (r != NNG_ETIMEDOUT && r != NNG_ECLOSED) {
      FY_WARN("nng_recv: %s", nng_strerror(r));
    }
    return "";
  }
  std::string out(static_cast<char*>(data), size);
  nng_free(data, size);
  return out;
}

bool SendRaw(nng_socket s, const std::string& msg) {
  int r = nng_send(s, const_cast<char*>(msg.data()), msg.size(), 0);
  if (r != 0) {
    FY_WARN("nng_send: %s", nng_strerror(r));
    return false;
  }
  return true;
}

}  // namespace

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

namespace {

// 回调侧入队：唯一生产者。故意不用锁——回调可能运行在 NNG 的任务线程里，
// 持锁会把 REP 派发路径和 socket 内部锁串起来。
void PushPipeEvent(Registry::Impl& impl, std::uint32_t pipe, bool removed) {
  const std::uint32_t write =
      impl.pipe_event_write_.load(std::memory_order_relaxed);
  const std::uint32_t read =
      impl.pipe_event_read_.load(std::memory_order_acquire);
  if (write - read >= kPipeEventCapacity) {
    impl.pipe_events_lost_.store(true, std::memory_order_relaxed);
    return;
  }
  PipeEvent& ev = impl.pipe_events_[write % kPipeEventCapacity];
  ev.pipe = pipe;
  ev.removed = removed;
  ev.seq = impl.pipe_event_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
  impl.pipe_event_write_.store(write + 1, std::memory_order_release);
}

// 消费侧出队：唯一消费者（REP 线程）。
bool PopPipeEvent(Registry::Impl& impl, PipeEvent* out) {
  const std::uint32_t read =
      impl.pipe_event_read_.load(std::memory_order_relaxed);
  if (read == impl.pipe_event_write_.load(std::memory_order_acquire)) {
    return false;
  }
  *out = impl.pipe_events_[read % kPipeEventCapacity];
  impl.pipe_event_read_.store(read + 1, std::memory_order_release);
  return true;
}

void OnPipeEvent(nng_pipe pipe, nng_pipe_ev ev, void* arg) {
  if (arg == nullptr) return;
  // 只注册 ADD_POST / REM_POST；其它事件不应到达这里。
  if (ev != NNG_PIPE_EV_ADD_POST && ev != NNG_PIPE_EV_REM_POST) return;
  const int id = nng_pipe_id(pipe);
  if (id <= 0) return;  // 无效/已复用句柄：当作没有归属，宁可不回收
  PushPipeEvent(*static_cast<Registry::Impl*>(arg),
                static_cast<std::uint32_t>(id), ev == NNG_PIPE_EV_REM_POST);
}

EndpointRecordId MakeLocalId(Registry::Impl& impl) {
  return (static_cast<EndpointRecordId>(impl.process_tag_) << 32) |
         (impl.next_local_id_++ & 0xffffffffULL);
}

// 订阅者视角：backend 为空返回全集，否则只保留该后端的记录。
std::vector<EndpointRecord> ViewFor(const std::vector<EndpointRecord>& all,
                                    const std::string& backend) {
  if (backend.empty()) return all;
  std::vector<EndpointRecord> out;
  for (const auto& rec : all) {
    if (rec.backend == backend) out.push_back(rec);
  }
  return out;
}

std::vector<EndpointRecord> SnapshotLocked(
    Registry::Impl& impl, Kind kind, const std::string& name,
    const std::string& backend = std::string()) {
  std::vector<EndpointRecord> out;
  const auto it = impl.by_key_.find(Key(kind, name));
  if (it == impl.by_key_.end()) return out;
  for (EndpointRecordId id : it->second) {
    const auto rec = impl.records_.find(id);
    if (rec == impl.records_.end()) continue;
    if (!backend.empty() && rec->second.backend != backend) continue;
    out.push_back(rec->second);
  }
  return out;
}

// 调用前持有 dispatch_mutex_；本函数内部取得 data_mutex_ 与 sub_mutex_。
void DispatchLocked(Registry::Impl& impl, Kind kind, const std::string& name) {
  std::vector<WatchEntry> watchers;
  std::vector<EndpointRecord> snapshot;
  {
    std::lock_guard<std::mutex> data(impl.data_mutex_);
    snapshot = SnapshotLocked(impl, kind, name);
  }
  {
    std::lock_guard<std::mutex> sub(impl.sub_mutex_);
    for (const auto& w : impl.watches_) {
      if (w.kind == kind && w.name == name && w.cb) watchers.push_back(w);
    }
  }
  for (const auto& w : watchers) {
    try {
      w.cb(ViewFor(snapshot, w.backend));
      impl.watch_dispatched_.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
      FY_ERROR("registry: watch callback threw");
    }
  }
}

// 调用前持有 dispatch_mutex_ 与 data_mutex_。
// `changed` 回报记录集合是否真的变了。从实例重同步会把同 id、同内容的记录
// 再发一次，这种情况必须当作空操作：否则 ApplyLocked 会给它分配新 id（造出
// 重复记录），还会多广播一次、把 registered 计数打高。
// `owner_pipe` 是这条登记到达的 REP 连接（0 = 主实例本地登记）。重复登记时
// 归属会被更新到新连接：旧连接随后断开，不得删掉刚重放上来的记录。
EndpointRecordId ApplyLocked(Registry::Impl& impl, const EndpointRecord& in,
                             bool added, bool* changed = nullptr,
                             std::uint32_t owner_pipe = 0) {
  if (added) {
    EndpointRecord rec = in;
    if (rec.backend.empty()) rec.backend = kDefaultBackend;
    if (rec.id != 0) {
      const auto existing = impl.records_.find(rec.id);
      if (existing != impl.records_.end()) {
        const EndpointRecord& cur = existing->second;
        if (cur.kind == rec.kind && cur.name == rec.name &&
            cur.address == rec.address && cur.backend == rec.backend) {
          if (owner_pipe != 0) impl.owner_pipe_[rec.id] = owner_pipe;
          if (changed != nullptr) *changed = false;
          return rec.id;
        }
        // 同 id 不同内容：按新登记处理（沿用原行为）。
        rec.id = 0;
      }
    }
    if (rec.id == 0) rec.id = MakeLocalId(impl);
    const auto key = Key(rec.kind, rec.name);
    impl.records_[rec.id] = rec;
    impl.by_key_[key].insert(rec.id);
    impl.removed_revision_.erase(rec.id);
    impl.id_revision_[rec.id] = ++impl.revision_;
    if (owner_pipe != 0) impl.owner_pipe_[rec.id] = owner_pipe;
    impl.registered_.fetch_add(1, std::memory_order_relaxed);
    if (changed != nullptr) *changed = true;
    return rec.id;
  }
  EndpointRecordId id = in.id;
  auto it = impl.records_.find(id);
  if (it == impl.records_.end()) {
    // 兼容旧版 UNREG：按 kind+name+address 找回派生 id。
    for (const auto& kv : impl.records_) {
      if (kv.second.kind == in.kind && kv.second.name == in.name &&
          kv.second.address == in.address) {
        id = kv.first;
        it = impl.records_.find(id);
        break;
      }
    }
  }
  if (it == impl.records_.end()) return 0;
  impl.removed_revision_[id] = ++impl.revision_;
  const auto key = Key(it->second.kind, it->second.name);
  impl.records_.erase(it);
  impl.local_ids_.erase(id);  // 注销后不再参与重同步
  impl.owner_pipe_.erase(id);
  auto kit = impl.by_key_.find(key);
  if (kit != impl.by_key_.end()) {
    kit->second.erase(id);
    if (kit->second.empty()) impl.by_key_.erase(kit);
  }
  impl.unregistered_.fetch_add(1, std::memory_order_relaxed);
  return id;
}

std::string BroadcastNote(const EndpointRecord& rec, bool added) {
  std::ostringstream out;
  out << (added ? "A|" : "R|") << KindToString(rec.kind) << '|'
      << EscapeField(rec.name) << '|' << EscapeField(rec.address) << '|'
      << rec.id << '|' << EscapeField(rec.backend);
  return out.str();
}

void Broadcast(Registry::Impl& impl, const EndpointRecord& rec, bool added) {
  if (impl.pub_sock_.id == 0) return;
  SendRaw(impl.pub_sock_, BroadcastNote(rec, added));
}

std::string FormatRecords(const std::vector<EndpointRecord>& records) {
  std::ostringstream out;
  out << "OK " << records.size() << "\n";
  for (const auto& rec : records) {
    out << rec.id << '\t' << rec.backend << '\t' << rec.address << '\n';
  }
  return out.str();
}

// 拆掉请求开头的域声明行（`DOMAIN\t<name>\n`），返回剩余命令文本。
// 没有声明行时原样返回、*domain 置空：默认域的请求就是这种形态。
std::string SplitDomainLine(const std::string& req, std::string* domain) {
  domain->clear();
  const std::size_t prefix = sizeof(kDomainLinePrefix) - 1;
  if (req.compare(0, prefix, kDomainLinePrefix) != 0) return req;
  const std::size_t nl = req.find('\n', prefix);
  if (nl == std::string::npos) {
    domain->assign(req, prefix, std::string::npos);
    return std::string();
  }
  domain->assign(req, prefix, nl - prefix);
  return req.substr(nl + 1);
}

// 主实例：执行一条命令并返回响应文本。响应在原协议末尾追加 id，旧版客户端
// 只读取第一行的 "OK"，忽略新增字段。
// `owner_pipe` 是这条请求到达的 REP 连接（0 = 本进程直接调用）：只用来给
// REG 建连接归属，不进入线协议。
// `from_remote` 为 true 时校验请求声明的域：不一致、或命名域收到无声明请求，
// 一律拒收。拒收理由是端口碰撞——两个域被映射到同一端口时必须显式失败，
// 不能让它们静默合并成一张表。
std::string Execute(Registry::Impl& impl, const std::string& req,
                    std::uint32_t owner_pipe = 0, bool from_remote = false) {
  std::string domain_decl;
  const std::string body = SplitDomainLine(req, &domain_decl);
  if (from_remote) {
    if (domain_decl != impl.domain) {
      return "ERR domain " + impl.domain + "\n";
    }
  }
  std::istringstream in(body);
  std::string cmd, kind, name, url, id_text, backend;
  std::getline(in, cmd, '\t');

  if (cmd == "REG" || cmd == "UNREG") {
    std::getline(in, kind, '\t');
    std::getline(in, name, '\t');
    std::getline(in, url, '\t');
    // 线协议版本探测：旧客户端只发 4 个字段（末尾无 \t），并严格比较
    // "OK\n"；新客户端固定追加 id/backend 两个字段（可为空），因此读完
    // url 后流尚未结束。对旧请求保留原响应，避免"注册失败但 Has() 为真"。
    const bool legacy_request = in.eof();
    std::getline(in, id_text, '\t');
    std::getline(in, backend, '\t');
    Kind k;
    if (!KindFromString(kind, &k)) return "ERR bad kind\n";
    if (name.empty()) return "ERR bad name\n";

    EndpointRecord rec;
    rec.id = 0;
    ParseIdField(id_text, &rec.id);
    rec.kind = k;
    rec.name = name;
    rec.address = url;
    rec.backend = backend;
    EndpointRecordId id = 0;
    bool changed = false;
    {
      std::lock_guard<std::mutex> dispatch(impl.dispatch_mutex_);
      {
        std::lock_guard<std::mutex> data(impl.data_mutex_);
        id = ApplyLocked(impl, rec, cmd == "REG", &changed,
                         cmd == "REG" ? owner_pipe : 0);
      }
      if (id != 0 && changed) {
        rec.id = id;
        DispatchLocked(impl, k, name);
      }
    }
    if (id == 0) return "OK\n";
    // 同 id 同内容的重复登记不广播：订阅者已经看过这条记录。
    if (changed) Broadcast(impl, rec, cmd == "REG");
    // 旧版 Follower 只能识别 "OK\n"；新版客户端需要 id 做精确注销。
    return legacy_request ? "OK\n" : "OK " + std::to_string(id) + "\n";
  }
  if (cmd == "QLIST") {
    std::getline(in, kind, '\t');
    std::getline(in, name, '\t');
    std::getline(in, backend, '\t');
    Kind k;
    if (!KindFromString(kind, &k)) return "ERR bad kind\n";
    std::vector<EndpointRecord> records;
    {
      std::lock_guard<std::mutex> data(impl.data_mutex_);
      records = SnapshotLocked(impl, k, name, backend);
    }
    return FormatRecords(records);
  }
  if (cmd == "LIST" || cmd == "HAS") {
    std::getline(in, kind, '\t');
    std::getline(in, name, '\t');
    // HAS 可选第 4 字段 backend；LIST 保持 3 字段，缺字段时为空=不过滤。
    // 旧版主实例只读到 name，会忽略该字段并退化为不按后端过滤。
    std::getline(in, backend, '\t');
    Kind k;
    if (!KindFromString(kind, &k)) return "ERR bad kind\n";
    std::vector<EndpointRecord> records;
    {
      std::lock_guard<std::mutex> data(impl.data_mutex_);
      records = SnapshotLocked(impl, k, name, backend);
    }
    bool has = !records.empty();
    std::vector<std::string> urls;
    for (const auto& rec : records) {
      if (!rec.address.empty()) urls.push_back(rec.address);
    }
    if (cmd == "HAS") return has ? "OK 1\n" : "OK 0\n";
    std::ostringstream out;
    out << "OK " << urls.size() << "\n";
    for (const auto& u : urls) out << u << '\n';
    return out.str();
  }
  return "ERR unknown cmd\n";
}

// 回收一条已断开连接的记录。调用前不持锁：内部按 dispatch → data 的固定
// 锁序取锁，广播放到锁外（与原 REG 路径一致）。
void ReclaimConnection(Registry::Impl& impl, std::uint32_t pipe) {
  std::vector<EndpointRecord> taken;
  {
    std::lock_guard<std::mutex> dispatch(impl.dispatch_mutex_);
    {
      std::lock_guard<std::mutex> data(impl.data_mutex_);
      for (const auto& kv : impl.owner_pipe_) {
        if (kv.second != pipe) continue;
        const auto rec = impl.records_.find(kv.first);
        if (rec != impl.records_.end()) taken.push_back(rec->second);
      }
      for (const auto& rec : taken) ApplyLocked(impl, rec, false);
      // 兜底：若 ApplyLocked 走了兼容匹配路径删掉别的 id，这里把残留归属
      // 一并清掉，避免下一轮重复处理同一条连接。
      for (auto it = impl.owner_pipe_.begin(); it != impl.owner_pipe_.end();) {
        if (it->second == pipe) {
          it = impl.owner_pipe_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (const auto& rec : taken) DispatchLocked(impl, rec.kind, rec.name);
  }
  for (const auto& rec : taken) {
    Broadcast(impl, rec, false);
    impl.reclaimed_.fetch_add(1, std::memory_order_relaxed);
    FY_INFO("registry: reclaimed '%s' from a closed connection",
            rec.name.c_str());
  }
}

// 排空连接事件环。ADD 只更新代际，REMOVE 才回收记录。队列溢出时放弃本轮
// 回收：丢失的可能是 REMOVE，而错误的 REMOVE 会删掉活端点的记录。
void ProcessPipeEvents(Registry::Impl& impl) {
  const bool lost = impl.pipe_events_lost_.exchange(false,
                                                    std::memory_order_relaxed);
  std::vector<std::uint32_t> dead;
  for (;;) {
    PipeEvent ev;
    if (!PopPipeEvent(impl, &ev)) break;
    if (!ev.removed) {
      impl.pipe_last_add_seq_[ev.pipe] = ev.seq;
      continue;
    }
    const auto known = impl.pipe_last_add_seq_.find(ev.pipe);
    // 这条 REMOVE 早于同 id 的一次更新 ADD（id 被复用）：属于上一代连接。
    if (known != impl.pipe_last_add_seq_.end() && known->second > ev.seq) {
      continue;
    }
    impl.pipe_last_add_seq_.erase(ev.pipe);
    dead.push_back(ev.pipe);
  }
  if (lost) {
    if (!dead.empty()) {
      FY_WARN("registry: pipe event queue overflow; %zu reclaim(s) skipped",
              dead.size());
    }
    return;
  }
  for (const std::uint32_t pipe : dead) ReclaimConnection(impl, pipe);
}

void RunRepThread(Registry::Impl& impl) {
  FY_INFO("registry: primary on %s", impl.rep_url.c_str());
  // 轮询式接收：既能拿消息上的 pipe 归属，也能在没有请求时排空断连事件。
  // REP 的 recv 超时是安全的（超时后仍停在等待请求的状态）。
  nng_setopt_ms(impl.rep_sock_, NNG_OPT_RECVTIMEO, kRepPollMs);
  // 只注册 POST 事件：PRE 阶段 pipe 还没有被 socket 接纳，此时回收会和
  // 正在建立连接的请求穿插。
  if (nng_pipe_notify(impl.rep_sock_, NNG_PIPE_EV_ADD_POST, &OnPipeEvent,
                      &impl) != 0 ||
      nng_pipe_notify(impl.rep_sock_, NNG_PIPE_EV_REM_POST, &OnPipeEvent,
                      &impl) != 0) {
    // 注册失败只退化为"不回收"（与旧版行为一致），不影响主实例本身。
    FY_WARN("registry: pipe notify unavailable, connection reclaim disabled");
  }
  while (impl.running_.load() &&
         !runtime::ShutdownManager::instance().IsShutdown()) {
    nng_msg* msg = nullptr;
    const int r = nng_recvmsg(impl.rep_sock_, &msg, 0);
    if (r != 0) {
      if (r != NNG_ETIMEDOUT && r != NNG_ECLOSED) {
        FY_WARN("nng_recvmsg: %s", nng_strerror(r));
      }
      ProcessPipeEvents(impl);
      continue;
    }
    const int pipe_id = nng_pipe_id(nng_msg_get_pipe(msg));
    const std::uint32_t pipe =
        pipe_id > 0 ? static_cast<std::uint32_t>(pipe_id) : 0;
    const void* body = nng_msg_body(msg);
    const std::size_t size = nng_msg_len(msg);
    std::string req;
    if (body != nullptr && size != 0) {
      req.assign(static_cast<const char*>(body), size);
    }
    nng_msg_free(msg);
    // 先处理先到的断连，再执行本次请求：新连接的重放若是带原 id 的 REG，
    // 会在旧记录被回收之后按同 id 重建，订阅者不会丢键。
    ProcessPipeEvents(impl);
    // 这条请求来自 REP 连接：按它声明的域校验归属。
    const std::string resp = Execute(impl, req, pipe, /*from_remote=*/true);
    SendRaw(impl.rep_sock_, resp);
  }
  FY_INFO("registry: rep loop exit");
}

// 定义见本文件末尾：定期从主实例重新对账 Watch 的键。
void ReconcileWatches(Registry::Impl& impl);

// 解析一条广播："A|kind|name|address[|id|backend]"。字段按 EscapeField 转义，
// 旧版主实例如只发 4 个字段则按无 id/backend 的兼容路径处理。返回 false 表示
// 帧非法（字段不足、kind 未知、name 为空）：调用方丢弃该帧继续循环，解析异常
// 不会终止发现线程。
bool ParseBroadcastNote(const std::string& line, EndpointRecord* rec,
                        bool* added) {
  const std::vector<std::string> fields = SplitEscaped(line);
  if (fields.size() < 4 || fields[2].empty()) return false;
  Kind k;
  if (!KindFromString(fields[1], &k)) return false;
  rec->kind = k;
  rec->name = fields[2];
  rec->address = fields[3];
  rec->id = 0;
  const std::string id_text = fields.size() > 4 ? fields[4] : std::string();
  if (!ParseIdField(id_text, &rec->id)) {
    rec->id = LegacyId(k, rec->name, rec->address);
  }
  rec->backend = (fields.size() > 5 && !fields[5].empty()) ? fields[5]
                                                          : kDefaultBackend;
  *added = fields[0] == "A";
  return true;
}

void RunSubLoop(Registry::Impl& impl) {
  FY_INFO("registry: follower on %s", impl.rep_url.c_str());
  auto next_reconcile = std::chrono::steady_clock::now() + kReconcileInterval;
  while (impl.sub_running_.load() &&
         !runtime::ShutdownManager::instance().IsShutdown()) {
    if (std::chrono::steady_clock::now() >= next_reconcile) {
      next_reconcile = std::chrono::steady_clock::now() + kReconcileInterval;
      ReconcileWatches(impl);
    }
    std::string line = RecvToString(impl.sub_sock_);
    if (line.empty()) continue;
    EndpointRecord rec;
    bool added = false;
    if (!ParseBroadcastNote(line, &rec, &added)) {
      // 非法帧只丢这一条：线程内的静默终止会让 Follower 从此不再更新。
      FY_WARN("registry: dropped malformed broadcast note");
      continue;
    }
    const Kind k = rec.kind;
    const std::string name = rec.name;
    try {
      std::lock_guard<std::mutex> dispatch(impl.dispatch_mutex_);
      bool changed = false;
      {
        std::lock_guard<std::mutex> data(impl.data_mutex_);
        const auto existing = impl.records_.find(rec.id);
        if (added) {
          // 本地 Register 已应用过同一条记录时，广播是重复通知。
          if (existing == impl.records_.end() ||
              existing->second.address != rec.address) {
            ApplyLocked(impl, rec, true);
            changed = true;
          }
        } else if (existing != impl.records_.end()) {
          ApplyLocked(impl, rec, false);
          changed = true;
        } else {
          // 本地没有该记录也要记注销修订号：对账查询可能拿到删除前的旧
          // 快照，随后合并时据此丢弃陈旧记录。
          impl.removed_revision_[rec.id] = ++impl.revision_;
        }
      }
      if (changed) DispatchLocked(impl, k, name);
    } catch (const std::exception& e) {
      FY_ERROR("registry: apply broadcast failed: %s", e.what());
    } catch (...) {
      FY_ERROR("registry: apply broadcast failed");
    }
  }
  FY_INFO("registry: follower loop exit");
}

// 远端请求的三种结局：成功、预算耗尽、不可达。发现查询必须把后两者与
// "查到了空集合"区分开，否则 Client 会把发现层故障报成 kServiceNotFound。
enum class RemoteStatus { kOk, kTimeout, kUnavailable };

// deadline 为 max() 时使用默认请求超时；否则按剩余预算设置本次收发的超时。
// 发送与接收各自重算剩余预算（与 §7 的 Exchange 契约一致），因此即使发送
// 吃满预算，接收也不会再获得第二份完整预算。每次调用都显式重设
// SENDTIMEO/RECVTIMEO，避免上一次的短预算残留到下一次。
RemoteStatus ExchangeRemote(Registry::Impl& impl, const std::string& line,
                            Deadline deadline, std::string* resp) {
  std::lock_guard<std::mutex> lock(impl.req_mutex_);
  if (impl.req_sock_.id == 0) return RemoteStatus::kUnavailable;

  // 返回本步可用的超时毫秒数；预算已耗尽返回 -1。
  const auto step_timeout_ms = [deadline]() -> int {
    if (deadline == Deadline::max()) return kReqTimeoutMs;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return -1;
    const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - now).count();
    if (remain <= 0) return -1;
    // 换算到 int，避免极端大的剩余预算截断成负数。
    return static_cast<int>(
        remain > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max()
                                                 : remain);
  };

  int timeout_ms = step_timeout_ms();
  if (timeout_ms < 0) return RemoteStatus::kTimeout;
  nng_setopt_ms(impl.req_sock_, NNG_OPT_SENDTIMEO, timeout_ms);

  // 命名域的每条请求都带域声明行；默认域不带，从而与旧版主实例逐字节互通。
  std::string payload;
  if (!impl.domain.empty()) {
    payload.reserve(sizeof(kDomainLinePrefix) - 1 + impl.domain.size() + 1 +
                    line.size());
    payload.append(kDomainLinePrefix);
    payload.append(impl.domain);
    payload.push_back('\n');
    payload.append(line);
  } else {
    payload = line;
  }

  int r = nng_send(impl.req_sock_, const_cast<char*>(payload.data()),
                   payload.size(), 0);
  if (r != 0) {
    if (r != NNG_ETIMEDOUT) FY_WARN("nng_send: %s", nng_strerror(r));
    return r == NNG_ETIMEDOUT ? RemoteStatus::kTimeout
                              : RemoteStatus::kUnavailable;
  }

  timeout_ms = step_timeout_ms();
  if (timeout_ms < 0) return RemoteStatus::kTimeout;
  nng_setopt_ms(impl.req_sock_, NNG_OPT_RECVTIMEO, timeout_ms);

  void* data = nullptr;
  size_t size = 0;
  r = nng_recv(impl.req_sock_, &data, &size, NNG_FLAG_ALLOC);
  if (r != 0) {
    if (r != NNG_ETIMEDOUT && r != NNG_ECLOSED) {
      FY_WARN("nng_recv: %s", nng_strerror(r));
    }
    return r == NNG_ETIMEDOUT ? RemoteStatus::kTimeout
                              : RemoteStatus::kUnavailable;
  }
  resp->assign(static_cast<char*>(data), size);
  nng_free(data, size);
  return RemoteStatus::kOk;
}

// 不需要区分失败原因的内部调用（注册/注销/存在性）保持字符串接口。
std::string RemoteRequest(Registry::Impl& impl, const std::string& line) {
  std::string resp;
  if (ExchangeRemote(impl, line, Deadline::max(), &resp) != RemoteStatus::kOk) {
    return "";
  }
  return resp;
}

// 解析 "OK <count>\n<id>\t<backend>\t<address>\n..."。返回 false 表示响应不是
// 一次成功查询（超时/空响应/ERR）：调用方据此区分"查询失败"与"查询成功但
// 结果为空"，后者是权威的空快照。
bool ParseRecords(const std::string& resp, Kind kind, const std::string& name,
                  std::vector<EndpointRecord>* out) {
  out->clear();
  std::istringstream in(resp);
  std::string status;
  std::size_t count = 0;
  if (!(in >> status >> count)) return false;
  if (status != "OK") return false;
  std::string line;
  std::getline(in, line);  // 吞掉行尾
  while (out->size() < count && std::getline(in, line)) {
    if (line.empty()) continue;
    std::istringstream fields(line);
    EndpointRecord rec;
    // 线协议只在首部携带 kind/name，记录行里没有；必须回填，否则合并后
    // 记录会落到空键下，Watch 快照依旧为空。
    rec.kind = kind;
    rec.name = name;
    std::string id_text;
    std::getline(fields, id_text, '\t');
    std::getline(fields, rec.backend, '\t');
    std::getline(fields, rec.address, '\t');
    // id 非法（旧版或被截断）时留 0，由 MergeSnapshotLocked 跳过该行，
    // 而不是让 std::stoull 抛出后终止调用线程。
    rec.id = 0;
    ParseIdField(id_text, &rec.id);
    out->push_back(std::move(rec));
  }
  return true;
}

// 旧主实例（或尚未升级的进程）不认识 QLIST：回退原 LIST 文本协议并派生
// 兼容字段。与 Registry::Query 的回退逻辑保持一致。
bool ParseLegacyList(const std::string& resp, Kind kind, const std::string& name,
                     const std::string& backend,
                     std::vector<EndpointRecord>* out) {
  out->clear();
  std::istringstream in(resp);
  std::string status;
  std::size_t count = 0;
  if (!(in >> status >> count)) return false;
  if (status != "OK") return false;
  std::string address;
  while (out->size() < count && std::getline(in, address, '\n')) {
    if (address.empty()) continue;
    EndpointRecord rec;
    rec.kind = kind;
    rec.name = name;
    rec.address = address;
    rec.backend = kDefaultBackend;
    rec.id = LegacyId(kind, name, address);
    if (backend.empty() || backend == rec.backend) out->push_back(rec);
  }
  return true;
}

// 从实例直接向主实例取快照：Watch 的初始集合与定期对账共用。
// 返回 false 表示查询失败（主实例不可达、超时或响应不可解析），此时 *out
// 不代表任何权威状态，调用方必须保留本地记录；返回 true 时 *out 是该键的
// 完整快照，可能为空——空集合意味着这些端点确实已不存在。
RemoteStatus QueryRemote(Registry::Impl& impl, Kind kind,
                        const std::string& name, const std::string& backend,
                        Deadline deadline, std::vector<EndpointRecord>* out) {
  out->clear();
  std::ostringstream line;
  line << "QLIST\t" << KindToString(kind) << '\t' << name << '\t' << backend;
  std::string resp;
  RemoteStatus status = ExchangeRemote(impl, line.str(), deadline, &resp);
  if (status != RemoteStatus::kOk) return status;
  if (ParseRecords(resp, kind, name, out)) return RemoteStatus::kOk;
  // 旧主实例不识别 QLIST，会回 ERR；此处再走一次 LIST 文本协议。预算继续
  // 沿用同一条 deadline，不因为重试额外续期。
  line.str(std::string());
  line.clear();
  line << "LIST\t" << KindToString(kind) << '\t' << name;
  status = ExchangeRemote(impl, line.str(), deadline, &resp);
  if (status != RemoteStatus::kOk) return status;
  if (resp.empty()) return RemoteStatus::kUnavailable;
  if (!ParseLegacyList(resp, kind, name, backend, out)) {
    return RemoteStatus::kUnavailable;
  }
  return RemoteStatus::kOk;
}

// 发现键内的记录身份：地址 + 后端。同一 kind+name 下地址唯一标识一个端点，
// 反向对账据此判断"远端仍有这条记录"。无地址记录（Reader 占位）不能这样
// 认同——多个 Reader 共用空地址——只能按 id 精确匹配。
std::string DiscoveryKeyOf(const EndpointRecord& rec) {
  return rec.address + '\n' +
         (rec.backend.empty() ? kDefaultBackend : rec.backend);
}

// 远端权威快照的身份索引：id 集合用于精确匹配（无地址记录只能靠它），
// (地址, 后端) 集合用于兼容新旧协议下 id 不一致但地址相同的同一条登记。
struct RemoteIdentity {
  std::set<EndpointRecordId> ids;
  std::set<std::string> addresses;
};

bool ListedInRemote(const EndpointRecord& local, const RemoteIdentity& remote) {
  if (remote.ids.count(local.id) != 0) return true;
  if (local.address.empty()) return false;
  return remote.addresses.count(DiscoveryKeyOf(local)) != 0;
}

// 调用前持有 dispatch_mutex_ 与 data_mutex_。反向对账：本地存在、权威快照
// 里却没有的记录，说明注销广播丢了；只删除查询开始前未被本地更新的记录
// （id_revision_ <= query_revision），避免误删查询期间到达的新增或变更。
bool RemoveStaleLocked(Registry::Impl& impl, Kind kind,
                       const std::string& name, const std::string& backend,
                       const RemoteIdentity& remote,
                       std::uint64_t query_revision) {
  const auto index = impl.by_key_.find(Key(kind, name));
  if (index == impl.by_key_.end()) return false;
  std::vector<EndpointRecord> stale;
  for (EndpointRecordId id : index->second) {
    const auto rec = impl.records_.find(id);
    if (rec == impl.records_.end()) continue;
    // 对账只覆盖本后端：其它后端的记录不在这条订阅的权威快照里，
    // 不能让它们被"远端没列出"误删。
    if (!backend.empty() && rec->second.backend != backend) continue;
    const auto revised = impl.id_revision_.find(id);
    if (revised != impl.id_revision_.end() &&
        revised->second > query_revision) {
      continue;  // 查询开始后本地才新增/变更：以本地为准
    }
    if (ListedInRemote(rec->second, remote)) continue;
    stale.push_back(rec->second);
  }
  bool changed = false;
  for (const auto& rec : stale) {
    EndpointRecord victim = rec;  // ApplyLocked 会从表里擦除，传副本
    ApplyLocked(impl, victim, false);
    changed = true;
  }
  return changed;
}

// 调用前持有 dispatch_mutex_；内部取 data_mutex_。query_revision 是发起远端
// 查询之前的本地修订号：查询期间到达的广播（新增或注销）修订号更大，必须
// 优先于快照，否则晚启动 Reader 可能先拿到旧快照再被过期记录污染。
// 双向合并：补远端有、本地缺的记录，删远端无、本地仍留的记录。
bool MergeSnapshotLocked(Registry::Impl& impl, Kind kind,
                         const std::string& name, const std::string& backend,
                         const std::vector<EndpointRecord>& remote,
                         std::uint64_t query_revision) {
  bool changed = false;
  std::lock_guard<std::mutex> data(impl.data_mutex_);
  RemoteIdentity identity;
  for (const auto& rec : remote) {
    if (rec.id == 0) continue;
    // 远端仍列出该记录（哪怕本次因修订号更高而不采用），就算"在册"，
    // 反向对账不得删它。
    identity.ids.insert(rec.id);
    if (!rec.address.empty()) identity.addresses.insert(DiscoveryKeyOf(rec));
    const auto removed = impl.removed_revision_.find(rec.id);
    if (removed != impl.removed_revision_.end() &&
        removed->second > query_revision) {
      continue;
    }
    const auto changed_id = impl.id_revision_.find(rec.id);
    if (changed_id != impl.id_revision_.end() &&
        changed_id->second > query_revision) {
      continue;
    }
    const auto existing = impl.records_.find(rec.id);
    if (existing != impl.records_.end() &&
        existing->second.address == rec.address &&
        existing->second.backend == rec.backend) {
      continue;
    }
    ApplyLocked(impl, rec, true);
    changed = true;
  }
  if (RemoveStaleLocked(impl, kind, name, backend, identity,
                        query_revision)) {
    changed = true;
  }
  return changed;
}

// 定期重连/漏广播对账：只处理当前有 Watch 的键，且仅在合并确实改变记录
// 集合时派发回调，避免每轮无谓地触发 UpdatePublishers。查询失败（主实例
// 暂时不可达）不改变本地记录；查询成功但为空是权威结果，必须据此清空。
void ReconcileWatches(Registry::Impl& impl) {
  if (impl.primary || !impl.sub_running_.load()) return;
  std::set<std::tuple<Kind, std::string, std::string>> keys;
  {
    std::lock_guard<std::mutex> sub(impl.sub_mutex_);
    for (const auto& w : impl.watches_) {
      keys.emplace(w.kind, w.name, w.backend);
    }
  }
  for (const auto& key : keys) {
    const Kind kind = std::get<0>(key);
    const std::string& name = std::get<1>(key);
    const std::string& backend = std::get<2>(key);
    std::uint64_t start_revision = 0;
    {
      std::lock_guard<std::mutex> data(impl.data_mutex_);
      start_revision = impl.revision_;
    }
    std::vector<EndpointRecord> remote;
    if (QueryRemote(impl, kind, name, backend, Deadline::max(), &remote) !=
        RemoteStatus::kOk) {
      impl.reconcile_failed_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    impl.reconcile_ok_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> dispatch(impl.dispatch_mutex_);
    if (MergeSnapshotLocked(impl, kind, name, backend, remote,
                            start_revision)) {
      DispatchLocked(impl, kind, name);
    }
  }
}

}  // namespace anonymous

// ---------------- 从实例：失联检测与竞选（2.1） ----------------
namespace {

// 可被关停立刻打断的睡眠：Stop() 会 join 竞选线程，若这里整段睡满退避
// （最长 8s）会让关停卡住，所以按 100ms 切片检查开关。
bool CampaignSleep(Registry::Impl& impl,
                   std::chrono::milliseconds total) {
  const auto deadline = std::chrono::steady_clock::now() + total;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!impl.sub_running_.load()) return false;
    const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remain.count() <= 0) break;
    std::this_thread::sleep_for(std::min(std::chrono::milliseconds(100),
                                         remain));
  }
  return impl.sub_running_.load();
}

}  // namespace anonymous

// 把本进程登记过的记录重新发给当前主实例。触发点有两处：探活从失败恢复
// 到成功（主实例可能已经换代），以及每 30s 的兜底。
// REG 带原 id，主实例侧"同 id 同内容"是空操作，因此可以安全地重复执行；
// 主实例若已换代，这些记录会被它落表并广播给其他从实例。
void Registry::ResyncLocalRecords() {
  if (impl_->primary) return;
  std::vector<EndpointRecord> local;
  {
    std::lock_guard<std::mutex> data(impl_->data_mutex_);
    local.reserve(impl_->local_ids_.size());
    for (const auto id : impl_->local_ids_) {
      const auto it = impl_->records_.find(id);
      if (it != impl_->records_.end()) local.push_back(it->second);
    }
  }
  if (local.empty()) return;

  std::uint64_t sent = 0;
  for (const auto& rec : local) {
    std::ostringstream line;
    line << "REG\t" << KindToString(rec.kind) << '\t' << rec.name << '\t'
         << rec.address << '\t' << rec.id << '\t' << rec.backend;
    if (RemoteRequest(*impl_, line.str()).empty()) {
      // 主实例又不可达：本轮到此为止，下一轮恢复后重新补。
      FY_WARN("registry: resync interrupted after %llu record(s)",
              static_cast<unsigned long long>(sent));
      return;
    }
    ++sent;
  }
  impl_->replayed_.fetch_add(sent, std::memory_order_relaxed);
  FY_INFO("registry: resynced %llu local record(s) to the primary",
          static_cast<unsigned long long>(sent));
}

// 探活只看"主实例能否应答一个查询"：连续 kFailedProbesBeforeCampaign 轮
// 不可达才竞选，避免一次抖动就去抢端口。
//
// 为什么不需要 epoch/租约：rep 端点在同一端口上独占，同一时刻只有一个进程
// 能 listen 成功。因此"listen 成功"本身就是唯一且单调的当选凭据；旧主实例
// 若还活着，端口不会释放，竞选只会一直拿到 EADDRINUSE。
void Registry::RunCampaignLoop() {
  int failures = 0;
  bool dirty = false;
  std::chrono::milliseconds backoff{0};
  auto next_resync = std::chrono::steady_clock::now() + kResyncInterval;
  while (impl_->sub_running_.load() &&
         !runtime::ShutdownManager::instance().IsShutdown()) {
    if (!CampaignSleep(*impl_, kProbeInterval)) return;

    if (std::chrono::steady_clock::now() >= next_resync) {
      next_resync = std::chrono::steady_clock::now() + kResyncInterval;
      ResyncLocalRecords();
    }

    std::vector<EndpointRecord> ignored;
    const RemoteStatus status =
        QueryRemote(*impl_, RegistryKind::kWriter, kProbeName, std::string(),
                    std::chrono::steady_clock::now() + kProbeBudget, &ignored);
    if (status == RemoteStatus::kOk) {
      failures = 0;
      if (dirty) {
        // 失败过又恢复：主实例可能已经换代，把自己的记录补给它。
        dirty = false;
        ResyncLocalRecords();
      }
      continue;
    }
    dirty = true;
    impl_->probe_failed_.fetch_add(1, std::memory_order_relaxed);
    if (++failures < kFailedProbesBeforeCampaign) continue;

    FY_WARN("registry: lost primary after %d failed probes", failures);
    // 与 Stop() 串行：竞选过程中被 Clear 掉时不能半途改角色。
    std::lock_guard<std::mutex> lock(impl_->start_mutex_);
    if (!impl_->sub_running_.load()) return;
    switch (StartAsPrimaryLocked()) {
      case RoleResult::kPrimary: {
        // 端口已归本进程，再停从实例端点。两个线程各有开关，这里不会
        // 误清主实例 REP 线程的条件。
        StopFollowerLocked();
        const auto total =
            impl_->elections_.fetch_add(1, std::memory_order_relaxed) + 1;
        FY_INFO("registry: became primary (elections=%llu)",
                static_cast<unsigned long long>(total));
        return;
      }
      case RoleResult::kFailed:
        FY_ERROR("registry: campaign failed to bind %s",
                 impl_->rep_url.c_str());
        failures = 0;
        break;
      case RoleResult::kAddressInUse: {
        failures = 0;
        backoff = backoff.count() == 0
                      ? std::chrono::milliseconds(1000)
                      : std::min(backoff * 2, kCampaignBackoffMax);
        FY_WARN("registry: campaign lost (port busy), retry in %lldms",
                static_cast<long long>(backoff.count()));
        break;
      }
    }
    if (!CampaignSleep(*impl_, backoff)) return;
  }
}

// 退出从实例角色：先关 socket 唤醒阻塞在 recv 的 SUB 线程，再 join。
// 幂等；只由竞选线程在抢到端口之后调用。
void Registry::StopFollowerLocked() {
  impl_->sub_running_.store(false);
  CloseSocket(impl_->sub_sock_);
  if (impl_->sub_thread_.joinable()) {
    if (impl_->sub_thread_.get_id() == std::this_thread::get_id()) {
      impl_->sub_thread_.detach();
    } else {
      impl_->sub_thread_.join();
    }
  }
  CloseSocket(impl_->req_sock_);
}

// ---------------- 公有接口 ----------------

Registry::Registry(std::string domain, std::string rep_url, std::string pub_url)
    : impl_(new Impl) {
  impl_->domain = std::move(domain);
  impl_->rep_url =
      rep_url.empty() ? std::string(detail::kDefaultDiscoveryRepUrl) : std::move(rep_url);
  impl_->pub_url =
      pub_url.empty() ? std::string(detail::kDefaultDiscoveryPubUrl) : std::move(pub_url);
}
Registry::~Registry() { Stop(); }

const std::string& Registry::domain() const { return impl_->domain; }
const std::string& Registry::rep_url() const { return impl_->rep_url; }
const std::string& Registry::pub_url() const { return impl_->pub_url; }

namespace {

// 主实例以 "ERR domain <name>\n" 报告端口归属；取不到名字时返回空串。
std::string ParseDomainFromError(const std::string& resp) {
  const std::string prefix = "ERR domain ";
  if (resp.rfind(prefix, 0) != 0) return std::string();
  auto end = resp.find('\n', prefix.size());
  if (end == std::string::npos) end = resp.size();
  return resp.substr(prefix.size(), end - prefix.size());
}

}  // namespace

// 从实例启动后先做一次域校验：主实例拒绝别的域（端口碰撞）或拒收无声明请求
// （命名域遇到旧版从实例）时，启动就失败，而不是等到第一次注册才发现。
// 返回 true 表示可以继续；探活本身超时不算失败——那可能是主实例暂时不在。
bool Registry::ProbeDomainLocked() {
  std::ostringstream line;
  line << "QLIST\t" << KindToString(Kind::kWriter) << "\t"
       << kProbeName << "\t";
  std::string resp;
  if (ExchangeRemote(*impl_, line.str(), Deadline::max(), &resp) !=
      RemoteStatus::kOk) {
    return true;
  }
  if (resp.rfind("ERR domain", 0) == 0) {
    // 主实例把端口归属写进了错误行：把这个域名带回去，调用方才能说清
    // "撞的是谁"，否则只有"注册失败"一句无从判断。
    const std::string owner = ParseDomainFromError(resp);
    impl_->start_error_ = ErrorCode::kInvalidConfig;
    impl_->start_detail_ =
        "address " + impl_->rep_url + " belongs to domain '" + owner +
        "'; domain '" + impl_->domain +
        "' cannot share it (one address pair per domain)";
    FY_ERROR("registry: domain mismatch on %s: this instance is domain '%s', "
             "the primary there belongs to domain '%s'",
             impl_->rep_url.c_str(), impl_->domain.c_str(), owner.c_str());
    return false;
  }
  // 命名域要求对端理解域声明：旧版主实例会把 DOMAIN 行当成未知命令。
  if (!impl_->domain.empty() && resp.rfind("ERR ", 0) == 0) {
    impl_->start_error_ = ErrorCode::kInvalidConfig;
    impl_->start_detail_ = "primary on " + impl_->rep_url +
                           " does not understand domain declarations; domain '" +
                           impl_->domain + "' requires one that does";
    FY_ERROR("registry: primary on %s does not understand domain declarations; "
             "domain '%s' requires a primary that supports them",
             impl_->rep_url.c_str(), impl_->domain.c_str());
    return false;
  }
  return true;
}

bool Registry::Start() {
  std::lock_guard<std::mutex> lock(impl_->start_mutex_);
  if (impl_->running_.load()) return true;
  // 每次启动尝试都重新判定：上一次的域冲突不能粘在实例上（对端可能已经
  // 换成同域的主实例，届时本次注册应当成功）。
  impl_->start_error_ = ErrorCode::kOk;
  impl_->start_detail_.clear();

  switch (StartAsPrimaryLocked()) {
    case RoleResult::kPrimary:
      return true;
    case RoleResult::kFailed:
      return false;
    case RoleResult::kAddressInUse:
      break;
  }
  return StartAsFollowerLocked();
}

ErrorCode Registry::StartFailure(std::string* detail) const {
  std::lock_guard<std::mutex> lock(impl_->start_mutex_);
  if (detail != nullptr) *detail = impl_->start_detail_;
  return impl_->start_error_;
}

// 绑定端点并切到主实例角色：先抢占监听，成功后才算当选，避免“先置角色、
// 后失败回滚”的中间态。失败时已回滚，不留监听器与线程。
Registry::RoleResult Registry::StartAsPrimaryLocked() {
  int r = nng_rep0_open(&impl_->rep_sock_);
  if (r != 0) {
    FY_ERROR("registry: nng_rep0_open: %s", nng_strerror(r));
    return RoleResult::kFailed;
  }
  nng_setopt_ms(impl_->rep_sock_, NNG_OPT_RECVTIMEO, kPollTimeoutMs);
  r = nng_listen(impl_->rep_sock_, impl_->rep_url.c_str(), nullptr, 0);
  if (r != 0) {
    CloseSocket(impl_->rep_sock_);
    if (r != NNG_EADDRINUSE) {
      FY_ERROR("registry: rep listen %s: %s", impl_->rep_url.c_str(),
               nng_strerror(r));
      return RoleResult::kFailed;
    }
    return RoleResult::kAddressInUse;
  }

  r = nng_pub0_open(&impl_->pub_sock_);
  if (r != 0) {
    FY_ERROR("registry: nng_pub0_open: %s", nng_strerror(r));
    CloseSocket(impl_->rep_sock_);
    return RoleResult::kFailed;
  }
  r = nng_listen(impl_->pub_sock_, impl_->pub_url.c_str(), nullptr, 0);
  if (r != 0) {
    FY_ERROR("registry: pub listen %s: %s", impl_->pub_url.c_str(),
             nng_strerror(r));
    CloseSocket(impl_->rep_sock_);
    CloseSocket(impl_->pub_sock_);
    return RoleResult::kFailed;
  }

  impl_->primary = true;
  // 先置 running_ 再起线程：线程循环以 running_ 为条件，反序时线程可能
  // 在 store(true) 之前就看到 false 并立即退出，而 Start() 仍返回成功。
  impl_->running_.store(true);
  try {
    impl_->rep_thread_ = std::thread(&RunRepThread, std::ref(*impl_));
  } catch (const std::exception& e) {
    FY_ERROR("registry: rep thread start failed: %s", e.what());
    impl_->running_.store(false);
    impl_->primary = false;
    CloseSocket(impl_->rep_sock_);
    CloseSocket(impl_->pub_sock_);
    return RoleResult::kFailed;
  }
  FY_INFO("registry: acting as primary");
  return RoleResult::kPrimary;
}

// 连接既有主实例并切到从实例角色。调用前 rep 端点必须已关闭。
bool Registry::StartAsFollowerLocked() {
  int r = nng_req0_open(&impl_->req_sock_);
  if (r != 0) {
    FY_ERROR("registry: nng_req0_open: %s", nng_strerror(r));
    return false;
  }
  nng_setopt_ms(impl_->req_sock_, NNG_OPT_SENDTIMEO, kReqTimeoutMs);
  nng_setopt_ms(impl_->req_sock_, NNG_OPT_RECVTIMEO, kReqTimeoutMs);
  r = nng_dial(impl_->req_sock_, impl_->rep_url.c_str(), nullptr, 0);
  if (r != 0) {
    FY_ERROR("registry: req dial %s: %s", impl_->rep_url.c_str(),
             nng_strerror(r));
    if (r == NNG_ECONNREFUSED) {
      // 走到这里的前提是：本进程 listen 报了 address-in-use（否则不会当从
      // 实例），而拨号又没人应答。也就是说占着端口的东西不是可用的主实例
      // ——典型是上一个实例正在退出、或监听残留。启动路径刻意不重试：重试
      // 会把"端口归属冲突"变成"偶发变慢"，反而更难查。
      FY_ERROR("registry: %s is held but nobody answers; the holder is not a "
               "live primary (previous instance still exiting?)",
               impl_->rep_url.c_str());
    }
    CloseSocket(impl_->req_sock_);
    return false;
  }

  r = nng_sub0_open(&impl_->sub_sock_);
  if (r != 0) {
    FY_ERROR("registry: nng_sub0_open: %s", nng_strerror(r));
    CloseSocket(impl_->req_sock_);
    return false;
  }
  nng_setopt(impl_->sub_sock_, NNG_OPT_SUB_SUBSCRIBE, "", 0);
  nng_setopt_ms(impl_->sub_sock_, NNG_OPT_RECVTIMEO, kPollTimeoutMs);
  r = nng_dial(impl_->sub_sock_, impl_->pub_url.c_str(), nullptr, 0);
  if (r != 0) {
    FY_ERROR("registry: sub dial %s: %s", impl_->pub_url.c_str(),
             nng_strerror(r));
    CloseSocket(impl_->req_sock_);
    CloseSocket(impl_->sub_sock_);
    return false;
  }

  // 起线程之前先校验域：此时只有当前线程在用 req_sock_，失败可以直接关端点
  // 返回，不必处理线程回收。
  if (!ProbeDomainLocked()) {
    CloseSocket(impl_->req_sock_);
    CloseSocket(impl_->sub_sock_);
    return false;
  }

  impl_->primary = false;
  // 与主实例分支同理：先置 running_ 再起线程。
  impl_->sub_running_.store(true);
  impl_->running_.store(true);
  try {
    impl_->sub_thread_ = std::thread(&RunSubLoop, std::ref(*impl_));
    impl_->campaign_thread_ = std::thread(&Registry::RunCampaignLoop, this);
  } catch (const std::exception& e) {
    FY_ERROR("registry: follower thread start failed: %s", e.what());
    impl_->sub_running_.store(false);
    impl_->running_.store(false);
    CloseSocket(impl_->sub_sock_);
    CloseSocket(impl_->req_sock_);
    if (impl_->sub_thread_.joinable()) impl_->sub_thread_.join();
    if (impl_->campaign_thread_.joinable()) impl_->campaign_thread_.join();
    return false;
  }
  FY_INFO("registry: acting as follower%s%s",
          impl_->domain.empty() ? "" : " in domain ", impl_->domain.c_str());
  return true;
}

void Registry::Stop() {
  // 与 Start/竞选串行：竞选会改角色，关停不能在它中途插进来。
  std::lock_guard<std::mutex> lock(impl_->start_mutex_);
  // 先熄开关再判 running_：Clear 之后 running_ 可能已是 false，但竞选线程
  // 仍可能停在下一轮探活上。
  impl_->sub_running_.store(false);
  if (impl_->campaign_thread_.joinable() &&
      impl_->campaign_thread_.get_id() != std::this_thread::get_id()) {
    impl_->campaign_thread_.join();
  }
  if (!impl_->running_.load()) return;
  impl_->running_.store(false);
  if (impl_->rep_thread_.joinable() &&
      impl_->rep_thread_.get_id() != std::this_thread::get_id()) {
    impl_->rep_thread_.join();
  }
  if (impl_->sub_thread_.joinable() &&
      impl_->sub_thread_.get_id() != std::this_thread::get_id()) {
    impl_->sub_thread_.join();
  }
  CloseSocket(impl_->rep_sock_);
  CloseSocket(impl_->pub_sock_);
  CloseSocket(impl_->req_sock_);
  CloseSocket(impl_->sub_sock_);
  // Clear/重启语义：记录、索引与 Watch 订阅一起清空，迟到 Unregister 为 no-op。
  {
    std::lock_guard<std::mutex> dispatch(impl_->dispatch_mutex_);
    {
      std::lock_guard<std::mutex> data(impl_->data_mutex_);
      impl_->records_.clear();
      impl_->by_key_.clear();
      impl_->id_revision_.clear();
      impl_->removed_revision_.clear();
      impl_->local_ids_.clear();
      impl_->owner_pipe_.clear();
      impl_->pipe_last_add_seq_.clear();
      // 排空上一个生命周期里残留的连接事件。write 与 seq 都不复位：seq 必须
      // 保持单调，否则下一次 Start 时迟到的 REMOVE 会被当成新事件处理。
      impl_->pipe_event_read_.store(
          impl_->pipe_event_write_.load(std::memory_order_acquire),
          std::memory_order_release);
      impl_->pipe_events_lost_.store(false, std::memory_order_relaxed);
    }
    {
      std::lock_guard<std::mutex> sub(impl_->sub_mutex_);
      impl_->watches_.clear();
    }
  }
  // 计数随实例生命周期：Clear()/Stop() 清空记录时一并归零。
  impl_->registered_.store(0, std::memory_order_relaxed);
  impl_->unregistered_.store(0, std::memory_order_relaxed);
  impl_->query_ok_.store(0, std::memory_order_relaxed);
  impl_->query_failed_.store(0, std::memory_order_relaxed);
  impl_->watch_dispatched_.store(0, std::memory_order_relaxed);
  impl_->reconcile_ok_.store(0, std::memory_order_relaxed);
  impl_->reconcile_failed_.store(0, std::memory_order_relaxed);
  impl_->probe_failed_.store(0, std::memory_order_relaxed);
  impl_->elections_.store(0, std::memory_order_relaxed);
  impl_->replayed_.store(0, std::memory_order_relaxed);
  impl_->reclaimed_.store(0, std::memory_order_relaxed);
  impl_->primary = false;
}

EndpointRecordId Registry::Register(const EndpointRecord& record) {
  if (!Start()) return 0;
  std::ostringstream line;
  line << "REG\t" << KindToString(record.kind) << '\t' << record.name << '\t'
       << record.address << '\t' << record.id << '\t' << record.backend;
  EndpointRecordId id = record.id;
  std::string resp = impl_->primary ? Execute(*impl_, line.str())
                                    : RemoteRequest(*impl_, line.str());
  if (resp.rfind("OK ", 0) == 0) {
    try {
      id = std::stoull(resp.substr(3));
    } catch (...) {
      id = LegacyId(record.kind, record.name, record.address);
    }
  } else if (resp == "OK\n") {
    id = LegacyId(record.kind, record.name, record.address);
  } else {
    return 0;
  }
  // 从实例：请求返回后先把记录落到本地表，广播中的同一 id 会被识别为重复。
  if (!impl_->primary && id != 0) {
    EndpointRecord rec = record;
    rec.id = id;
    if (rec.backend.empty()) rec.backend = kDefaultBackend;
    {
      std::lock_guard<std::mutex> dispatch(impl_->dispatch_mutex_);
      bool changed = false;
      {
        std::lock_guard<std::mutex> data(impl_->data_mutex_);
        if (impl_->records_.count(id) == 0) {
          ApplyLocked(*impl_, rec, true);
          changed = true;
        }
      }
      if (changed) DispatchLocked(*impl_, rec.kind, rec.name);
    }
  }
  if (id != 0) {
    // 记下"这是本进程登记的"，主实例换代后由重同步原样送回去。
    std::lock_guard<std::mutex> data(impl_->data_mutex_);
    impl_->local_ids_.insert(id);
  }
  return id;
}

bool Registry::Unregister(EndpointRecordId id) {
  if (!impl_->running_.load()) return true;  // Clear 后的迟到注销
  if (id == 0) return true;
  EndpointRecord rec;
  {
    std::lock_guard<std::mutex> data(impl_->data_mutex_);
    const auto it = impl_->records_.find(id);
    if (it != impl_->records_.end()) rec = it->second;
  }
  std::ostringstream line;
  line << "UNREG\t" << KindToString(rec.kind) << '\t' << rec.name << '\t'
       << rec.address << '\t' << id;
  std::string resp = impl_->primary ? Execute(*impl_, line.str())
                                    : RemoteRequest(*impl_, line.str());
  if (resp.empty()) return false;
  if (!impl_->primary) {
    std::lock_guard<std::mutex> dispatch(impl_->dispatch_mutex_);
    std::lock_guard<std::mutex> data(impl_->data_mutex_);
    if (impl_->records_.count(id) != 0) ApplyLocked(*impl_, rec, false);
  }
  return true;
}

QueryResult Registry::Query(RegistryKind kind, const std::string& name,
                            const std::string& backend, Deadline deadline) {
  if (!Start()) {
    impl_->query_failed_.fetch_add(1, std::memory_order_relaxed);
    return {QueryStatus::kUnavailable, {}};
  }
  if (!impl_->primary) {
    std::vector<EndpointRecord> remote;
    switch (QueryRemote(*impl_, kind, name, backend, deadline, &remote)) {
      case RemoteStatus::kOk:
        impl_->query_ok_.fetch_add(1, std::memory_order_relaxed);
        return {QueryStatus::kOk, std::move(remote)};
      case RemoteStatus::kTimeout:
        impl_->query_failed_.fetch_add(1, std::memory_order_relaxed);
        return {QueryStatus::kTimeout, {}};
      case RemoteStatus::kUnavailable:
        impl_->query_failed_.fetch_add(1, std::memory_order_relaxed);
        return {QueryStatus::kUnavailable, {}};
    }
  }
  // 主实例是本地快照，没有线往返；只按调用时刻复核一次预算。
  if (std::chrono::steady_clock::now() >= deadline) {
    impl_->query_failed_.fetch_add(1, std::memory_order_relaxed);
    return {QueryStatus::kTimeout, {}};
  }
  std::lock_guard<std::mutex> data(impl_->data_mutex_);
  impl_->query_ok_.fetch_add(1, std::memory_order_relaxed);
  return {QueryStatus::kOk, SnapshotLocked(*impl_, kind, name, backend)};
}

bool Registry::Has(Kind kind, const std::string& name,
                   const std::string& backend) {
  if (!Start()) return false;
  std::string line = "HAS\t" + std::string(KindToString(kind)) + "\t" + name;
  // 非空才追加：保持旧版 3 字段请求的形态，减少混部时的行为差异。
  if (!backend.empty()) line += "\t" + backend;
  std::string resp =
      impl_->primary ? Execute(*impl_, line) : RemoteRequest(*impl_, line);
  return resp == "OK 1\n";
}

int Registry::Watch(Kind kind, const std::string& name,
                    const std::string& backend, WatchCallback&& cb) {
  if (!Start()) return 0;
  int id = 0;
  std::vector<EndpointRecord> snapshot;
  // Follower 的本地缓存只包含启动后收到的广播；启动前已注册的记录必须
  // 主动向主实例取快照，否则晚启动 Reader 永远 dial 不到已有 Writer。
  // 查询在 dispatch_mutex_ 之外完成，避免阻塞广播派发；查询期间的变更由
  // 修订号裁决，保证初始快照不覆盖更新的增量。
  std::vector<EndpointRecord> remote;
  std::uint64_t query_revision = 0;
  bool have_snapshot = false;
  if (!impl_->primary) {
    {
      std::lock_guard<std::mutex> data(impl_->data_mutex_);
      query_revision = impl_->revision_;
    }
    have_snapshot = QueryRemote(*impl_, kind, name, backend, Deadline::max(),
                                &remote) == RemoteStatus::kOk;
  }
  {
    std::lock_guard<std::mutex> dispatch(impl_->dispatch_mutex_);
    {
      std::lock_guard<std::mutex> sub(impl_->sub_mutex_);
      id = impl_->next_watch_id_++;
      impl_->watches_.push_back(
          WatchEntry{id, kind, name, backend, std::move(cb)});
    }
    // 查询失败时保留本地缓存：失败不代表端点不存在，等下一轮对账。
    if (have_snapshot) {
      MergeSnapshotLocked(*impl_, kind, name, backend, remote, query_revision);
    }
    {
      std::lock_guard<std::mutex> data(impl_->data_mutex_);
      snapshot = SnapshotLocked(*impl_, kind, name, backend);
    }
    if (id != 0 && !impl_->watches_.empty()) {
      WatchCallback initial;
      {
        std::lock_guard<std::mutex> sub(impl_->sub_mutex_);
        for (const auto& w : impl_->watches_) {
          if (w.id == id) initial = w.cb;
        }
      }
      if (initial) {
        try {
          initial(snapshot);
          impl_->watch_dispatched_.fetch_add(1, std::memory_order_relaxed);
        } catch (...) {
          FY_ERROR("registry: watch callback threw");
        }
      }
    }
  }
  return id;
}

void Registry::Unwatch(int id) {
  std::lock_guard<std::mutex> dispatch(impl_->dispatch_mutex_);
  std::lock_guard<std::mutex> sub(impl_->sub_mutex_);
  auto& watches = impl_->watches_;
  watches.erase(std::remove_if(watches.begin(), watches.end(),
                               [id](const WatchEntry& w) { return w.id == id; }),
                watches.end());
}

RegistryStats Registry::Stats() {
  RegistryStats stats;
  stats.registered = impl_->registered_.load(std::memory_order_relaxed);
  stats.unregistered = impl_->unregistered_.load(std::memory_order_relaxed);
  stats.query_ok = impl_->query_ok_.load(std::memory_order_relaxed);
  stats.query_failed = impl_->query_failed_.load(std::memory_order_relaxed);
  stats.watch_dispatched =
      impl_->watch_dispatched_.load(std::memory_order_relaxed);
  stats.reconcile_ok = impl_->reconcile_ok_.load(std::memory_order_relaxed);
  stats.reconcile_failed =
      impl_->reconcile_failed_.load(std::memory_order_relaxed);
  stats.probe_failed = impl_->probe_failed_.load(std::memory_order_relaxed);
  stats.elections = impl_->elections_.load(std::memory_order_relaxed);
  stats.replayed = impl_->replayed_.load(std::memory_order_relaxed);
  stats.reclaimed = impl_->reclaimed_.load(std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> data(impl_->data_mutex_);
    stats.records = static_cast<std::uint64_t>(impl_->records_.size());
  }
  return stats;
}

}  // namespace discovery
}  // namespace firefly
