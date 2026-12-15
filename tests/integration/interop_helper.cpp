// interop_helper.cpp：旧协议进程（raw NNG + 旧线格式）与新版公开 API 进程互测。
// 用法：firefly_interop_helper <mode>
//   legacy_pub / new_sub      : 旧发布者 → 新订阅者
//   new_pub / legacy_sub      : 新发布者 → 旧订阅者
//   legacy_rep / new_req      : 旧服务 → 新客户端（FFRP 响应帧）
//   new_rep / legacy_req      : 新服务 → 旧客户端（FFRP 响应帧）
//   new_reg_primary / legacy_reg_client
//                             : 旧版注册协议客户端 → 新版 Primary
//   legacy_reg_primary / new_reg_follower
//                             : 新版 Follower → 旧版 Primary（注册/查询/注销/Watch）
//   new_pub_first / new_sub_late
//                             : 同版本双进程，Writer 先注册、Reader 后启动
//   registry_primary_hold / registry_follower_hold / registry_probe
//                             : 故障转移，主实例被强杀后从实例应当接任
//   registry_takeover_hold    : 主实例已死时新起的进程当选，验证从实例重同步
//   registry_client_hold / registry_reclaim_probe
//                             : 登记方进程被强杀后，主实例应按连接归属回收记录
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>
#include <nng/protocol/pubsub0/sub.h>
#include <nng/protocol/reqrep0/rep.h>
#include <nng/protocol/reqrep0/req.h>

#include "core/injection.h"
#include "core/registry.h"
#include "backends/nng/net.h"
#include "core/rpc_frame.h"
#include "firefly/firefly.h"
#include "test_messages.pb.h"

namespace {

using namespace std::chrono_literals;
using firefly::detail::IRegistry;
using firefly::detail::EndpointRecord;
using firefly::detail::EndpointRecordId;
using firefly::detail::RegistryKind;
using firefly::test::CalcRequest;
using firefly::test::CalcResponse;
using firefly::test::Chatter;

constexpr const char* kChannel = "interop/chat";
constexpr const char* kService = "interop_calc";

std::shared_ptr<IRegistry> Registry() {
  return firefly::detail::DefaultRegistry();
}

EndpointRecordId RegisterLegacy(IRegistry* reg, RegistryKind kind,
                                const char* name, const std::string& address) {
  EndpointRecord rec;
  rec.kind = kind;
  rec.name = name;
  rec.address = address;
  return reg->Register(rec);
}

std::vector<std::string> ListAddresses(IRegistry* reg, RegistryKind kind,
                                       const std::string& name) {
  std::vector<std::string> out;
  // 互操作用例只关心记录内容，用默认预算（不传 deadline）。
  const auto result = reg->Query(kind, name);
  if (result.status != firefly::detail::QueryStatus::kOk) return out;
  for (const auto& rec : result.records) {
    if (!rec.address.empty()) out.push_back(rec.address);
  }
  return out;
}

std::string DiscoveryUrl(const char* name, const char* fallback) {
  const char* value = std::getenv(name);
  return (value != nullptr && *value != '\0') ? std::string(value)
                                              : std::string(fallback);
}

bool WaitRegistered(IRegistry* reg, RegistryKind kind, const std::string& name,
                    bool want_present, std::chrono::seconds limit) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < deadline) {
    if (reg->Has(kind, name) == want_present) return true;
    std::this_thread::sleep_for(20ms);
  }
  return false;
}

// 阶段日志一律走 stderr，并立刻 flush。理由：stdout 接管道时是全缓冲，而 CI
// 上进程可能卡在初始化里被外部 kill，READY 之前一行都没有——日志于是只剩
// "never became ready"，分不清是卡在 Init、建节点还是建端点。驱动脚本把
// stderr 合并进 stdout（stderr=subprocess.STDOUT），所以这行会进 ctest 日志。
void Stage(const std::string& what) {
  std::fprintf(stderr, "STAGE %s\n", what.c_str());
  std::fflush(stderr);
}

int RecvRaw(nng_socket sock, std::string* out, int timeout_ms) {
  nng_setopt_ms(sock, NNG_OPT_RECVTIMEO, timeout_ms);
  void* data = nullptr;
  size_t size = 0;
  int r = nng_recv(sock, &data, &size, NNG_FLAG_ALLOC);
  if (r != 0) return r;
  out->assign(static_cast<char*>(data), size);
  nng_free(data, size);
  return 0;
}

int SendRaw(nng_socket sock, const std::string& bytes) {
  return nng_send(sock, const_cast<char*>(bytes.data()), bytes.size(), 0);
}

std::string Serialize(const Chatter& msg) {
  std::string out;
  msg.SerializeToString(&out);
  return out;
}

std::string Serialize(const CalcRequest& msg) {
  std::string out;
  msg.SerializeToString(&out);
  return out;
}

std::string Serialize(const CalcResponse& msg) {
  std::string out;
  msg.SerializeToString(&out);
  return out;
}

std::string MakeChatter(int seq) {
  Chatter msg;
  msg.set_seq(seq);
  msg.set_content("interop-" + std::to_string(seq));
  return Serialize(msg);
}

int LegacyPub() {
  nng_socket sock = NNG_SOCKET_INITIALIZER;
  if (nng_pub0_open(&sock) != 0) return 1;
  std::string url;
  nng_listener listener = NNG_LISTENER_INITIALIZER;
  if (!firefly::detail::BindTcpLoopbackPort(sock, &listener, &url, nullptr)) return 2;
  auto reg = Registry();
  const auto id = RegisterLegacy(reg.get(), RegistryKind::kWriter, kChannel, url);
  if (id == 0) return 3;
  if (!WaitRegistered(reg.get(), RegistryKind::kReader, kChannel, true, 10s)) {
    return 4;
  }
  // 旧发布者没有订阅确认协议：重复发送同一序列，直到新订阅者完成 dial。
  // 新订阅者按 seq==seen+1 接受，重复帧会被忽略，线协议不变。
  for (int round = 0; round < 5; ++round) {
    for (int seq = 1; seq <= 3; ++seq) {
      if (SendRaw(sock, MakeChatter(seq)) != 0) return 5;
      std::this_thread::sleep_for(50ms);
    }
  }
  std::printf("LEGACY_PUB_OK\n");
  std::this_thread::sleep_for(1500ms);
  reg->Unregister(id);
  nng_close(sock);
  return 0;
}

