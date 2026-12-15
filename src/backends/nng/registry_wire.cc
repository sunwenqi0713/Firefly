#include "backends/nng/registry_internal.h"

#include <chrono>
#include <cstdint>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "firefly/common/log.h"

namespace firefly {
namespace discovery {

using namespace internal;

namespace {

constexpr char kDomainLinePrefix[] = "DOMAIN\t";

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

}  // namespace

namespace internal {

// 主实例：执行一条命令并返回响应文本。响应在原协议末尾追加 id，旧版客户端
// 只读取第一行的 "OK"，忽略新增字段。
// `owner_pipe` 是这条请求到达的 REP 连接（0 = 本进程直接调用）：只用来给
// REG 建连接归属，不进入线协议。
// `from_remote` 为 true 时校验请求声明的域：不一致、或命名域收到无声明请求，
// 一律拒收。拒收理由是端口碰撞——两个域被映射到同一端口时必须显式失败，
// 不能让它们静默合并成一张表。
std::string Execute(Registry::Impl& impl, const std::string& req,
                    std::uint32_t owner_pipe, bool from_remote) {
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

}  // namespace internal

}  // namespace discovery
}  // namespace firefly
