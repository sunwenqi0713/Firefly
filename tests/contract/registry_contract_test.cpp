// registry_contract_test.cpp：IRegistry 记录模型契约（多记录 / 生命周期 / 注册失败）。
// 并发时序由 promise/future 控制；NNG 后端下每个用例使用独立的发现中心地址，
// 内存后端不需要网络地址。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/injection.h"
#include "core/registry.h"
#include "core/transport.h"
#if FIREFLY_WITH_NNG
#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>
#include "backends/nng/net.h"
#endif
#include "firefly/firefly.h"
#include "test_messages.pb.h"

using namespace std::chrono_literals;
using firefly::CallbackResult;
using firefly::ErrorCode;
using firefly::WriteStatus;
using firefly::detail::Deadline;
using firefly::detail::DefaultRegistry;
using firefly::detail::EndpointRecord;
using firefly::detail::IEndpointFactory;
using firefly::detail::IRegistry;
using firefly::detail::Publisher;
using firefly::detail::QueryResult;
using firefly::detail::QueryStatus;
using firefly::detail::RegistryKind;
using firefly::detail::RpcRequester;
using firefly::detail::RpcResponder;
using firefly::detail::Subscriber;
using firefly::detail::TransferStatus;
using firefly::test::CalcRequest;
using firefly::test::CalcResponse;
using firefly::test::Chatter;

namespace {

int Check(bool cond, int line) { return cond ? 0 : line; }

template <class Predicate>
bool WaitUntil(Predicate pred, std::chrono::milliseconds limit) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::yield();
  }
  return true;
}

// Query 现在是「三态 + 记录集」。本文件断言的是记录模型本身，因此只取记录；
// 超时/不可达与"空快照"的区分由 rpc_timing_test 的超时预算用例覆盖。
std::vector<EndpointRecord> Records(RegistryKind kind, const std::string& name,
                                    const std::string& backend = std::string()) {
  const auto result = DefaultRegistry()->Query(kind, name, backend);
  if (result.status != QueryStatus::kOk) return {};
  return result.records;
}

#if FIREFLY_WITH_NNG
// 用 NNG 临时监听端口取两个空闲端口，避免与固定 37221/37222 冲突。
std::pair<int, int> PickFreePorts() {
  std::vector<nng_socket> socks;
  std::vector<nng_listener> listeners;
  std::vector<std::string> urls;
  for (int i = 0; i < 2; ++i) {
    nng_socket sock = NNG_SOCKET_INITIALIZER;
    nng_listener listener = NNG_LISTENER_INITIALIZER;
    std::string url;
    if (nng_pub0_open(&sock) != 0 ||
        !firefly::detail::BindTcpLoopbackPort(sock, &listener, &url, nullptr)) {
      for (auto s : socks) nng_close(s);
      return {};
    }
    socks.push_back(sock);
    listeners.push_back(listener);
    urls.push_back(url);
  }
  auto port_of = [](const std::string& url) {
    const auto pos = url.rfind(':');
    return pos == std::string::npos ? 0 : std::stoi(url.substr(pos + 1));
  };
  const auto result = std::make_pair(port_of(urls[0]), port_of(urls[1]));
  for (auto s : socks) nng_close(s);
  return result;
}
#endif

// 固定端口：本用例在 CTest 里带 RESOURCE_LOCK 串行执行，端口不会被并发占用。
// 用随机端口反而会落进上一个用例 TIM_WAIT 的区间，触发 follower 竞选慢路径。
constexpr int kRepPort = 37331;
constexpr int kPubPort = 37332;

bool StartCase(const char* name) {
#if FIREFLY_WITH_NNG
  firefly::detail::DiscoveryConfig config;
  config.rep_url = "tcp://127.0.0.1:" + std::to_string(kRepPort);
  config.pub_url = "tcp://127.0.0.1:" + std::to_string(kPubPort);
  firefly::detail::ConfigureDiscovery(config);
#else
  (void)name;
#endif
  return firefly::Init(name);
}

Chatter MakeMsg(int seq) {
  Chatter msg;
  msg.set_seq(seq);
  msg.set_content("registry-contract");
  return msg;
}