int NewSub() {
  Stage("new_sub: create node");
  auto node = firefly::CreateNode("interop_new_sub").value;
  if (!node) return 10;
  Stage("new_sub: node ok");
  std::promise<void> done;
  auto future = done.get_future();
  std::atomic<int> seen{0};
  auto reader = node->CreateReader<Chatter>(
      kChannel, [&](const firefly::MessageContext&,
                    const std::shared_ptr<const Chatter>& msg) {
        if (msg->seq() == seen.load() + 1) {
          seen.fetch_add(1);
          if (seen.load() == 3) done.set_value();
        }
        return firefly::CallbackResult::kOk;
      }).value;
  if (!reader) return 11;
  Stage("new_sub: reader ok");
  std::printf("NEW_SUB_READY\n");
  std::fflush(stdout);
  if (future.wait_for(15s) != std::future_status::ready) return 12;
  if (seen.load() != 3) return 13;
  std::printf("NEW_SUB_OK seq=3\n");
  return 0;
}

int NewPub() {
  Stage("new_pub: create node");
  auto node = firefly::CreateNode("interop_new_pub").value;
  if (!node) return 20;
  Stage("new_pub: node ok");
  auto writer = node->CreateWriter<Chatter>(kChannel).value;
  if (!writer) return 21;
  Stage("new_pub: writer ok");
  std::printf("NEW_PUB_READY\n");
  std::fflush(stdout);
  auto reg = Registry();
  if (!WaitRegistered(reg.get(), RegistryKind::kReader, kChannel, true, 10s)) {
    return 22;
  }
  // 旧订阅者要连续收 1..3；重复发送覆盖新发布者注册后 SUB dial 的时间窗。
  for (int round = 0; round < 5; ++round) {
    for (int seq = 1; seq <= 3; ++seq) {
      Chatter msg;
      msg.set_seq(seq);
      msg.set_content("interop-" + std::to_string(seq));
      const auto status = writer->Write(msg);
      // 旧订阅者收满 3 帧后先退出，后续发送的 kNoSubscriber 是正常收尾。
      if (status != firefly::WriteStatus::kAccepted &&
          status != firefly::WriteStatus::kNoSubscriber) {
        return 23;
      }
      std::this_thread::sleep_for(50ms);
    }
  }
  std::printf("NEW_PUB_OK\n");
  std::this_thread::sleep_for(1500ms);
  return 0;
}

int LegacySub() {
  nng_socket sock = NNG_SOCKET_INITIALIZER;
  if (nng_sub0_open(&sock) != 0) return 30;
  if (nng_setopt(sock, NNG_OPT_SUB_SUBSCRIBE, "", size_t(0)) != 0) return 31;
  auto reg = Registry();
  const auto id = RegisterLegacy(reg.get(), RegistryKind::kReader, kChannel, "");
  if (id == 0) return 32;
  if (!WaitRegistered(reg.get(), RegistryKind::kWriter, kChannel, true, 10s)) {
    return 33;
  }
  for (const auto& url : ListAddresses(reg.get(), RegistryKind::kWriter, kChannel)) {
    if (nng_dial(sock, url.c_str(), nullptr, 0) != 0) return 34;
  }
  for (int seq = 1; seq <= 3; ++seq) {
    std::string bytes;
    if (RecvRaw(sock, &bytes, 5000) != 0) return 35;
    Chatter msg;
    if (!msg.ParseFromString(bytes) || msg.seq() != seq) return 36;
  }
  std::printf("LEGACY_SUB_OK seq=3\n");
  reg->Unregister(id);
  nng_close(sock);
  return 0;
}

int LegacyRep() {
  nng_socket sock = NNG_SOCKET_INITIALIZER;
  if (nng_rep0_open(&sock) != 0) return 40;
  std::string url;
  nng_listener listener = NNG_LISTENER_INITIALIZER;
  if (!firefly::detail::BindTcpLoopbackPort(sock, &listener, &url, nullptr)) return 41;
  auto reg = Registry();
  const auto id = RegisterLegacy(reg.get(), RegistryKind::kService, kService, url);
  if (id == 0) return 42;
  std::printf("LEGACY_REP_READY\n");
  std::fflush(stdout);
  for (int i = 0; i < 2; ++i) {
    std::string request;
    if (RecvRaw(sock, &request, 10000) != 0) return 43;
    CalcRequest req;
    if (!req.ParseFromString(request)) return 44;
    CalcResponse resp;
    resp.set_sum(req.a() + req.b());
    // 旧版响应帧：FFRP + uint32 status + protobuf payload，格式保持不变。
    std::string frame = firefly::detail::EncodeResponse(
        firefly::ErrorCode::kOk, Serialize(resp));
    if (SendRaw(sock, frame) != 0) return 45;
  }
  std::printf("LEGACY_REP_OK\n");
  std::this_thread::sleep_for(300ms);
  reg->Unregister(id);
  nng_close(sock);
  return 0;
}

int NewReq() {
  Stage("new_req: create node");
  auto node = firefly::CreateNode("interop_new_req").value;
  if (!node) return 50;
  Stage("new_req: node ok");
  auto client = node->CreateClient<CalcRequest, CalcResponse>(kService).value;
  if (!client) return 51;
  Stage("new_req: client ok");
  if (!client->WaitForService(10s)) return 52;
  const std::pair<int, int> cases[] = {{10, 32}, {7, 5}};
  for (auto c : cases) {
    auto req = std::make_shared<CalcRequest>();
    req->set_a(c.first);
    req->set_b(c.second);
    auto resp = client->SendRequest(req, 5s);
    if (!resp || resp.code != firefly::ErrorCode::kOk ||
        resp->sum() != c.first + c.second) {
      return 53;
    }
  }
  std::printf("NEW_REQ_OK\n");
  return 0;
}

