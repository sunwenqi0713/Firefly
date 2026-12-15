#include "backends/nng/registry_internal.h"

#include <algorithm>
#include <array>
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
#include "core/shutdown_manager.h"
#include "firefly/common/log.h"

namespace firefly {
namespace discovery {

using namespace internal;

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

constexpr int kPollTimeoutMs = 200;
// Follower 定期与主实例对账：弥补启动时错过的广播、SUB 重连期间的漏报。
constexpr auto kReconcileInterval = std::chrono::seconds(3);
// 主实例的 REP 轮询间隔：既是"多久检查一次断连事件"的上界，也决定空闲时
// 的唤醒频率。100ms 与竞选/探活的量级一致，不额外占用 CPU。
constexpr int kRepPollMs = 100;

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

EndpointRecordId MakeLocalId(Registry::Impl& impl) {
  return (static_cast<EndpointRecordId>(impl.process_tag_) << 32) |
         (impl.next_local_id_++ & 0xffffffffULL);
}

std::vector<EndpointRecord> ViewFor(const std::vector<EndpointRecord>& all,
                                    const std::string& backend) {
  if (backend.empty()) return all;
  std::vector<EndpointRecord> out;
  for (const auto& rec : all) {
    if (rec.backend == backend) out.push_back(rec);
  }
  return out;
}

std::string BroadcastNote(const EndpointRecord& rec, bool added) {
  std::ostringstream out;
  out << (added ? "A|" : "R|") << KindToString(rec.kind) << '|'
      << EscapeField(rec.name) << '|' << EscapeField(rec.address) << '|'
      << rec.id << '|' << EscapeField(rec.backend);
  return out.str();
}

}  // namespace

namespace internal {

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

std::vector<EndpointRecord> SnapshotLocked(
    Registry::Impl& impl, Kind kind, const std::string& name,
    const std::string& backend) {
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
                             bool added, bool* changed,
                             std::uint32_t owner_pipe) {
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

void Broadcast(Registry::Impl& impl, const EndpointRecord& rec, bool added) {
  if (impl.pub_sock_.id == 0) return;
  SendRaw(impl.pub_sock_, BroadcastNote(rec, added));
}

}  // namespace internal

namespace {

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

// 主实例以 "ERR domain <name>\n" 报告端口归属；取不到名字时返回空串。
std::string ParseDomainFromError(const std::string& resp) {
  const std::string prefix = "ERR domain ";
  if (resp.rfind(prefix, 0) != 0) return std::string();
  auto end = resp.find('\n', prefix.size());
  if (end == std::string::npos) end = resp.size();
  return resp.substr(prefix.size(), end - prefix.size());
}

}  // namespace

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