// ---------- 两个同通道 Reader 分属不同 Node：删一个另一个仍收消息 ----------
int TestTwoReadersIsolatedDeletion() {
  if (!StartCase("two_readers")) return 1;
  {
    auto node_a = firefly::CreateNode("reader_node_a").value;
    auto node_b = firefly::CreateNode("reader_node_b").value;
    const std::string channel = "two_readers";
    auto writer = node_a->CreateWriter<Chatter>(channel).value;
    if (!writer) return 2;

    std::promise<void> got;
    auto got_future = got.get_future();
    std::atomic<bool> signaled{false};
    auto reader_b = node_b->CreateReader<Chatter>(
        channel, [&](const firefly::MessageContext&,
                     const std::shared_ptr<const Chatter>& msg) {
          if (msg->seq() == 77 && !signaled.exchange(true)) got.set_value();
          return CallbackResult::kOk;
        }).value;
    auto reader_a = node_a->CreateReader<Chatter>(channel).value;
    if (!reader_a || !reader_b) return 3;

    if (int e = Check(WaitUntil(
                          [&] {
                            return Records(RegistryKind::kReader, channel)
                                       .size() == 2;
                          },
                          3s),
                      4)) {
      return e;
    }
    if (!node_a->DeleteReader(channel)) return 5;
    if (node_a->GetReader<Chatter>(channel) != nullptr) return 6;
    if (node_b->GetReader<Chatter>(channel) == nullptr) return 7;
    if (Records(RegistryKind::kReader, channel).size() != 1) {
      return 8;
    }

    for (int i = 0; i < 300 && got_future.wait_for(0ms) != std::future_status::ready; ++i) {
      writer->Write(MakeMsg(77));
      std::this_thread::yield();
    }
    if (int e = Check(got_future.wait_for(2s) == std::future_status::ready, 9)) {
      return e;
    }
  }
  firefly::Clear();
  return 0;
}

// ---------- Reader 启动期间新增 Writer 最终被发现 ----------
int TestWriterAddedAfterReaderStarts() {
  if (!StartCase("late_writer")) return 20;
  {
    auto node = firefly::CreateNode("late_node").value;
    const std::string channel = "late_writer";
    std::promise<void> got;
    auto got_future = got.get_future();
    std::atomic<bool> signaled{false};
    auto reader = node->CreateReader<Chatter>(
        channel, [&](const firefly::MessageContext&,
                     const std::shared_ptr<const Chatter>& msg) {
          if (msg->seq() == 42 && !signaled.exchange(true)) got.set_value();
          return CallbackResult::kOk;
        }).value;
    if (!reader) return 21;
    if (int e = Check(WaitUntil(
                          [&] {
                            return !Records(RegistryKind::kReader, channel)
                                        .empty();
                          },
                          3s),
                      22)) {
      return e;
    }
    auto writer = node->CreateWriter<Chatter>(channel).value;
    if (!writer) return 23;
    for (int i = 0; i < 300 && got_future.wait_for(0ms) != std::future_status::ready; ++i) {
      writer->Write(MakeMsg(42));
      std::this_thread::yield();
    }
    if (int e = Check(got_future.wait_for(2s) == std::future_status::ready, 24)) {
      return e;
    }
  }
  firefly::Clear();
  return 0;
}

// ---------- Clear / 销毁 / 再次 Init 后查不到旧记录 ----------
int TestClearAndReinitNoStaleRecords() {
  if (!StartCase("clear_reinit")) return 30;
  const std::string channel = "stale";
  {
    auto node = firefly::CreateNode("stale_node").value;
    auto writer = node->CreateWriter<Chatter>(channel).value;
    if (!writer) return 31;
    if (Records(RegistryKind::kWriter, channel).empty()) {
      return 32;
    }
  }
  firefly::Clear();
  // Query 会惰性重启发现中心；重启后必须看不到旧记录。
  if (!Records(RegistryKind::kWriter, channel).empty()) {
    return 33;
  }
  firefly::Clear();
  if (!StartCase("clear_reinit_2")) return 34;
  if (!Records(RegistryKind::kWriter, channel).empty()) {
    return 35;
  }
  firefly::Clear();
  return 0;
}

// ---------- 多记录 + backend 过滤 + 按 id 注销 ----------
int TestMultiRecordAndBackendFilter() {
  if (!StartCase("backend_filter")) return 40;
  auto reg = DefaultRegistry();
  EndpointRecord a;
  a.kind = RegistryKind::kService;
  a.name = "filter";
  a.address = "tcp://127.0.0.1:41001";
  a.backend = "nng";
  EndpointRecord b = a;
  b.address = "tcp://127.0.0.1:41002";
  b.backend = "fake";
  const auto id_a = reg->Register(a);
  const auto id_b = reg->Register(b);
  if (id_a == 0 || id_b == 0 || id_a == id_b) return 41;
  if (Records(RegistryKind::kService, a.name).size() != 2) return 42;
  if (Records(RegistryKind::kService, a.name, "nng").size() != 1) return 43;
  if (Records(RegistryKind::kService, a.name, "fake").size() != 1) return 44;
  reg->Unregister(id_a);
  if (Records(RegistryKind::kService, a.name, "nng").size() != 0) return 45;
  if (Records(RegistryKind::kService, a.name, "fake").size() != 1) return 46;
  reg->Unregister(id_b);
  firefly::Clear();
  return 0;
}