int NewRep() {
  Stage("new_rep: create node");
  auto node = firefly::CreateNode("interop_new_rep").value;
  if (!node) return 60;
  Stage("new_rep: node ok");
  std::promise<void> done;
  auto future = done.get_future();
  std::atomic<int> calls{0};
  auto service = node->CreateService<CalcRequest, CalcResponse>(
      kService, [&](const std::shared_ptr<const CalcRequest>& req)
                    -> firefly::ServiceResult<CalcResponse> {
        auto resp = std::make_shared<CalcResponse>();
        resp->set_sum(req->a() + req->b());
        if (calls.fetch_add(1) + 1 == 2) done.set_value();
        return {firefly::ErrorCode::kOk, resp};
      }).value;
  if (!service) return 61;
  Stage("new_rep: service ok");
  std::printf("NEW_REP_READY\n");
  std::fflush(stdout);
  if (future.wait_for(20s) != std::future_status::ready) return 62;
  std::printf("NEW_REP_OK\n");
  // 主注册中心过早退出会让 follower 的迟到注销/请求失败；留出旧请求进程收尾时间。
  std::this_thread::sleep_for(1000ms);
  return 0;
}

int LegacyReq() {
  auto reg = Registry();
  if (!WaitRegistered(reg.get(), RegistryKind::kService, kService, true, 10s)) {
    return 70;
  }
  auto urls = ListAddresses(reg.get(), RegistryKind::kService, kService);
  if (urls.empty()) return 71;
  nng_socket sock = NNG_SOCKET_INITIALIZER;
  if (nng_req0_open(&sock) != 0) return 72;
  if (nng_dial(sock, urls.front().c_str(), nullptr, 0) != 0) return 73;
  const std::pair<int, int> cases[] = {{10, 32}, {7, 5}};
  for (auto c : cases) {
    CalcRequest req;
    req.set_a(c.first);
    req.set_b(c.second);
    if (SendRaw(sock, Serialize(req)) != 0) return 74;
    std::string frame;
    if (RecvRaw(sock, &frame, 5000) != 0) return 75;
    firefly::ErrorCode code = firefly::ErrorCode::kSerialization;
    std::string payload;
    if (!firefly::detail::DecodeResponse(frame, &code, &payload) ||
        code != firefly::ErrorCode::kOk) {
      return 76;
    }
    CalcResponse resp;
    if (!resp.ParseFromString(payload) || resp.sum() != c.first + c.second) {
      return 77;
    }
  }
  std::printf("LEGACY_REQ_OK\n");
  nng_close(sock);
  return 0;
}

// ---------------------------------------------------------------------------
// 发现协议兼容：严格按旧版（4aecd32）的 4 字段请求与 "OK\n" 判断实现。
// ---------------------------------------------------------------------------
constexpr const char* kLegacyRegName = "legacy/reg";
constexpr const char* kLegacyRegAddress = "legacy://reg";
constexpr const char* kLegacySvcName = "legacy/reg/svc";
constexpr const char* kLegacySvcAddress = "legacy://service";

int LegacyRegClient() {
  nng_socket req = NNG_SOCKET_INITIALIZER;
  if (nng_req0_open(&req) != 0) return 80;
  const auto url = DiscoveryUrl("FIREFLY_DISCOVERY_REP_URL",
                                "tcp://127.0.0.1:37221");
  if (nng_dial(req, url.c_str(), nullptr, 0) != 0) {
    nng_close(req);
    return 81;
  }
  // 旧版调用方严格比较完整响应；新版返回 "OK <id>\n" 会被误判为失败。
  auto strict = [&](const std::string& line, const std::string& expected) {
    if (SendRaw(req, line) != 0) return false;
    std::string resp;
    return RecvRaw(req, &resp, 3000) == 0 && resp == expected;
  };
  const std::string reg = std::string("REG\twriter\t") + kLegacyRegName + "\t" +
                          kLegacyRegAddress;
  if (!strict(reg, "OK\n")) return 82;
  if (!strict(std::string("HAS\twriter\t") + kLegacyRegName, "OK 1\n")) return 83;
  if (!strict(std::string("LIST\twriter\t") + kLegacyRegName,
              std::string("OK 1\n") + kLegacyRegAddress + "\n")) return 84;
  // 给主实例一次轮询窗口观察 HAS=true（REQ/REP 连续调用可能快于 20ms 轮询）。
  std::this_thread::sleep_for(1000ms);
  const std::string unreg = std::string("UNREG\twriter\t") + kLegacyRegName +
                            "\t" + kLegacyRegAddress;
  if (!strict(unreg, "OK\n")) return 85;
  if (!strict(std::string("HAS\twriter\t") + kLegacyRegName, "OK 0\n")) return 86;
  nng_close(req);
  std::printf("LEGACY_REG_OK\n");
  return 0;
}

int NewRegPrimary() {
  auto reg = Registry();
  EndpointRecord self;
  self.kind = RegistryKind::kReader;
  self.name = "legacy/reg/observer";
  const auto id = reg->Register(self);
  if (id == 0) return 88;
  std::printf("NEW_REG_PRIMARY_READY\n");
  std::fflush(stdout);
  if (!WaitRegistered(reg.get(), RegistryKind::kWriter, kLegacyRegName, true,
                      15s)) {
    return 89;
  }
  const auto result = reg->Query(RegistryKind::kWriter, kLegacyRegName);
  if (result.status != firefly::detail::QueryStatus::kOk ||
      result.records.size() != 1 ||
      result.records.front().address != kLegacyRegAddress) {
    return 90;
  }
  const auto deadline = std::chrono::steady_clock::now() + 15s;
  while (reg->Has(RegistryKind::kWriter, kLegacyRegName) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(20ms);
  }
  if (reg->Has(RegistryKind::kWriter, kLegacyRegName)) return 91;
  reg->Unregister(id);
  firefly::Clear();
  std::printf("NEW_REG_PRIMARY_OK\n");
  return 0;
}

