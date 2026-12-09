// 域隔离契约：同一进程内的两个命名域各有一套发现中心，记录互不可见；
// 端口碰撞、以及「命名域主实例收到无声明请求」都必须显式失败，不允许静默
// 合并成一张表。默认域仍走旧线协议（不带域声明行），保持与旧版进程互通。
//
// 最后一段验端点级隔离：记录互不可见只是第一层，数据面也必须各走各的——
// 两个域用完全相同的通道名与服务名时，发布的消息不得跨域到达订阅者，请求
// 也不得落到别的域的服务上。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "backends/nng/registry.h"
#include "core/domain.h"
#include "firefly/firefly.h"
#include "test_messages.pb.h"

namespace {

using namespace std::chrono_literals;

int g_failures = 0;

void Expect(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

void SleepMs(int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

using firefly::detail::DomainRequest;
using firefly::detail::EndpointRecord;
using firefly::detail::ResolveDomain;
using firefly::detail::ResolvedDomain;
using firefly::discovery::Kind;
using firefly::discovery::Registry;
using firefly::test::CalcRequest;
using firefly::test::CalcResponse;
using firefly::test::Chatter;

ResolvedDomain ResolveNamed(const std::string& name) {
  DomainRequest request;
  request.domain = name;
  ResolvedDomain out;
  std::string error;
  if (!ResolveDomain(request, &out, &error)) {
    std::fprintf(stderr, "resolve '%s' failed: %s\n", name.c_str(),
                 error.c_str());
  }
  return out;
}

EndpointRecord MakeWriter(const std::string& name, const std::string& address) {
  EndpointRecord rec;
  rec.kind = Kind::kWriter;
  rec.name = name;
  rec.address = address;
  return rec;
}

// 建一个命名域实例；失败时打印原因并返回 nullptr，让用例以断言失败告终。
std::shared_ptr<firefly::Runtime> MakeRuntime(const char* domain) {
  firefly::RuntimeOptions options;
  options.domain = domain;
  options.drain_budget = std::chrono::milliseconds(500);
  auto created = firefly::Runtime::Create(options);
  if (!created) {
    std::fprintf(stderr, "create runtime '%s' failed: %s (code=%d)\n", domain,
                 created.message.c_str(), static_cast<int>(created.code));
    return nullptr;
  }
  return created.value;
}

// 域名与地址解析：确定性、成对、非法输入一律拒绝。
void TestResolution() {
  const ResolvedDomain a = ResolveNamed("firefly-domain-alpha");
  const ResolvedDomain b = ResolveNamed("firefly-domain-alpha");
  Expect(a.rep_url == b.rep_url && a.pub_url == b.pub_url,
         "derived addresses are deterministic");
  Expect(a.rep_url != a.pub_url, "derived pair uses two distinct ports");

  ResolvedDomain out;
  std::string error;

  DomainRequest unpaired;
  unpaired.domain = "firefly-domain-unpaired";
  unpaired.discovery_rep_url = "tcp://127.0.0.1:1";
  Expect(!ResolveDomain(unpaired, &out, &error),
         "named domain rejects a single-sided address override");
  Expect(!error.empty(), "unpaired override explains itself");

  DomainRequest illegal;
  illegal.domain = "has space";
  Expect(!ResolveDomain(illegal, &out, &error),
         "domain name with a space is rejected");

  DomainRequest same;
  same.domain = "firefly-domain-same";
  same.discovery_rep_url = "tcp://127.0.0.1:2";
  same.discovery_pub_url = "tcp://127.0.0.1:2";
  Expect(!ResolveDomain(same, &out, &error),
         "identical REP and PUB addresses are rejected");
}

// 两个命名域各自登记同名通道：互相查不到，也不会覆盖对方的记录。
void TestIsolation() {
  const ResolvedDomain alpha_domain = ResolveNamed("firefly-domain-alpha");
  const ResolvedDomain beta_domain = ResolveNamed("firefly-domain-beta");
  Registry alpha(alpha_domain.name, alpha_domain.rep_url, alpha_domain.pub_url);
  Registry beta(beta_domain.name, beta_domain.rep_url, beta_domain.pub_url);
  Expect(alpha.Start(), "alpha starts as its own primary");
  Expect(beta.Start(), "beta starts as its own primary");

  const std::string channel = "domain-isolation/chatter";
  const auto alpha_id = alpha.Register(MakeWriter(channel, "tcp://127.0.0.1:1"));
  Expect(alpha_id != 0, "alpha registers a writer");
  Expect(beta.Query(Kind::kWriter, channel).records.empty(),
         "beta cannot see alpha's record");
  Expect(!beta.Has(Kind::kWriter, channel), "beta has no matching record");

  const auto beta_id = beta.Register(MakeWriter(channel, "tcp://127.0.0.1:2"));
  Expect(beta_id != 0, "beta registers the same channel name");
  const auto alpha_view = alpha.Query(Kind::kWriter, channel).records;
  Expect(alpha_view.size() == 1, "alpha still sees exactly its own record");
  Expect(!alpha_view.empty() && alpha_view[0].address == "tcp://127.0.0.1:1",
         "alpha's record is not replaced by beta's");

  // 端口碰撞：另一个域名被映射到 alpha 的端口时必须启动失败，而不是加入
  // alpha 的发现中心。
  Registry clash("firefly-domain-gamma", alpha_domain.rep_url,
                 alpha_domain.pub_url);
  Expect(!clash.Start(), "a different domain on the same port fails to start");

  // 反向：无域声明的请求（旧版从实例或默认域）不得加入命名域。
  Registry undeclared("", alpha_domain.rep_url, alpha_domain.pub_url);
  Expect(!undeclared.Start(),
         "a named primary rejects requests without a domain declaration");
}

// 端点级隔离：两个命名域用完全相同的通道名与服务名。记录互不可见只是第一层；
// 数据面也必须各走各的——订阅者收不到别的域的发布，请求不会落到别的域的服务上。
void TestEndpointIsolation() {
  const std::string channel = "endpoint-isolation/chatter";
  const std::string service_name = "endpoint-isolation/echo";

  auto alpha = MakeRuntime("firefly-endpoint-alpha");
  auto beta = MakeRuntime("firefly-endpoint-beta");
  Expect(alpha != nullptr && beta != nullptr, "both named domains start");
  if (!alpha || !beta) return;

  auto alpha_node = alpha->CreateNode("alpha_node").value;
  auto beta_node = beta->CreateNode("beta_node").value;
  Expect(alpha_node != nullptr && beta_node != nullptr, "one node per domain");
  if (!alpha_node || !beta_node) return;

  // ---- Pub/Sub：同名通道，消息不得跨域 ----
  std::atomic<int> alpha_hits{0};
  std::atomic<int> beta_hits{0};
  std::atomic<long long> alpha_seq{-1};
  std::atomic<long long> beta_seq{-1};

  const auto record = [](std::atomic<int>& hits, std::atomic<long long>& seq) {
    return [&hits, &seq](const firefly::MessageContext&,
                         const std::shared_ptr<const Chatter>& msg) {
      seq.store(msg->seq());
      hits.fetch_add(1);
      return firefly::CallbackResult::kOk;
    };
  };

  auto alpha_reader = alpha_node
                          ->CreateReader<Chatter>(channel,
                                                  record(alpha_hits, alpha_seq))
                          .value;
  auto beta_reader = beta_node
                         ->CreateReader<Chatter>(channel,
                                                 record(beta_hits, beta_seq))
                         .value;
  auto alpha_writer = alpha_node->CreateWriter<Chatter>(channel).value;
  auto beta_writer = beta_node->CreateWriter<Chatter>(channel).value;
  Expect(alpha_reader && beta_reader && alpha_writer && beta_writer,
         "endpoints created in both domains");
  if (!alpha_reader || !beta_reader || !alpha_writer || !beta_writer) return;

  const auto subscribed = [&] {
    return alpha_writer->HasReader() && beta_writer->HasReader() &&
           alpha_reader->HasWriter() && beta_reader->HasWriter();
  };
  for (int i = 0; i < 500 && !subscribed(); ++i) SleepMs(10);
  Expect(subscribed(), "every domain forms its own subscription");

  Chatter from_alpha;
  from_alpha.set_seq(1);
  from_alpha.set_content("alpha");
  Expect(alpha_writer->Write(from_alpha) == firefly::WriteStatus::kAccepted,
         "alpha publishes");
  for (int i = 0; i < 200 && alpha_hits.load() == 0; ++i) SleepMs(10);
  Expect(alpha_hits.load() == 1 && alpha_seq.load() == 1,
         "alpha reader receives alpha's message");

  SleepMs(400);  // 负向窗口：跨域投递若存在，这段时间足够走一个来回
  Expect(beta_hits.load() == 0, "beta reader never sees alpha's message");

  Chatter from_beta;
  from_beta.set_seq(2);
  from_beta.set_content("beta");
  Expect(beta_writer->Write(from_beta) == firefly::WriteStatus::kAccepted,
         "beta publishes");
  for (int i = 0; i < 200 && beta_hits.load() == 0; ++i) SleepMs(10);
  Expect(beta_hits.load() == 1 && beta_seq.load() == 2,
         "beta reader receives beta's message");

  SleepMs(300);
  Expect(alpha_hits.load() == 1, "alpha reader never sees beta's message");

  // ---- RPC：同名服务，请求只能落到本域的服务上 ----
  auto alpha_service = alpha_node
                           ->CreateService<CalcRequest, CalcResponse>(
                               service_name,
                               [](const std::shared_ptr<const CalcRequest>& req)
                                   -> firefly::ServiceResult<CalcResponse> {
                                 auto resp = std::make_shared<CalcResponse>();
                                 resp->set_sum(req->a() + req->b() + 1000);
                                 return {firefly::ErrorCode::kOk, resp};
                               })
                           .value;
  Expect(alpha_service != nullptr, "alpha creates the service");

  auto alpha_client =
      alpha_node->CreateClient<CalcRequest, CalcResponse>(service_name).value;
  auto beta_client =
      beta_node->CreateClient<CalcRequest, CalcResponse>(service_name).value;
  Expect(alpha_client && beta_client, "both domains create clients");
  if (!alpha_client || !beta_client) return;

  Expect(alpha_client->WaitForService(3s), "alpha discovers its own service");
  Expect(!beta_client->WaitForService(800ms),
         "beta cannot discover alpha's service");

  auto request = std::make_shared<CalcRequest>();
  request->set_a(1);
  request->set_b(2);
  const auto unrouted = beta_client->SendRequest(request, 800ms);
  Expect(unrouted.code == firefly::ErrorCode::kServiceNotFound,
         "beta call finds no service before beta registers one");

  auto beta_service = beta_node
                          ->CreateService<CalcRequest, CalcResponse>(
                              service_name,
                              [](const std::shared_ptr<const CalcRequest>& req)
                                  -> firefly::ServiceResult<CalcResponse> {
                                auto resp = std::make_shared<CalcResponse>();
                                resp->set_sum(req->a() + req->b() + 2000);
                                return {firefly::ErrorCode::kOk, resp};
                              })
                          .value;
  Expect(beta_service != nullptr, "beta creates the same service name");
  Expect(beta_client->WaitForService(3s), "beta discovers its own service");

  const auto beta_answer = beta_client->SendRequest(request, 2s);
  Expect(beta_answer && beta_answer->sum() == 2003,
         "beta request is served by beta's service");
  const auto alpha_answer = alpha_client->SendRequest(request, 2s);
  Expect(alpha_answer && alpha_answer->sum() == 1003,
         "alpha request is served by alpha's service");

  alpha->Shutdown();
  beta->Shutdown();
}

// 默认域保持旧行为：从实例不带声明行，主实例照常接受。
void TestDefaultDomainStillLegacy() {
  Registry primary("", "", "");
  Expect(primary.Start(), "default domain primary starts");
  Registry follower("", primary.rep_url(), primary.pub_url());
  Expect(follower.Start(), "default domain follower starts on legacy protocol");

  const std::string channel = "domain-legacy/chatter";
  const auto id = follower.Register(MakeWriter(channel, "tcp://127.0.0.1:3"));
  Expect(id != 0, "follower registers through the legacy request format");
  Expect(primary.Has(Kind::kWriter, channel),
         "primary received the follower's record");
}

}  // namespace

int main() {
  TestResolution();
  TestIsolation();
  TestEndpointIsolation();
  TestDefaultDomainStillLegacy();
  if (g_failures != 0) {
    std::fprintf(stderr, "domain isolation: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("domain isolation OK\n");
  return 0;
}
