// receive_limit_test.cpp：NNG 接收硬上限（仅 NNG 后端）。
//
// 要固定的是「上限在传输层生效」这件事，而不只是 Core 里那次检查：
//   1) 对端发来超限帧时，帧在传输层就被丢弃，本进程根本没机会分配它，
//      因此 Core 的接收守卫看不到它——reader->Stats().oversize 必须保持 0。
//      如果哪天 RECVMAXSZ 设置失效，这条断言会立刻变成 1，暴露回退。
//   2) 恰好等于上限的帧不受影响（NNG 的语义是「大于才丢」）。
//   3) 连续超限之后端点仍然健康：后续合法帧能重新收到（连接被重置时由
//      sub0 自动重连，用例用重试循环等它恢复）。
//   4) 判定按「进入回调的载荷尺寸」做，不只看计数：探路重试阶段迟到的合法帧
//      会改变计数，但不会改变尺寸，因此不会把断言打成偶发失败。
//
// 为了让"pub/sub 首帧在订阅端连上之前会丢"不干扰判定，先用便宜的小帧确认
// 链路通了，再做上限判定。
//
// 5) Service 与 Client 两条 RPC 接收路径也要验：对端绕过应用层检查、直接
//    推一个超限帧时，丢弃必须发生在传输层（本进程的 oversize 不涨），且端点
//    随后仍能正常收发。客户端那一侧用原始 REP 回一个超限响应模拟"旧端/外来
//    端"，此时调用方拿到的是传输失败（帧根本没到 Core），不是
//    kMessageTooLarge——后者只由 Firefly 服务端自己做尺寸检查后产生。
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>
#include <nng/protocol/reqrep0/rep.h>
#include <nng/protocol/reqrep0/req.h>

#include "backends/nng/net.h"
#include "core/backend_access.h"
#include "core/injection.h"
#include "core/registry.h"
#include "core/rpc_frame.h"
#include "firefly/firefly.h"
#include "test_messages.pb.h"

using namespace std::chrono_literals;
using firefly::CallbackResult;
using firefly::detail::EndpointRecord;
using firefly::detail::RegistryKind;
using firefly::test::BlobRequest;
using firefly::test::BlobResponse;
using firefly::test::Chatter;

namespace {

std::size_t PayloadSize(const google::protobuf::Message& msg) {
  return static_cast<std::size_t>(msg.ByteSizeLong());
}

// 序列化后恰好 payload_bytes 字节的 Chatter（只设 content 字段）。
Chatter SizedChatter(std::size_t payload_bytes) {
  Chatter msg;
  msg.set_content(std::string(payload_bytes > 16 ? payload_bytes - 16 : 0, 'x'));
  const std::size_t actual = PayloadSize(msg);
  if (actual < payload_bytes) {
    msg.mutable_content()->append(payload_bytes - actual, 'x');
  } else if (actual > payload_bytes) {
    msg.mutable_content()->resize(msg.content().size() - (actual - payload_bytes));
  }
  return msg;
}

bool SendFrame(nng_socket sock, const std::string& bytes) {
  return nng_send(sock, const_cast<char*>(bytes.data()), bytes.size(),
                  NNG_FLAG_NONBLOCK) == 0;
}

}  // namespace