// 旧版 Primary 的最小实现：只认 4 字段 REG/UNREG、LIST/HAS，响应恒为
// "OK\n"；广播为 4 段 "A|kind|name|url"。在启动屏障前预置一个 service，
// 供新版 Follower 的 Watch 初始快照验证。
int LegacyRegPrimary() {
  nng_socket rep = NNG_SOCKET_INITIALIZER;
  nng_socket pub = NNG_SOCKET_INITIALIZER;
  if (nng_rep0_open(&rep) != 0) return 92;
  if (nng_pub0_open(&pub) != 0) {
    nng_close(rep);
    return 93;
  }
  const auto rep_url = DiscoveryUrl("FIREFLY_DISCOVERY_REP_URL",
                                    "tcp://127.0.0.1:37221");
  const auto pub_url = DiscoveryUrl("FIREFLY_DISCOVERY_PUB_URL",
                                    "tcp://127.0.0.1:37222");
  nng_setopt_ms(rep, NNG_OPT_RECVTIMEO, 200);
  if (nng_listen(rep, rep_url.c_str(), nullptr, 0) != 0 ||
      nng_listen(pub, pub_url.c_str(), nullptr, 0) != 0) {
    nng_close(rep);
    nng_close(pub);
    return 94;
  }
  std::map<std::string, std::set<std::string>> urls;
  // 屏障之前就存在的记录：新版 Follower 的 Watch 初始快照必须能拿到它。
  urls[std::string("service\t") + kLegacySvcName].insert(kLegacySvcAddress);
  std::printf("LEGACY_REG_PRIMARY_READY\n");
  std::fflush(stdout);
  const auto deadline = std::chrono::steady_clock::now() + 15s;
  while (std::chrono::steady_clock::now() < deadline) {
    std::string req;
    if (RecvRaw(rep, &req, 200) != 0) continue;
    std::istringstream in(req);
    std::string cmd, kind, name, url;
    std::getline(in, cmd, '\t');
    std::getline(in, kind, '\t');
    std::getline(in, name, '\t');
    std::getline(in, url, '\t');
    const std::string key = kind + "\t" + name;
    std::string resp;
    if (cmd == "REG" || cmd == "UNREG") {
      if (cmd == "REG") {
        urls[key].insert(url);
      } else {
        auto it = urls.find(key);
        if (it != urls.end()) {
          it->second.erase(url);
          if (it->second.empty()) urls.erase(it);
        }
      }
      // 旧版广播没有 id/backend 字段。
      SendRaw(pub, std::string(cmd == "REG" ? "A|" : "R|") + kind + "|" + name +
                       "|" + url);
      resp = "OK\n";
    } else if (cmd == "LIST" || cmd == "HAS") {
      auto it = urls.find(key);
      bool has = it != urls.end() && !it->second.empty();
      if (cmd == "HAS") {
        resp = has ? "OK 1\n" : "OK 0\n";
      } else {
        std::ostringstream out;
        out << "OK " << (has ? it->second.size() : 0) << "\n";
        if (has) {
          for (const auto& u : it->second) out << u << "\n";
        }
        resp = out.str();
      }
    } else {
      resp = "ERR unknown cmd\n";
    }
    SendRaw(rep, resp);
  }
  nng_close(rep);
  nng_close(pub);
  std::printf("LEGACY_REG_PRIMARY_OK\n");
  return 0;
}

int NewRegFollower() {
  auto reg = Registry();
  EndpointRecord rec;
  rec.kind = RegistryKind::kWriter;
  rec.name = kLegacyRegName;
  rec.address = "new://writer";
  const auto id = reg->Register(rec);  // 旧主实例占端口，本进程成为 Follower
  if (id == 0) return 96;
  const auto queried = reg->Query(RegistryKind::kWriter, kLegacyRegName);
  if (queried.status != firefly::detail::QueryStatus::kOk) return 97;
  const auto& found = queried.records;
  if (std::find_if(found.begin(), found.end(), [](const EndpointRecord& r) {
        return r.address == "new://writer";
      }) == found.end()) {
    return 98;
  }
  // Watch 的初始快照必须包含旧主实例在本进程启动前登记的服务：这正是
  // 旧版 LIST 回退 + Follower 主动对账要覆盖的场景。
  std::promise<std::vector<std::string>> snapshot;
  auto future = snapshot.get_future();
  std::atomic<bool> once{false};
  // 空 backend：互操作用例要看全部记录，不按后端过滤。
  const int watch = reg->Watch(
      RegistryKind::kService, kLegacySvcName, std::string(),
      [&](const std::vector<EndpointRecord>& records) {
        if (once.exchange(true)) return;
        std::vector<std::string> addresses;
        for (const auto& r : records) addresses.push_back(r.address);
        snapshot.set_value(std::move(addresses));
      });
  if (watch == 0) return 98;
  if (future.wait_for(10s) != std::future_status::ready) return 99;
  auto addresses = future.get();
  if (std::find(addresses.begin(), addresses.end(), kLegacySvcAddress) ==
      addresses.end()) {
    return 100;
  }
  reg->Unwatch(watch);
  if (!reg->Unregister(id)) return 101;
  if (reg->Has(RegistryKind::kWriter, kLegacyRegName)) return 102;
  firefly::Clear();
  std::printf("NEW_REG_FOLLOWER_OK\n");
  return 0;
}