// ---------- 注册失败：关闭已创建端点，不留工作线程/监听器 ----------
struct FailRegistry final : IRegistry {
  firefly::detail::EndpointRecordId Register(const EndpointRecord&) override {
    ++calls;
    return 0;
  }
  bool Unregister(firefly::detail::EndpointRecordId) override { return true; }
  QueryResult Query(RegistryKind, const std::string&, const std::string&,
                    Deadline) override {
    return {QueryStatus::kOk, {}};
  }
  bool Has(RegistryKind, const std::string&, const std::string&) override {
    return false;
  }
  int Watch(RegistryKind, const std::string&, const std::string&,
            firefly::detail::WatchCallback&&) override {
    return 0;
  }
  void Unwatch(int) override {}
  void Clear() override {}
  int calls = 0;
};

struct CountingPublisher final : Publisher {
  explicit CountingPublisher(int* closes) : closes_(closes) {}
  TransferStatus Bind(std::string* endpoint, std::string*) override {
    *endpoint = "fake://bind";
    return TransferStatus::kOk;
  }
  TransferStatus Send(const std::string&) override { return TransferStatus::kOk; }
  void Close() override { ++*closes_; }
  int* closes_;
};

struct CountingSubscriber final : Subscriber {
  explicit CountingSubscriber(int* closes, int* receives)
      : closes_(closes), receives_(receives) {}
  TransferStatus UpdatePublishers(
      const std::vector<std::string>&) override {
    return TransferStatus::kOk;
  }
  TransferStatus Receive(std::string*, firefly::detail::Deadline) override {
    ++*receives_;
    return TransferStatus::kTimeout;
  }
  void Close() override { ++*closes_; }
  int* closes_;
  int* receives_;
};

struct CountingResponder final : RpcResponder {
  explicit CountingResponder(int* closes) : closes_(closes) {}
  TransferStatus Bind(std::string* endpoint, std::string*) override {
    *endpoint = "fake://rep";
    return TransferStatus::kOk;
  }
  TransferStatus Receive(std::string*, std::unique_ptr<firefly::detail::ReplyToken>*,
                         firefly::detail::Deadline) override {
    return TransferStatus::kTimeout;
  }
  TransferStatus Reply(std::unique_ptr<firefly::detail::ReplyToken>,
                       const std::string&, firefly::detail::Deadline) override {
    return TransferStatus::kOk;
  }
  void Close() override { ++*closes_; }
  int* closes_;
};

struct CountingRequester final : RpcRequester {
  TransferStatus Exchange(const std::string&, const std::string&,
                          firefly::detail::Deadline, std::string*) override {
    return TransferStatus::kTimeout;
  }
  void Close() override {}
};

struct CountingEndpoints final : IEndpointFactory {
  const char* BackendName() const override { return "counting"; }
  std::unique_ptr<Publisher> CreatePublisher() override {
    return std::make_unique<CountingPublisher>(&publisher_closes);
  }
  std::unique_ptr<Subscriber> CreateSubscriber() override {
    return std::make_unique<CountingSubscriber>(&subscriber_closes, &receives);
  }
  std::unique_ptr<RpcRequester> CreateRequester() override {
    return std::make_unique<CountingRequester>();
  }
  std::unique_ptr<RpcResponder> CreateResponder() override {
    return std::make_unique<CountingResponder>(&responder_closes);
  }
  int publisher_closes = 0;
  int subscriber_closes = 0;
  int responder_closes = 0;
  int receives = 0;
};

int TestRegisterFailureNoResidual() {
  if (!StartCase("register_fail")) return 50;
  {
    auto ctx = std::make_shared<firefly::detail::InjectionContext>();
    auto endpoints = std::make_shared<CountingEndpoints>();
    auto reg = std::make_shared<FailRegistry>();
    ctx->endpoints = endpoints;
    ctx->registry = reg;
    auto node = firefly::CreateNode("fail_node", "", ctx).value;
    if (!node) return 51;

    auto writer = node->CreateWriter<Chatter>("fail");
    if (int e = Check(!writer && writer.code == ErrorCode::kTransport, 52)) return e;
    if (int e = Check(endpoints->publisher_closes == 1, 53)) return e;

    auto reader = node->CreateReader<Chatter>("fail");
    if (int e = Check(!reader && reader.code == ErrorCode::kTransport, 54)) return e;
    if (int e = Check(endpoints->subscriber_closes == 1, 55)) return e;
    if (int e = Check(endpoints->receives == 0, 56)) return e;  // 未启动收线程

    auto service = node->CreateService<CalcRequest, CalcResponse>(
        "fail_svc", [](const std::shared_ptr<const CalcRequest>& req) {
          auto r = std::make_shared<CalcResponse>();
          r->set_sum(req->a() + req->b());
          return firefly::ServiceResult<CalcResponse>{ErrorCode::kOk, r};
        });
    if (int e = Check(!service && service.code == ErrorCode::kTransport, 57)) return e;
    if (int e = Check(endpoints->responder_closes == 1, 58)) return e;
    if (int e = Check(reg->calls == 3, 59)) return e;
  }
  firefly::Clear();
  return 0;
}