int main() {
  if (!firefly::Init("receive_limit_test")) return 1;

  const std::string channel = "rt/limit/pubsub";

  // 原始 PUB：不走 Firefly 的发送侧检查，专门用来把超额帧推到对端。
  nng_socket pub_sock;
  if (nng_pub0_open(&pub_sock) != 0) return 2;
  nng_listener listener = NNG_LISTENER_INITIALIZER;
  std::string url;
  std::string error;
  if (!firefly::detail::BindTcpLoopbackPort(pub_sock, &listener, &url, &error)) {
    std::printf("receive_limit: bind failed: %s\n", error.c_str());
    nng_close(pub_sock);
    return 3;
  }

  auto registry = firefly::detail::DefaultRegistry();
  EndpointRecord record;
  record.kind = RegistryKind::kWriter;
  record.name = channel;
  record.backend = "nng";
  record.address = url;
  const auto record_id = registry->Register(record);
  if (record_id == 0) {
    nng_listener_close(listener);
    nng_close(pub_sock);
    return 4;
  }

  auto node = firefly::CreateNode("receive_limit_node").value;
  if (!node) return 5;
  std::atomic<int> received{0};
  std::atomic<int> over_limit{0};
  std::atomic<long long> last_seq{0};
  auto reader = node->CreateReader<Chatter>(
      channel,
      [&](const firefly::MessageContext&,
          const std::shared_ptr<const Chatter>& msg) {
        if (PayloadSize(*msg) > firefly::kMaxPayloadBytes) {
          over_limit.fetch_add(1);
        }
        last_seq.store(msg->seq());
        received.fetch_add(1);
        return CallbackResult::kOk;
      }).value;
  if (!reader) return 6;

  // 小帧探路：连上之前 PUB 的发包直接丢弃，因此要重试到回调真的触发。
  const std::string small = [] {
    Chatter msg;
    msg.set_seq(1);
    return msg.SerializeAsString();
  }();
  bool ready = false;
  for (int attempt = 0; attempt < 200 && !ready; ++attempt) {
    SendFrame(pub_sock, small);
    std::this_thread::sleep_for(20ms);
    ready = received.load() > 0;
  }
  if (!ready) return 7;

  // 恰好等于上限：必须照常收到。
  const Chatter at_limit = SizedChatter(firefly::kMaxPayloadBytes);
  if (PayloadSize(at_limit) != firefly::kMaxPayloadBytes) return 8;
  const int before_at_limit = received.load();
  for (int attempt = 0; attempt < 200 && received.load() == before_at_limit;
       ++attempt) {
    SendFrame(pub_sock, at_limit.SerializeAsString());
    std::this_thread::sleep_for(20ms);
  }
  if (received.load() == before_at_limit) return 9;

  // 上面是「先发后查」的重试循环：首帧稍慢就会多发几帧 at_limit，它们还在管道里。
  // 等在途帧落定（连续 500ms 没有新增）再取基线，否则它们的迟到会让后面
  // 「超限帧没有到达回调」的计数断言偶发失败。
  int stable = received.load();
  int quiet_rounds = 0;
  for (int attempt = 0; attempt < 100 && quiet_rounds < 25; ++attempt) {
    std::this_thread::sleep_for(20ms);
    const int now = received.load();
    if (now == stable) {
      ++quiet_rounds;
    } else {
      stable = now;
      quiet_rounds = 0;
    }
  }

  // 超出一个字节：连续 5 帧都应在传输层被丢弃。
  const Chatter over = SizedChatter(firefly::kMaxPayloadBytes + 1);
  if (PayloadSize(over) != firefly::kMaxPayloadBytes + 1) return 10;
  const std::string over_bytes = over.SerializeAsString();
  const int before_over = stable;
  const std::uint64_t recv_before = reader->Stats().recv;
  for (int i = 0; i < 5; ++i) SendFrame(pub_sock, over_bytes);
  std::this_thread::sleep_for(500ms);
  // 直接断言不变式：超过上限的载荷一帧都不该进入回调。这比「计数没增加」更准，
  // 计数还会被合法帧的迟到干扰，而载荷尺寸不会。
  if (over_limit.load() != 0) return 11;
  if (received.load() != before_over) return 12;
  // 关键：Core 的接收守卫没看到它们 —— 丢弃发生在传输层、在分配之前。
  if (reader->Stats().oversize != 0) return 13;
  if (reader->Stats().recv != recv_before) return 14;

  // 连续超限之后仍能恢复：合法帧重新可达（必要时等 sub0 重连）。
  const Chatter after = [] {
    Chatter msg;
    msg.set_seq(42);
    return msg;
  }();
  const std::string after_bytes = after.SerializeAsString();
  bool recovered = false;
  for (int attempt = 0; attempt < 300 && !recovered; ++attempt) {
    SendFrame(pub_sock, after_bytes);
    std::this_thread::sleep_for(20ms);
    recovered = last_seq.load() == 42;
  }
  if (!recovered) return 15;
  if (reader->Stats().oversize != 0) return 16;

  reader->Shutdown();
  registry->Unregister(record_id);

  // ---------------- 4) Service 接收路径：原始 REQ 推超限请求 ----------------
  // 请求帧是请求消息本身的序列化字节（RPC 请求不带 FFRP 头），因此把它造到
  // kMaxRpcFrameBytes 以上，才能在传输层被拦下；只超过 kMaxPayloadBytes 的帧
  // 会先进 Core、由应用层检查计数，那验的不是同一条路径。
  const std::string svc_ch = "rt/limit/svc";
  auto svc_node = firefly::CreateNode("receive_limit_svc_node").value;
  if (!svc_node) return 20;
  std::atomic<int> handled{0};
  auto service = svc_node->CreateService<BlobRequest, BlobResponse>(
      svc_ch, [&](const std::shared_ptr<const BlobRequest>&)
                   -> firefly::ServiceResult<BlobResponse> {
        handled.fetch_add(1);
        auto response = std::make_shared<BlobResponse>();
        response->set_content("ok");
        return {firefly::ErrorCode::kOk, response};
      });
  if (!service) return 21;

  auto found = registry->Query(RegistryKind::kService, svc_ch, "nng");
  if (found.status != firefly::detail::QueryStatus::kOk ||
      found.records.empty()) {
    return 22;
  }
  const std::string svc_address = found.records.front().address;

  nng_socket req_sock;
  if (nng_req0_open(&req_sock) != 0) return 23;
  if (nng_dial(req_sock, svc_address.c_str(), nullptr, 0) != 0) {
    nng_close(req_sock);
    return 24;
  }
  BlobRequest big_request;
  big_request.set_content(std::string(firefly::kMaxRpcFrameBytes + 64, 'x'));
  const std::string big_request_bytes = big_request.SerializeAsString();
  if (big_request_bytes.size() <= firefly::kMaxRpcFrameBytes) {
    nng_close(req_sock);
    return 25;
  }
  // 发送本身可能成功也可能因连接被重置而失败，两种都算「没进 handler」；
  // 但一帧都没能交给传输层时用例应当报错，而不是靠"没送到"蒙混过关。
  bool queued = false;
  for (int attempt = 0; attempt < 50 && !queued; ++attempt) {
    queued = SendFrame(req_sock, big_request_bytes);
    if (!queued) std::this_thread::sleep_for(20ms);
  }
  if (!queued) {
    nng_close(req_sock);
    return 45;
  }
  std::this_thread::sleep_for(500ms);
  if (handled.load() != 0) {
    nng_close(req_sock);
    return 26;
  }
  // 关键：帧在传输层就被丢弃，Core 的接收守卫根本没看到它。
  if (service.value->Stats().oversize != 0) {
    nng_close(req_sock);
    return 27;
  }
  // 端点仍然健康：正常客户端能完成一次调用（超限请求不改变服务端状态）。
  auto svc_client =
      svc_node->CreateClient<BlobRequest, BlobResponse>(svc_ch);
  if (!svc_client) {
    nng_close(req_sock);
    return 28;
  }
  if (!svc_client.value->WaitForService(3s)) {
    nng_close(req_sock);
    return 29;
  }
  BlobRequest small_request;
  small_request.set_content("ping");
  auto response = svc_client.value->SendRequest(small_request, 3s);
  if (!response || response.code != firefly::ErrorCode::kOk) {
    nng_close(req_sock);
    return 30;
  }
  if (response.response->content() != "ok") {
    nng_close(req_sock);
    return 31;
  }
  if (handled.load() != 1) {
    nng_close(req_sock);
    return 32;
  }
  nng_close(req_sock);
  svc_client.value->Shutdown();
  svc_node->DeleteClient(svc_ch);
  svc_node->DeleteService(svc_ch);

  // ---------------- 5) Client 接收路径：原始 REP 回超限响应 ----------------
  // 客户端自己设置的接收上限是 kMaxRpcFrameBytes（负载 + 8 字节帧头）。这里
  // 让一个原始 REP 在收到请求后回一个更长的 FFRP 帧，验证它同样在传输层被
  // 丢弃：Core 不计数、不反序列化，调用方拿到确定的传输失败。
  const std::string cli_ch = "rt/limit/client";
  nng_socket rep_sock;
  if (nng_rep0_open(&rep_sock) != 0) return 33;
  // 原始 REP 的收/发都要有上限：客户端没连上或者对端不再读，线程不能挂死。
  nng_socket_set_ms(rep_sock, NNG_OPT_RECVTIMEO, 10000);
  nng_socket_set_ms(rep_sock, NNG_OPT_SENDTIMEO, 5000);
  nng_listener rep_listener = NNG_LISTENER_INITIALIZER;
  std::string rep_url;
  std::string rep_error;
  if (!firefly::detail::BindTcpLoopbackPort(rep_sock, &rep_listener, &rep_url,
                                             &rep_error)) {
    nng_close(rep_sock);
    return 34;
  }
  EndpointRecord client_record;
  client_record.kind = RegistryKind::kService;
  client_record.name = cli_ch;
  client_record.backend = "nng";
  client_record.address = rep_url;
  const auto client_record_id = registry->Register(client_record);
  if (client_record_id == 0) {
    nng_listener_close(rep_listener);
    nng_close(rep_sock);
    return 35;
  }

  auto cli_node = firefly::CreateNode("receive_limit_cli_node").value;
  if (!cli_node) return 36;
  auto limit_client = cli_node->CreateClient<BlobRequest, BlobResponse>(cli_ch);
  if (!limit_client) return 37;
  if (!limit_client.value->WaitForService(3s)) return 38;

  std::atomic<int> served_requests{0};
  std::thread responder([&] {
    void* data = nullptr;
    size_t size = 0;
    // 第一次请求：回一个超限帧（负载本身就超过 kMaxPayloadBytes）。
    if (nng_recv(rep_sock, &data, &size, NNG_FLAG_ALLOC) == 0) {
      nng_free(data, size);
      served_requests.fetch_add(1);
      const std::string oversize_frame = firefly::detail::EncodeResponse(
          firefly::ErrorCode::kOk,
          std::string(firefly::kMaxRpcFrameBytes, 'x'));
      nng_send(rep_sock, const_cast<char*>(oversize_frame.data()),
               oversize_frame.size(), 0);
    }
    // 第二次请求：回一个合法帧，验证客户端在失败之后仍能恢复。
    if (nng_recv(rep_sock, &data, &size, NNG_FLAG_ALLOC) == 0) {
      nng_free(data, size);
      served_requests.fetch_add(1);
      const std::string ok_frame = firefly::detail::EncodeResponse(
          firefly::ErrorCode::kOk,
          [] {
            BlobResponse response;
            response.set_content("ok");
            return response.SerializeAsString();
          }());
      nng_send(rep_sock, const_cast<char*>(ok_frame.data()), ok_frame.size(), 0);
    }
  });

  BlobRequest probe_request;
  probe_request.set_content("ping");
  auto first = limit_client.value->SendRequest(probe_request, 1500ms);
  if (first) return 39;  // 超限响应绝不能被当成成功
  // 帧在传输层被丢弃，Core 的接收守卫看不到它，因此不是 kMessageTooLarge。
  if (first.code != firefly::ErrorCode::kTransport) return 40;
  if (limit_client.value->Stats().oversize != 0) return 41;

  auto second = limit_client.value->SendRequest(probe_request, 3s);
  if (!second || second.code != firefly::ErrorCode::kOk) return 42;
  if (second.response->content() != "ok") return 43;

  responder.join();  // 两次应答都由这里完成，不会挂住
  if (served_requests.load() != 2) return 44;

  limit_client.value->Shutdown();
  cli_node->DeleteClient(cli_ch);
  registry->Unregister(client_record_id);
  nng_listener_close(rep_listener);
  nng_close(rep_sock);
  nng_listener_close(listener);
  nng_close(pub_sock);
  firefly::Clear();
  std::printf("receive_limit: pub/sub, service and client limits hold, "
              "recovery ok\n");
  return 0;
}