// 同版本双进程：Writer 先注册并持续发布，Reader 随后启动。旧实现中
// Follower 的 Watch 只读本地广播缓存，永远 dial 不到启动前的 Writer。
int NewPubFirst() {
  auto node = firefly::CreateNode("interop_new_pub_first").value;
  if (!node) return 110;
  auto writer = node->CreateWriter<Chatter>("late/reader/ch").value;
  if (!writer) return 111;
  std::printf("NEW_PUB_FIRST_READY\n");
  std::fflush(stdout);
  for (int round = 0; round < 60; ++round) {
    Chatter msg;
    msg.set_seq(round % 3 + 1);
    msg.set_content("late-reader");
    (void)writer->Write(msg);
    std::this_thread::sleep_for(100ms);
  }
  std::printf("NEW_PUB_FIRST_OK\n");
  return 0;
}

int NewSubLate() {
  auto node = firefly::CreateNode("interop_new_sub_late").value;
  if (!node) return 112;
  std::promise<void> done;
  auto future = done.get_future();
  std::atomic<int> seen{0};
  auto reader = node->CreateReader<Chatter>(
      "late/reader/ch",
      [&](const firefly::MessageContext&,
          const std::shared_ptr<const Chatter>& msg) {
        if (msg->seq() == seen.load() + 1) {
          seen.fetch_add(1);
          if (seen.load() == 3) done.set_value();
        }
        return firefly::CallbackResult::kOk;
      }).value;
  if (!reader) return 113;
  if (future.wait_for(15s) != std::future_status::ready) return 114;
  std::printf("NEW_SUB_LATE_OK seq=3\n");
  return 0;
}

// ---------------- ADR-0010：跨进程域隔离 ----------------
// 两侧各用一个命名域、各一对显式发现地址（由 CTest 按用例给），通道名完全相同。
// A 侧在自己的域里同时建 subscriber 与 publisher：订阅关系成立后发布才有意义，
// 也才能证明数据面真的通了；B 侧只订阅，一帧都不该收到。
//
// 用显式地址而不是派生端口，是为了让这一对端口由用例指定：派生端口写死在
// 37600–38399 里，多进程并行时可能撞上别的用例。
struct DomainEnv {
  std::string name;
  std::string rep_url;
  std::string pub_url;
};

DomainEnv ReadDomainEnv(const char* prefix) {
  const std::string p(prefix);
  DomainEnv out;
  out.name = DiscoveryUrl((p + "NAME").c_str(), "");
  out.rep_url = DiscoveryUrl((p + "REP_URL").c_str(), "");
  out.pub_url = DiscoveryUrl((p + "PUB_URL").c_str(), "");
  return out;
}

std::shared_ptr<firefly::Runtime> CreateDomainRuntime(const char* prefix) {
  const DomainEnv env = ReadDomainEnv(prefix);
  if (env.name.empty() || env.rep_url.empty() || env.pub_url.empty()) {
    std::fprintf(stderr, "%sNAME/REP_URL/PUB_URL must all be set\n", prefix);
    return nullptr;
  }
  firefly::RuntimeOptions options;
  options.domain = env.name;
  options.discovery_rep_url = env.rep_url;
  options.discovery_pub_url = env.pub_url;
  options.drain_budget = 500ms;
  auto created = firefly::Runtime::Create(options);
  if (!created) {
    std::fprintf(stderr, "create domain '%s' on %s failed: %s (code=%d)\n",
                 env.name.c_str(), env.rep_url.c_str(),
                 created.message.c_str(), static_cast<int>(created.code));
    return nullptr;
  }
  return created.value;
}

constexpr const char* kCrossDomainChannel = "cross/domain/chatter";

// A：在自己的域里订阅 + 发布，持续 2 秒。B 若误连到本域的发现中心，必然收到
// 其中至少一帧，因此 A 不需要知道 B 的存在，负向举证交给 B。
int DomainPub() {
  auto runtime = CreateDomainRuntime("FIREFLY_DOMAIN_A_");
  if (!runtime) return 140;
  auto node = runtime->CreateNode("domain_a_node").value;
  if (!node) return 141;

  std::atomic<int> seen{0};
  auto reader = node->CreateReader<Chatter>(
      kCrossDomainChannel,
      [&](const firefly::MessageContext&,
          const std::shared_ptr<const Chatter>& msg) {
        if (msg->seq() >= 1 && msg->seq() <= 3) seen.fetch_add(1);
        return firefly::CallbackResult::kOk;
      }).value;
  auto writer = node->CreateWriter<Chatter>(kCrossDomainChannel).value;
  if (!reader || !writer) return 142;

  // 本域订阅关系成立才谈得上"发布出去了"：没有订阅者时 Write 返回
  // kNoSubscriber，用例会空转成假绿。
  for (int i = 0; i < 1000 && !writer->HasReader(); ++i) {
    std::this_thread::sleep_for(10ms);
  }
  if (!writer->HasReader() || !reader->HasWriter()) return 143;
  std::printf("DOMAIN_A_READY\n");
  std::fflush(stdout);

  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    for (int seq = 1; seq <= 3; ++seq) {
      Chatter msg;
      msg.set_seq(seq);
      msg.set_content("cross-domain");
      const auto status = writer->Write(msg);
      // 对端侧（本域订阅者）只关心有没有帧，丢弃不是错误；只拒绝真正的失败。
      if (status != firefly::WriteStatus::kAccepted &&
          status != firefly::WriteStatus::kNoSubscriber) {
        return 144;
      }
      std::this_thread::sleep_for(50ms);
    }
  }
  if (seen.load() == 0) return 145;  // 本域数据面没通，负向断言就没有意义
  std::printf("DOMAIN_A_OK seen=%d\n", seen.load());
  std::fflush(stdout);
  // 留一段尾巴：B 的负向窗口按"A 已发布"来算，这里保证它覆盖完整。
  std::this_thread::sleep_for(1500ms);
  runtime->Shutdown(500ms);
  return 0;
}

