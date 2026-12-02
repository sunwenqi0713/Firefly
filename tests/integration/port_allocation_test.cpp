// port_allocation_test.cpp：数据端点由操作系统分配端口（第一批 1.2）。
//
// 覆盖：
//   1) 并行创建多个 Writer / Service，登记到发现中心的地址都是可拨号的
//      tcp://127.0.0.1:PORT，端口非 0 且互不重复；
//   2) 真实拨号验证：Reader 能收到各 Writer 的消息，Client 能调用各 Service；
//   3) 释放后端端点后端口回到内核，可用同一地址重新监听（资源清理）；
//   4) 绑定助手在监听失败时返回非 kOk 并给出后端错误细节；
//      回读串解析拒绝 0 端口与不可解析 URL。
//
// 仅 NNG 后端：内存后端地址是 mem:// 标识，没有端口概念。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>

#include "backends/nng/net.h"
#include "core/backend_access.h"
#include "firefly/firefly.h"
#include "test_messages.pb.h"

namespace {

using firefly::test::CalcRequest;
using firefly::test::CalcResponse;
using firefly::test::Chatter;

int g_failures = 0;

void Expect(bool cond, const char* what) {
  if (!cond) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

// 只接受规范的 tcp://127.0.0.1:PORT；返回端口，无法解析返回 0。
int LoopbackPort(const std::string& address) {
  static const std::string kPrefix = "tcp://127.0.0.1:";
  if (address.compare(0, kPrefix.size(), kPrefix) != 0) return 0;
  const std::string tail = address.substr(kPrefix.size());
  if (tail.empty() || tail.size() > 5) return 0;
  int port = 0;
  for (char c : tail) {
    if (c < '0' || c > '9') return 0;
    port = port * 10 + (c - '0');
  }
  return port;
}

}  // namespace

int main() {
  if (!firefly::Init("port_allocation_test")) {
    std::fprintf(stderr, "FAIL: Init\n");
    return 1;
  }
  auto node_result = firefly::CreateNode("port_allocation_node");
  if (!node_result) {
    std::fprintf(stderr, "FAIL: CreateNode\n");
    return 2;
  }
  std::unique_ptr<firefly::Node> node = std::move(node_result.value);

  constexpr int kChannels = 4;
  constexpr int kServices = 3;

  // ---------- 1) 并行创建 Writer 与 Service ----------
  std::vector<std::shared_ptr<firefly::Writer<Chatter>>> writers(kChannels);
  std::vector<std::shared_ptr<firefly::Service<CalcRequest, CalcResponse>>>
      services(kServices);
  std::mutex result_mutex;
  std::vector<std::thread> creators;
  for (int i = 0; i < kChannels; ++i) {
    creators.emplace_back([&, i] {
      auto w = node->CreateWriter<Chatter>("port/ch_" + std::to_string(i));
      std::lock_guard<std::mutex> lock(result_mutex);
      writers[static_cast<std::size_t>(i)] = w.value;
      Expect(static_cast<bool>(w), "parallel CreateWriter failed");
    });
  }
  for (int i = 0; i < kServices; ++i) {
    creators.emplace_back([&, i] {
      auto s = node->CreateService<CalcRequest, CalcResponse>(
          "port/svc_" + std::to_string(i),
          [](const std::shared_ptr<const CalcRequest>& req)
              -> firefly::ServiceResult<CalcResponse> {
            auto resp = std::make_shared<CalcResponse>();
            resp->set_sum(req->a() + req->b());
            return {firefly::ErrorCode::kOk, resp};
          });
      std::lock_guard<std::mutex> lock(result_mutex);
      services[static_cast<std::size_t>(i)] = s.value;
      Expect(static_cast<bool>(s), "parallel CreateService failed");
    });
  }
  for (auto& t : creators) t.join();

  // ---------- 2) 发布地址必须可拨号 ----------
  std::vector<std::unique_ptr<std::atomic<int>>> received;
  std::vector<std::shared_ptr<firefly::Reader<Chatter>>> readers;
  for (int i = 0; i < kChannels; ++i) {
    received.emplace_back(std::make_unique<std::atomic<int>>(0));
    auto reader = node->CreateReader<Chatter>(
        "port/ch_" + std::to_string(i),
        [&, i](const firefly::MessageContext&,
               const std::shared_ptr<const Chatter>& msg) {
          if (msg && msg->seq() == 100 + i) {
            received[static_cast<std::size_t>(i)]->fetch_add(1);
          }
          return firefly::CallbackResult::kOk;
        });
    Expect(static_cast<bool>(reader), "CreateReader for published address");
    readers.push_back(reader.value);
  }

  // 等订阅连接建立，再发消息。
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  for (int i = 0; i < kChannels; ++i) {
    if (!writers[static_cast<std::size_t>(i)]) continue;
    Chatter msg;
    msg.set_seq(100 + i);
    Expect(writers[static_cast<std::size_t>(i)]->Write(msg) ==
               firefly::WriteStatus::kAccepted,
           "Write to OS-assigned address");
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  for (int i = 0; i < kChannels; ++i) {
    while (std::chrono::steady_clock::now() < deadline &&
           received[static_cast<std::size_t>(i)]->load() == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    Expect(received[static_cast<std::size_t>(i)]->load() == 1,
           "Reader received message sent to OS-assigned port");
  }

  for (int i = 0; i < kServices; ++i) {
    auto client = node->CreateClient<CalcRequest, CalcResponse>(
        "port/svc_" + std::to_string(i));
    Expect(static_cast<bool>(client), "CreateClient for published service");
    if (!client) continue;
    Expect(client.value->WaitForService(std::chrono::seconds(3)),
           "WaitForService on OS-assigned address");
    auto req = std::make_shared<CalcRequest>();
    req->set_a(i);
    req->set_b(10);
    auto resp = client.value->SendRequest(req, std::chrono::milliseconds(3000));
    Expect(static_cast<bool>(resp) && resp->sum() == i + 10,
           "RPC round-trip on OS-assigned address");
  }

  // ---------- 3) 端口唯一 + 释放后回到内核 ----------
  {
    auto factory = firefly::detail::MakeNngEndpointFactory();
    std::vector<std::unique_ptr<firefly::detail::Publisher>> publishers;
    std::vector<std::string> addresses;
    std::set<int> ports;
    for (int i = 0; i < 8; ++i) {
      auto pub = factory->CreatePublisher();
      Expect(pub != nullptr, "CreatePublisher");
      if (!pub) continue;
      std::string address;
      std::string error;
      auto status = pub->Bind(&address, &error);
      Expect(status == firefly::detail::TransferStatus::kOk,
             "Publisher::Bind on tcp://127.0.0.1:0");
      const int port = LoopbackPort(address);
      Expect(port != 0, "published address is tcp://127.0.0.1:PORT");
      Expect(error.empty(), "successful Bind leaves error empty");
      ports.insert(port);
      addresses.push_back(address);
      publishers.push_back(std::move(pub));
    }
    Expect(ports.size() == addresses.size(),
           "OS-assigned ports are not reused while listeners are alive");

    for (std::size_t i = 0; i < publishers.size(); ++i) {
      publishers[i]->Close();
      nng_socket sock;
      if (nng_pub0_open(&sock) != 0) {
        Expect(false, "raw nng_pub0_open");
        continue;
      }
      nng_listener listener = NNG_LISTENER_INITIALIZER;
      const int r = nng_listen(sock, addresses[i].c_str(), &listener, 0);
      Expect(r == 0, "released port can be bound again");
      if (r == 0) nng_listener_close(listener);
      nng_close(sock);
    }
  }

  // ---------- 4) 失败路径与回读校验 ----------
  {
    // 监听失败：已关闭的 socket 绑定必然失败，错误细节必须非空。
    nng_socket dead;
    if (nng_pub0_open(&dead) == 0) {
      nng_close(dead);
      nng_listener listener = NNG_LISTENER_INITIALIZER;
      std::string url;
      std::string error;
      Expect(!firefly::detail::BindTcpLoopbackPort(dead, &listener, &url, &error),
             "Bind on closed socket fails");
      Expect(!error.empty(), "listen failure reports backend error detail");
      Expect(url.empty(), "failed bind leaves address untouched");
    }

    int port = 0;
    Expect(!firefly::detail::net_detail::ParseListenerPort(
               "tcp://127.0.0.1:0", &port),
           "port 0 readback is rejected");
    Expect(!firefly::detail::net_detail::ParseListenerPort("inproc://abc", &port),
           "non-tcp readback is rejected");
    Expect(!firefly::detail::net_detail::ParseListenerPort("", &port),
           "empty readback is rejected");
    port = 0;
    Expect(firefly::detail::net_detail::ParseListenerPort(
               "tcp://127.0.0.1:34567/", &port) &&
               port == 34567,
           "trailing slash tolerated, port parsed");
    port = 0;
    Expect(firefly::detail::net_detail::ParseListenerPort(
               "tcp://[::1]:4567", &port) &&
               port == 4567,
           "IPv6 literal port parsed");
  }

  for (auto& reader : readers) reader->Shutdown();
  for (auto& w : writers) {
    if (w) w->Shutdown();
  }
  for (auto& s : services) {
    if (s) s->Shutdown();
  }
  node.reset();
  firefly::Clear();

  if (g_failures != 0) {
    std::fprintf(stderr, "port_allocation_test: %d failure(s)\n", g_failures);
    return 3;
  }
  std::printf("port_allocation_test OK\n");
  return 0;
}
