// 回归：注册、发现快照、对端存在性与就绪判定使用同一后端规则。
//
// 分两层验证，都用当前构建的默认注入（ON=NNG，OFF=内存），因此同一份断言
// 同时覆盖两种后端实现：
//   A. IRegistry 语义：Query/Has/Watch 都按 backend 过滤，空串保持"不过滤"
//      的旧语义；同名不同后端的记录并存时互不覆盖。
//   B. Core 端到端：同名但后端不兼容的记录不得让 Client 就绪，也不得被选中
//      做 RPC；真实后端的 Service 上线后判定与选路都恢复正常。
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/injection.h"
#include "core/registry.h"
#include "firefly/firefly.h"
#include "test_messages.pb.h"

using firefly::detail::EndpointRecord;
using firefly::detail::RegistryKind;
using firefly::test::CalcRequest;
using firefly::test::CalcResponse;

namespace {

int g_failures = 0;

void Expect(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

EndpointRecord MakeRecord(RegistryKind kind, const std::string& name,
                          const std::string& backend,
                          const std::string& address) {
  EndpointRecord rec;
  rec.kind = kind;
  rec.name = name;
  rec.backend = backend;
  rec.address = address;
  return rec;
}

// ---------------- A. 注册中心语义 ----------------
void TestRegistryFiltering() {
  auto reg = firefly::detail::DefaultRegistry();
  const std::string kName = "g2/svc";
  const auto native = reg->Register(
      MakeRecord(RegistryKind::kService, kName, "native", "tcp://127.0.0.1:1"));
  const auto foreign = reg->Register(
      MakeRecord(RegistryKind::kService, kName, "foreign", "tcp://127.0.0.1:2"));
  Expect(native != 0 && foreign != 0, "register both backends");
  Expect(native != foreign, "records keep distinct ids");

  const auto only_native =
      reg->Query(RegistryKind::kService, kName, "native").records;
  Expect(only_native.size() == 1 && only_native[0].backend == "native",
         "query keeps only matching backend");
  const auto only_foreign =
      reg->Query(RegistryKind::kService, kName, "foreign").records;
  Expect(only_foreign.size() == 1 &&
             only_foreign[0].address == "tcp://127.0.0.1:2",
         "query selects the foreign record by backend");
  const auto all = reg->Query(RegistryKind::kService, kName).records;
  Expect(all.size() == 2, "empty backend means no filter");

  Expect(reg->Has(RegistryKind::kService, kName, "native"), "has native");
  Expect(reg->Has(RegistryKind::kService, kName, "foreign"), "has foreign");
  Expect(!reg->Has(RegistryKind::kService, kName, "absent"),
         "has unknown backend is false");
  Expect(reg->Has(RegistryKind::kService, kName),
         "has without backend still true");

  // Watch 的初始快照按订阅者视角过滤，且后续派发保持各自的视角。
  std::vector<EndpointRecord> native_view;
  std::vector<EndpointRecord> full_view;
  const int w_native = reg->Watch(
      RegistryKind::kService, kName, "native",
      [&native_view](const std::vector<EndpointRecord>& snapshot) {
        native_view = snapshot;
      });
  const int w_full = reg->Watch(
      RegistryKind::kService, kName, std::string(),
      [&full_view](const std::vector<EndpointRecord>& snapshot) {
        full_view = snapshot;
      });
  Expect(w_native != 0 && w_full != 0, "watch both views");
  Expect(native_view.size() == 1 && native_view[0].backend == "native",
         "watch snapshot filters by backend");
  Expect(full_view.size() == 2, "watch without backend sees all records");

  // 新增一条同键、其它后端的记录：过滤视图内容不变，未过滤视图扩容。
  const auto foreign2 = reg->Register(
      MakeRecord(RegistryKind::kService, kName, "foreign", "tcp://127.0.0.1:3"));
  Expect(native_view.size() == 1, "filtered view ignores foreign add");
  Expect(full_view.size() == 3, "unfiltered view sees the new record");

  reg->Unwatch(w_native);
  reg->Unwatch(w_full);
  // 只注销自己登记的记录：Clear 会停掉进程级注册中心，后面的用例还要用。
  reg->Unregister(foreign2);
  reg->Unregister(foreign);
  reg->Unregister(native);
  Expect(reg->Query(RegistryKind::kService, kName).records.empty(),
         "records removed after unregister");
}

// ---------------- B. Core 端到端 ----------------
int TestCoreSelection() {
  auto node_result = firefly::CreateNode("backend_filter_node");
  if (!node_result) {
    std::fprintf(stderr, "FAIL: CreateNode: %s\n",
                 node_result.message.c_str());
    return 10;
  }
  std::unique_ptr<firefly::Node> node = std::move(node_result.value);

  auto registry = firefly::detail::DefaultRegistry();
  const std::string kName = "g2/calc";
  // 先登记一条不兼容后端的同名服务，地址故意不可拨号：一旦过滤失效，
  // Query 的首条会是它，RPC 必然打空。
  const auto foreign = registry->Register(
      MakeRecord(RegistryKind::kService, kName, "foreign", "tcp://127.0.0.1:1"));
  if (foreign == 0) {
    std::fprintf(stderr, "FAIL: seed foreign record\n");
    return 11;
  }

  auto client = node->CreateClient<CalcRequest, CalcResponse>(kName).value;
  if (!client) return 20;
  Expect(!client->ServiceIsReady(),
         "client ignores same-name service of another backend");
  Expect(!client->WaitForService(std::chrono::milliseconds(200)),
         "wait for service ignores another backend");

  auto service = node->CreateService<CalcRequest, CalcResponse>(
                       kName,
                       [](const std::shared_ptr<const CalcRequest>& req)
                           -> firefly::ServiceResult<CalcResponse> {
                         auto resp = std::make_shared<CalcResponse>();
                         resp->set_sum(req->a() + req->b());
                         return {firefly::ErrorCode::kOk, resp};
                       })
                     .value;
  if (!service) return 30;

  Expect(client->ServiceIsReady(), "native backend makes the client ready");
  auto req = std::make_shared<CalcRequest>();
  req->set_a(20);
  req->set_b(22);
  auto resp = client->SendRequest(req, std::chrono::seconds(2));
  Expect(resp && resp->sum() == 42,
         "rpc reaches the native backend, not the foreign record");

  registry->Unregister(foreign);  // 清掉伪造记录，避免污染后续用例
  return 0;
}

}  // namespace

int main() {
  // 发现过滤用例要用进程级注册中心，先 Init 让默认注入就位。
  firefly::Init("backend_filter_test");
  TestRegistryFiltering();
  const int rc = TestCoreSelection();
  if (rc != 0) return rc;
  if (g_failures != 0) {
    std::fprintf(stderr, "backend_filter_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("backend_filter_test OK\n");
  return 0;
}