// B：另一个域，同一通道名。等到 A 发布完（含尾巴）为止，一帧都不该到。
int DomainSub() {
  auto runtime = CreateDomainRuntime("FIREFLY_DOMAIN_B_");
  if (!runtime) return 150;
  auto node = runtime->CreateNode("domain_b_node").value;
  if (!node) return 151;

  std::atomic<int> hits{0};
  std::atomic<int> last_seq{0};
  auto reader = node->CreateReader<Chatter>(
      kCrossDomainChannel,
      [&](const firefly::MessageContext&,
          const std::shared_ptr<const Chatter>& msg) {
        last_seq.store(msg->seq());
        hits.fetch_add(1);
        return firefly::CallbackResult::kOk;
      }).value;
  if (!reader) return 152;
  // 本域没有 writer，等不到 HasWriter；只给 SUB 端点一点时间完成订阅。
  std::this_thread::sleep_for(500ms);
  std::printf("DOMAIN_B_READY\n");
  std::fflush(stdout);

  // A 侧发布 2 秒 + 1.5 秒尾巴；这里留 4.5 秒覆盖整段。
  std::this_thread::sleep_for(4500ms);
  if (hits.load() != 0) {
    std::printf("CROSS_DOMAIN_LEAK hits=%d last_seq=%d\n", hits.load(),
                last_seq.load());
    std::fflush(stdout);
    return 153;
  }
  std::printf("DOMAIN_B_OK\n");
  std::fflush(stdout);
  runtime->Shutdown(500ms);
  return 0;
}

// ---------------- ADR-0010：两个域争用同一对端口 ----------------
// 前半（cross_domain_pair）证明「不同地址的域互不可见」；这里证明另一半：
// 两个域被指到同一对端口时，后到者必须**明确失败**（kInvalidConfig，且说清
// 端口属于哪个域），而不是静默加入对方的发现中心，先到者也不受影响。
constexpr const char* kClashChannel = "clash/domain/chatter";
constexpr const char* kClashLateChannel = "clash/domain/late";

// B（先启动）：占住端口成为本域主实例，登记订阅+发布后挂住。对端会在 READY
// 之后启动并尝试在同一对端口上注册——它必须失败。
int DomainHold() {
  auto runtime = CreateDomainRuntime("FIREFLY_DOMAIN_OWNER_");
  if (!runtime) return 160;
  auto node = runtime->CreateNode("domain_owner_node").value;
  if (!node) return 161;

  auto reader = node->CreateReader<Chatter>(
      kClashChannel,
      [](const firefly::MessageContext&,
         const std::shared_ptr<const Chatter>&) {
        return firefly::CallbackResult::kOk;
      }).value;
  auto writer = node->CreateWriter<Chatter>(kClashChannel).value;
  if (!reader || !writer) return 162;
  // 本域的订阅关系成立才说明这张表真的在服务，后续"仍然可用"才有对照。
  for (int i = 0; i < 1000 && !writer->HasReader(); ++i) {
    std::this_thread::sleep_for(10ms);
  }
  if (!writer->HasReader()) return 163;
  std::printf("DOMAIN_OWNER_READY\n");
  std::fflush(stdout);

  // 对端在这段时间里启动、拨号、被判域不符并失败（毫秒级，留 3 秒足够）。
  std::this_thread::sleep_for(3000ms);

  // 隔离复核一：自己的记录还在，没被对端的失败连带清掉。
  if (!writer->HasReader()) {
    std::printf("DOMAIN_OWNER_LOST_RECORD\n");
    std::fflush(stdout);
    return 164;
  }
  // 隔离复核二：主实例身份没让出去，仍能接受新注册。
  auto late_reader = node->CreateReader<Chatter>(
      kClashLateChannel,
      [](const firefly::MessageContext&,
         const std::shared_ptr<const Chatter>&) {
        return firefly::CallbackResult::kOk;
      }).value;
  auto late_writer = node->CreateWriter<Chatter>(kClashLateChannel).value;
  if (!late_reader || !late_writer) {
    std::printf("DOMAIN_OWNER_REJECTS_NEW\n");
    std::fflush(stdout);
    return 165;
  }
  for (int i = 0; i < 1000 && !late_writer->HasReader(); ++i) {
    std::this_thread::sleep_for(10ms);
  }
  if (!late_writer->HasReader() || !runtime->OK()) return 166;
  std::printf("DOMAIN_OWNER_OK\n");
  std::fflush(stdout);
  runtime->Shutdown(500ms);
  return 0;
}

// A（后启动）：另一个域，发现地址与 B 完全相同。第一个端点创建就必须失败：
// 端口归 B 的域所有，本实例永远无法在这里服务。
int DomainClash() {
  auto runtime = CreateDomainRuntime("FIREFLY_DOMAIN_INTRUDER_");
  if (!runtime) return 170;
  auto node = runtime->CreateNode("domain_intruder_node").value;
  if (!node) return 171;

  auto created = node->CreateWriter<Chatter>(kClashChannel);
  if (created) {
    // 成了意味着两个域静默共用了同一张表——正是这条用例要防的形态。
    std::printf("DOMAIN_CLASH_UNEXPECTED_OK\n");
    std::fflush(stdout);
    return 172;
  }
  if (created.code != firefly::ErrorCode::kInvalidConfig) {
    std::printf("DOMAIN_CLASH_WRONG_CODE code=%d\n",
                static_cast<int>(created.code));
    std::printf("%s\n", created.message.c_str());
    std::fflush(stdout);
    return 173;
  }
  // 光说"失败"不够：运维要知道撞的是哪个域。报错必须带上对方的域名。
  const std::string owner = DiscoveryUrl("FIREFLY_DOMAIN_OWNER_NAME", "");
  if (owner.empty() ||
      created.message.find("domain '" + owner + "'") == std::string::npos) {
    std::printf("DOMAIN_CLASH_NO_OWNER owner=%s\n", owner.c_str());
    std::printf("%s\n", created.message.c_str());
    std::fflush(stdout);
    return 174;
  }
  std::printf("DOMAIN_CLASH_OK code=%d\n", static_cast<int>(created.code));
  std::printf("%s\n", created.message.c_str());
  std::fflush(stdout);
  runtime->Shutdown(500ms);
  return 0;
}