// 诊断计数：注册/注销/查询结局/派发/记录数各自可观测，Clear 之后归零。
// 用增量断言，避免被同一用例内的其他查询（包括辅助函数发起的）干扰。
int TestRegistryStats() {
  if (!StartCase("registry_stats")) return 60;
  auto reg = firefly::detail::DefaultRegistry();
  const std::string channel = "registry_stats_ch";

  const auto base = reg->Stats();
  // 每个 case 用独立端口重新 Init，本进程必然成为主实例：故障转移相关的
  // 三个计数（探活失败、当选、重放）在主实例上恒为 0。
  if (int e = Check(base.records == 0 && base.registered == 0 &&
                        base.query_ok == 0 && base.query_failed == 0 &&
                        base.probe_failed == 0 && base.elections == 0 &&
                        base.replayed == 0,
                    61)) {
    return e;
  }

  std::atomic<int> dispatches{0};
  const int watch = reg->Watch(RegistryKind::kReader, channel, "",
                               [&](const std::vector<EndpointRecord>&) {
                                 dispatches.fetch_add(1);
                               });
  if (int e = Check(watch != 0, 62)) return e;

  EndpointRecord rec;
  rec.kind = RegistryKind::kReader;
  rec.name = channel;
  const auto id = reg->Register(rec);
  if (int e = Check(id != 0, 63)) return e;
  if (int e = Check(WaitUntil([&] { return dispatches.load() >= 1; }, 3s), 64)) {
    return e;
  }

  const auto ok = reg->Query(RegistryKind::kReader, channel);
  if (int e = Check(
          ok.status == QueryStatus::kOk && ok.records.size() == 1, 65)) {
    return e;
  }
  // 已过期的 deadline 必须计入失败，不能折叠成"没有记录"。
  const auto expired = reg->Query(RegistryKind::kReader, channel, "",
                                  std::chrono::steady_clock::now() - 1ms);
  if (int e = Check(expired.status == QueryStatus::kTimeout, 66)) return e;

  if (int e = Check(reg->Unregister(id), 67)) return e;
  if (int e = Check(WaitUntil([&] { return dispatches.load() >= 2; }, 3s), 68)) {
    return e;
  }

  const auto after = reg->Stats();
  if (int e = Check(after.registered == base.registered + 1, 69)) return e;
  if (int e = Check(after.unregistered == base.unregistered + 1, 70)) return e;
  if (int e = Check(after.records == 0, 71)) return e;
  if (int e = Check(after.query_ok == base.query_ok + 1, 72)) return e;
  if (int e = Check(after.query_failed == base.query_failed + 1, 73)) return e;
  if (int e = Check(after.watch_dispatched >= base.watch_dispatched + 2, 74)) {
    return e;
  }

  reg->Unwatch(watch);
  firefly::Clear();
  const auto cleared = firefly::detail::DefaultRegistry()->Stats();
  if (int e = Check(cleared.registered == 0 && cleared.records == 0 &&
                        cleared.watch_dispatched == 0 && cleared.query_ok == 0 &&
                        cleared.probe_failed == 0 && cleared.elections == 0 &&
                        cleared.replayed == 0,
                    75)) {
    return e;
  }
  return 0;
}

}  // namespace

int main() {
  struct Case {
    const char* name;
    int (*fn)();
  } cases[] = {
      {"two_readers_isolated_deletion", TestTwoReadersIsolatedDeletion},
      {"writer_added_after_reader_starts", TestWriterAddedAfterReaderStarts},
      {"clear_and_reinit_no_stale_records", TestClearAndReinitNoStaleRecords},
      {"multi_record_and_backend_filter", TestMultiRecordAndBackendFilter},
      {"register_failure_no_residual", TestRegisterFailureNoResidual},
      {"stats_counters", TestRegistryStats},
  };
  for (const auto& c : cases) {
    if (int e = c.fn()) {
      std::printf("registry_contract: %s FAILED at line %d\n", c.name, e);
      return e;
    }
  }
  std::printf("registry_contract: all %zu cases passed\n",
              sizeof(cases) / sizeof(cases[0]));
  return 0;
}
