// receive_limit_test.cpp：NNG 接收硬上限（2.3，仅 NNG 后端）。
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

#include "backends/nng/net.h"
#include "core/backend_access.h"
#include "core/interfaces.h"
#include "firefly/firefly.h"
#include "test_messages.pb.h"

using namespace std::chrono_literals;
using firefly::CallbackResult;
using firefly::detail::EndpointRecord;
using firefly::detail::RegistryKind;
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
  nng_listener_close(listener);
  nng_close(pub_sock);
  firefly::Clear();
  std::printf("receive_limit: transport hard limit holds, recovery ok\n");
  return 0;
}