// ---------------- 故障转移用例的三个角色 ----------------
// 注册中心的主/从没有对外查询接口，只能按可观察行为区分：主实例的 Query
// 读本地快照恒为 kOk；从实例要走线往返，主实例消失后必然不再是 kOk。
// 这三个模式只用现有公开能力，因此在选举实现之前就能跑起来（先红）。
constexpr const char* kFailoverPrimary = "failover/primary";
constexpr const char* kFailoverFollower = "failover/follower";
constexpr char kPrimaryAddress[] = "new://primary-writer";
constexpr char kFollowerAddress[] = "new://follower-writer";

// A：抢先占端口成为主实例，登记一条记录后挂住，等用例强杀本进程。
int RegistryPrimaryHold() {
  auto reg = Registry();
  EndpointRecord rec;
  rec.kind = RegistryKind::kWriter;
  rec.name = kFailoverPrimary;
  rec.address = kPrimaryAddress;
  if (reg->Register(rec) == 0) return 120;
  std::printf("PRIMARY_HOLD_READY\n");
  std::fflush(stdout);
  // 120s 只是兜底：正常路径由用例强杀，本进程不应自己退出。
  for (int i = 0; i < 1200; ++i) std::this_thread::sleep_for(100ms);
  return 121;
}

// B：作为从实例登记 W2，然后盯住主实例的存亡。
//   · 一次远端查询失败即报 LOST（初值置 1 而不是"连续 N 次"，重同步用例
//     要赶在竞选阈值之前起新主实例，等 5 轮会先把自己选成主实例）；
//   · 之后以 Stats().elections > 0 判定自己已接任。
// 这里不能用“Register 能否拿到 id”当判据：落败的从实例在新主实例立起来
// 之后，它的 Register 会经新主实例成功，看上去像自己当选了（双从用例里
// 两个进程都会误报）。
int RegistryFollowerHold() {
  auto reg = Registry();
  EndpointRecord rec;
  rec.kind = RegistryKind::kWriter;
  rec.name = kFailoverFollower;
  rec.address = kFollowerAddress;
  if (reg->Register(rec) == 0) return 122;  // 主实例必须先于本进程起来
  std::printf("FOLLOWER_HOLD_READY\n");
  std::fflush(stdout);

  bool lost = false;
  bool probe_failed = false;
  bool resynced = false;
  const auto deadline = std::chrono::steady_clock::now() + 40s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!lost) {
      const auto result =
          reg->Query(RegistryKind::kWriter, kFailoverPrimary);
      if (result.status != firefly::detail::QueryStatus::kOk) {
        lost = true;
        std::printf("FOLLOWER_SAW_PRIMARY_LOST\n");
        std::fflush(stdout);
      }
    } else {
      const auto stats = reg->Stats();
      // 注册中心自己的探活也失败过：这才是"恢复时会触发重同步"的前提，
      // 也是用例起新主实例的安全时点（再失败两轮才会竞选）。
      if (!probe_failed && stats.probe_failed > 0) {
        probe_failed = true;
        std::printf("FOLLOWER_PROBE_FAILED\n");
        std::fflush(stdout);
      }
      // 恢复之后把自己的本地记录重发给当前主实例：这是重同步的可观察结果。
      if (!resynced && stats.replayed > 0) {
        resynced = true;
        std::printf("FOLLOWER_RESYNCED\n");
        std::fflush(stdout);
      }
      if (stats.elections > 0) {
        std::printf("FOLLOWER_PROMOTED\n");
        std::fflush(stdout);
        // 留住主实例身份，等第三方进程来查；正常由用例强杀。
        for (int i = 0; i < 600; ++i) std::this_thread::sleep_for(100ms);
        return 0;
      }
    }
    std::this_thread::sleep_for(200ms);
  }
  return 123;
}

// C：主实例已经死透、且没有别的进程抢先时启动，占下端口成为空表主实例。
// 用来验证"新起的进程当选后，原从实例的注册能否补回来"。
int RegistryTakeoverHold() {
  auto reg = Registry();
  EndpointRecord self;
  self.kind = RegistryKind::kWriter;
  self.name = "failover/takeover";
  self.address = "new://takeover";
  if (reg->Register(self) == 0) return 125;
  std::printf("TAKEOVER_READY\n");
  std::fflush(stdout);
  for (int i = 0; i < 600; ++i) std::this_thread::sleep_for(100ms);
  return 126;
}

// C：故障转移之后才启动的第三方，必须能从新主实例查到 B 登记的 W2。
// 若没有进程接任主实例，本进程会自己占下端口、成为空表主实例，因而查不到。
int RegistryProbe() {
  auto reg = Registry();
  const auto deadline = std::chrono::steady_clock::now() + 20s;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto result =
        reg->Query(RegistryKind::kWriter, kFailoverFollower);
    if (result.status == firefly::detail::QueryStatus::kOk) {
      for (const auto& r : result.records) {
        if (r.address == kFollowerAddress) {
          std::printf("PROBE_OK\n");
          std::fflush(stdout);
          return 0;
        }
      }
    }
    std::this_thread::sleep_for(250ms);
  }
  std::printf("PROBE_FAIL\n");
  std::fflush(stdout);
  return 124;
}

// ---------------- 连接归属清理 ----------------
// 客户端进程正常走 Unregister，崩溃/被强杀则不会：记录要靠主实例按 REP 的
// 连接归属回收。角色划分：
//   client_hold <index> : 从实例登记两条记录后挂住，等用例强杀（不注销）
//   reclaim_probe       : 轮询两组记录，确认回收只发生在死掉的那一组
// 两组记录用来验证"不误伤"：按连接回收绝不能变成按名字/按表全清。
constexpr char kReclaimWriterBase[] = "reclaim/client";
constexpr char kReclaimServiceBase[] = "reclaim/service";

std::string ReclaimName(const char* base, int index) {
  return std::string(base) + "-" + std::to_string(index);
}

int RegistryClientHold(int index) {
  auto reg = Registry();
  EndpointRecord writer;
  writer.kind = RegistryKind::kWriter;
  writer.name = ReclaimName(kReclaimWriterBase, index);
  writer.address = "new://reclaim-writer-" + std::to_string(index);
  EndpointRecord service;
  service.kind = RegistryKind::kService;
  service.name = ReclaimName(kReclaimServiceBase, index);
  service.address = "new://reclaim-service-" + std::to_string(index);
  if (reg->Register(writer) == 0) return 127;   // 主实例必须先起来
  if (reg->Register(service) == 0) return 128;
  std::printf("CLIENT_HOLD_READY %d\n", index);
  std::fflush(stdout);
  // 正常路径由用例强杀；本进程不注销、不退出，模拟崩溃的端点进程。
  for (int i = 0; i < 1200; ++i) std::this_thread::sleep_for(100ms);
  return 129;
}

int RegistryReclaimProbe() {
  auto reg = Registry();
  // 记录是否真的还在：状态不是 kOk 只代表主实例暂时不可达，不能当成"已回收"。
  const auto alive = [&](int index) {
    const auto w = reg->Query(RegistryKind::kWriter,
                              ReclaimName(kReclaimWriterBase, index));
    const auto s = reg->Query(RegistryKind::kService,
                              ReclaimName(kReclaimServiceBase, index));
    if (w.status != firefly::detail::QueryStatus::kOk ||
        s.status != firefly::detail::QueryStatus::kOk) {
      return -1;  // 未知
    }
    return (!w.records.empty() && !s.records.empty()) ? 1 : 0;
  };

  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (alive(0) == 1 && alive(1) == 1) break;
    std::this_thread::sleep_for(100ms);
  }
  if (alive(0) != 1 || alive(1) != 1) {
    std::printf("RECLAIM_BOTH_NEVER_VISIBLE\n");
    std::fflush(stdout);
    return 130;
  }
  std::printf("RECLAIM_BOTH_VISIBLE\n");
  std::fflush(stdout);

  // Watch 是另一条观察路径：回收必须派发变更，否则订阅者手里的快照会一直
  // 留着死端点的记录。
  std::atomic<bool> watch_empty{false};
  const int watch = reg->Watch(
      RegistryKind::kWriter, ReclaimName(kReclaimWriterBase, 0), std::string(),
      [&](const std::vector<EndpointRecord>& records) {
        if (records.empty()) watch_empty.store(true);
      });
  if (watch == 0) return 132;

  while (std::chrono::steady_clock::now() < deadline) {
    const int a = alive(0);
    const int b = alive(1);
    if (a == 0 && b == 0) {
      std::printf("RECLAIM_COLLATERAL\n");
      std::fflush(stdout);
      return 133;
    }
    if (a == 0 && b == 1) {
      // 给广播留一点余量：Query 走 REP，Watch 走 PUB，两条路径不同。
      for (int i = 0; i < 20 && !watch_empty.load(); ++i) {
        std::this_thread::sleep_for(100ms);
      }
      if (!watch_empty.load()) {
        std::printf("RECLAIM_WATCH_STALE\n");
        std::fflush(stdout);
        return 134;
      }
      std::printf("RECLAIMED_OK\n");
      std::fflush(stdout);
      reg->Unwatch(watch);
      return 0;
    }
    std::this_thread::sleep_for(100ms);
  }
  std::printf("RECLAIM_FAIL\n");
  std::fflush(stdout);
  reg->Unwatch(watch);
  return 135;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return 90;
  const std::string mode = argv[1];
  Stage("mode=" + mode);
  // 发现协议模式自行管理 Init/Clear（raw NNG 端点需要精确控制主/从角色）。
  if (mode == "legacy_reg_client") return LegacyRegClient();
  if (mode == "legacy_reg_primary") return LegacyRegPrimary();
  // 域隔离模式自己持有 Runtime，也不走默认域：否则会顺带占掉默认端口。
  if (mode == "domain_pub") return DomainPub();
  if (mode == "domain_sub") return DomainSub();
  if (mode == "domain_hold") return DomainHold();
  if (mode == "domain_clash") return DomainClash();
  Stage("init");
  if (!firefly::Init(("interop_" + mode).c_str())) {
    Stage("init failed");
    return 91;
  }
  Stage("init ok");
  int rc = 92;
  if (mode == "legacy_pub") rc = LegacyPub();
  else if (mode == "new_sub") rc = NewSub();
  else if (mode == "new_pub") rc = NewPub();
  else if (mode == "legacy_sub") rc = LegacySub();
  else if (mode == "legacy_rep") rc = LegacyRep();
  else if (mode == "new_req") rc = NewReq();
  else if (mode == "new_rep") rc = NewRep();
  else if (mode == "legacy_req") rc = LegacyReq();
  else if (mode == "new_reg_primary") rc = NewRegPrimary();
  else if (mode == "new_reg_follower") rc = NewRegFollower();
  else if (mode == "new_pub_first") rc = NewPubFirst();
  else if (mode == "new_sub_late") rc = NewSubLate();
  else if (mode == "registry_primary_hold") rc = RegistryPrimaryHold();
  else if (mode == "registry_follower_hold") rc = RegistryFollowerHold();
  else if (mode == "registry_takeover_hold") rc = RegistryTakeoverHold();
  else if (mode == "registry_probe") rc = RegistryProbe();
  else if (mode == "registry_client_hold")
    rc = RegistryClientHold(argc > 2 ? std::atoi(argv[2]) : 0);
  else if (mode == "registry_reclaim_probe") rc = RegistryReclaimProbe();
  firefly::Clear();
  Stage("done rc=" + std::to_string(rc));
  return rc;
}
