// message_size_test.cpp：应用层尺寸上限。
// 同一个源用 argv[1]=memory|nng 各跑一遍，固定的是后端无关的同一组结论：
//   1) 负载恰好等于 kMaxPayloadBytes 可以投递；空消息（0 字节）合法；
//   2) 超出一个字节就被拒，返回可识别的 kMessageTooLarge，且不计入 sent；
//   3) RPC 请求超限：本地拒绝、服务端 0 次执行；
//   4) RPC 响应超限：服务端改回一个不带负载的错误帧，调用方拿到明确原因，
//      而不是等到自己超时。
// 「恰好/超出 1 字节」都按序列化后的字节数判定，构造负载时先算出字段编码开销，
// 确保落在上限的精确两侧（而不是"差不多大"）。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/backend_access.h"
#include "core/injection.h"
#include "core/registry.h"
#include "core/transport.h"
#include "firefly/firefly.h"
#include "test_messages.pb.h"

using namespace std::chrono_literals;
using firefly::ErrorCode;
using firefly::detail::IEndpointFactory;
using firefly::detail::InjectionContext;
using firefly::detail::IRegistry;
using firefly::test::BlobRequest;
using firefly::test::BlobResponse;
using firefly::test::Chatter;

namespace {

int Check(bool cond, int line) { return cond ? 0 : line; }

template <class Predicate>
bool WaitUntil(Predicate pred, std::chrono::milliseconds limit) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!pred()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

std::size_t PayloadSize(const google::protobuf::Message& msg) {
  return static_cast<std::size_t>(msg.ByteSizeLong());
}

// 把 content 调到"序列化后恰好 payload_bytes 字节"。字段开销 = tag + varint
// 长度，varint 宽度随长度变化（跨 127/16383 边界），所以先估一次再按实测差值
// 修正；目标长度附近的宽度稳定，一次修正即可收敛，调用方还会断言最终大小。
template <class Msg>
void FitContent(Msg* msg, std::size_t payload_bytes) {
  msg->set_content(std::string(payload_bytes > 16 ? payload_bytes - 16 : 0, 'x'));
  const std::size_t actual = PayloadSize(*msg);
  if (actual < payload_bytes) {
    msg->mutable_content()->append(payload_bytes - actual, 'x');
  } else if (actual > payload_bytes) {
    const std::size_t shrink = actual - payload_bytes;
    msg->mutable_content()->resize(msg->content().size() - shrink);
  }
}

// 序列化后恰好 payload_bytes 字节的 Chatter（只设 content 字段）。
Chatter SizedChatter(std::size_t payload_bytes) {
  Chatter msg;
  FitContent(&msg, payload_bytes);
  return msg;
}

std::shared_ptr<BlobRequest> SizedBlob(std::size_t payload_bytes) {
  auto msg = std::make_shared<BlobRequest>();
  FitContent(msg.get(), payload_bytes);
  return msg;
}

std::shared_ptr<InjectionContext> MakeContext(const std::string& backend) {
  auto ctx = std::make_shared<InjectionContext>();
  if (backend == "memory") {
    ctx->endpoints = firefly::detail::MakeMemoryEndpointFactory();
    ctx->registry = firefly::detail::MakeMemoryRegistry();
    return ctx;
  }
#if FIREFLY_WITH_NNG
  if (backend == "nng") {
    ctx->endpoints = firefly::detail::MakeNngEndpointFactory();
    ctx->registry = firefly::detail::MakeNngRegistry();
    return ctx;
  }
#endif
  return nullptr;
}

// 连接就绪与尺寸无关，但 PUB/SUB 在订阅端连上之前会丢消息，而本文件的断言
// 依赖"收没收到"。先用便宜的小消息确认链路通了，再做尺寸判定，避免把
// "首帧丢失"误判成尺寸问题。返回前等到"连续一段时间没有新增"：重试期间发出
// 的小消息必须全部落定，否则后面用 recv 相等判定的用例会偶发失败。
bool WarmUp(firefly::Writer<Chatter>* writer, firefly::Reader<Chatter>* reader) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    Chatter warm;
    warm.set_seq(-1);
    writer->Write(warm);
    if (reader->Stats().recv >= 1) {
      std::uint64_t stable = reader->Stats().recv;
      int quiet_rounds = 0;
      for (int round = 0; round < 100 && quiet_rounds < 15; ++round) {
        std::this_thread::sleep_for(20ms);
        const std::uint64_t now = reader->Stats().recv;
        if (now == stable) {
          ++quiet_rounds;
        } else {
          stable = now;
          quiet_rounds = 0;
        }
      }
      return true;
    }
    std::this_thread::sleep_for(20ms);
  }
  return false;
}

// 观察队列里是否有序列化后恰好 payload_bytes 字节的消息。
bool HasPayloadOfSize(const std::vector<std::shared_ptr<Chatter>>& all,
                      std::size_t payload_bytes) {
  for (const auto& msg : all) {
    if (PayloadSize(*msg) == payload_bytes) return true;
  }
  return false;
}

// 等到观察队列里真的出现指定负载大小的帧。Stats().recv 在入队之前就已加一
// （见 reader_core 的接收循环），只看到 recv 增长就立刻 GetAllObserved() 会
// 在「计数已变、帧尚未入队」的窗口里清空队列而扑空；这里的每次拉取都会拿走
// 当前队列中的帧，因此按 1ms 节奏持续拉到目标出现或超时。
bool WaitObservedSize(firefly::Reader<Chatter>* reader,
                      std::size_t payload_bytes,
                      std::chrono::milliseconds limit) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  for (;;) {
    if (HasPayloadOfSize(reader->GetAllObserved(), payload_bytes)) return true;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(1ms);
  }
}

// 恰好达到上限：投递成功，不因边界值被拒。
int TestExactLimitDelivered(const std::string& backend,
                            const std::shared_ptr<InjectionContext>& ctx) {
  auto node = firefly::CreateNode("size_exact_" + backend, "", ctx).value;
  if (!node) return 100;
  const std::string channel = "size/" + backend + "/exact";
  auto writer = node->CreateWriter<Chatter>(channel).value;
  if (!writer) return 101;
  firefly::ReaderConfig cfg;
  cfg.channel_name = channel;
  cfg.qos_profile.depth = 4;
  auto reader = node->CreateReader<Chatter>(cfg, nullptr).value;
  if (!reader) return 102;
  if (!WaitUntil([&] { return writer->HasReader(); }, 3s)) return 103;
  if (!WarmUp(writer.get(), reader.get())) return 104;

  const Chatter big = SizedChatter(firefly::kMaxPayloadBytes);
  if (PayloadSize(big) != firefly::kMaxPayloadBytes) return 105;  // 构造精度
  const std::uint64_t before = reader->Stats().recv;
  if (writer->Write(big) != firefly::WriteStatus::kAccepted) return 106;
  if (!WaitUntil([&] { return reader->Stats().recv > before; }, 5s)) {
    return 107;
  }
  if (writer->Stats().oversize != 0) return 108;
  if (!WaitObservedSize(reader.get(), firefly::kMaxPayloadBytes, 5s)) {
    return 109;
  }
  return 0;
}

// 超出一个字节：可预判的拒绝，消息不进入传输层。
int TestOneByteOverRejected(const std::string& backend,
                            const std::shared_ptr<InjectionContext>& ctx) {
  auto node = firefly::CreateNode("size_over_" + backend, "", ctx).value;
  if (!node) return 120;
  const std::string channel = "size/" + backend + "/over";
  auto writer = node->CreateWriter<Chatter>(channel).value;
  if (!writer) return 121;
  firefly::ReaderConfig cfg;
  cfg.channel_name = channel;
  cfg.qos_profile.depth = 2;
  auto reader = node->CreateReader<Chatter>(cfg, nullptr).value;
  if (!reader) return 122;
  if (!WaitUntil([&] { return writer->HasReader(); }, 3s)) return 123;
  if (!WarmUp(writer.get(), reader.get())) return 124;

  const Chatter big = SizedChatter(firefly::kMaxPayloadBytes + 1);
  if (PayloadSize(big) != firefly::kMaxPayloadBytes + 1) return 125;
  const std::uint64_t sent_before = writer->Stats().sent;
  const std::uint64_t recv_before = reader->Stats().recv;
  if (writer->Write(big) != firefly::WriteStatus::kMessageTooLarge) return 126;
  if (writer->Stats().sent != sent_before) return 127;      // 未交给传输层
  if (writer->Stats().oversize != 1) return 128;
  std::this_thread::sleep_for(200ms);
  if (reader->Stats().recv != recv_before) return 129;      // 对端没收到
  if (reader->Stats().oversize != 0) return 130;            // 也没走到接收守卫
  // 失败不损坏端点：随后一条正常消息仍能发出。
  Chatter ok;
  ok.set_seq(7);
  if (writer->Write(ok) != firefly::WriteStatus::kAccepted) return 131;
  if (!WaitUntil([&] { return reader->Stats().recv > recv_before; }, 3s)) {
    return 132;
  }
  return 0;
}

// 合法空消息：0 字节负载必须能收发（全默认 protobuf 消息）。
int TestEmptyPayloadDelivered(const std::string& backend,
                              const std::shared_ptr<InjectionContext>& ctx) {
  auto node = firefly::CreateNode("size_empty_" + backend, "", ctx).value;
  if (!node) return 140;
  const std::string channel = "size/" + backend + "/empty";
  auto writer = node->CreateWriter<Chatter>(channel).value;
  if (!writer) return 141;
  firefly::ReaderConfig cfg;
  cfg.channel_name = channel;
  cfg.qos_profile.depth = 4;
  auto reader = node->CreateReader<Chatter>(cfg, nullptr).value;
  if (!reader) return 142;
  if (!WaitUntil([&] { return writer->HasReader(); }, 3s)) return 143;
  if (!WarmUp(writer.get(), reader.get())) return 144;

  const Chatter empty;  // 全默认：seq=0、content 为空
  if (PayloadSize(empty) != 0) return 145;
  const std::uint64_t before = reader->Stats().recv;
  if (writer->Write(empty) != firefly::WriteStatus::kAccepted) return 146;
  if (!WaitUntil([&] { return reader->Stats().recv > before; }, 3s)) {
    return 147;
  }
  if (!WaitObservedSize(reader.get(), 0, 3s)) return 148;
  if (writer->Stats().oversize != 0) return 149;
  return 0;
}

// RPC 请求超限：本地拒绝、服务端 0 次执行、客户端计入 oversize。
int TestRpcRequestOverLimit(const std::string& backend,
                            const std::shared_ptr<InjectionContext>& ctx) {
  auto node = firefly::CreateNode("size_rpc_req_" + backend, "", ctx).value;
  if (!node) return 160;
  const std::string service_name = "size_rpc/" + backend + "/req";
  std::atomic<int> handled{0};
  auto service =
      node->CreateService<BlobRequest, BlobResponse>(
              service_name,
              [&handled](const std::shared_ptr<const BlobRequest>&)
                  -> firefly::ServiceResult<BlobResponse> {
                handled.fetch_add(1);
                return {ErrorCode::kOk, std::make_shared<BlobResponse>()};
              })
          .value;
  if (!service) return 161;
  auto client = node->CreateClient<BlobRequest, BlobResponse>(service_name).value;
  if (!client) return 162;
  if (!client->WaitForService(3s)) return 163;

  auto request = SizedBlob(firefly::kMaxPayloadBytes + 1);
  if (PayloadSize(*request) != firefly::kMaxPayloadBytes + 1) return 164;
  const auto result = client->SendRequest(request, 500ms);
  if (result.code != ErrorCode::kMessageTooLarge) return 165;
  if (handled.load() != 0) return 166;
  if (service->Stats().recv != 0) return 167;
  if (client->Stats().oversize != 1) return 168;
  // 边界值仍可正常调用（说明拒绝只针对超限，不是把服务打坏了）。
  auto small = SizedBlob(firefly::kMaxPayloadBytes);
  if (PayloadSize(*small) != firefly::kMaxPayloadBytes) return 169;
  const auto ok = client->SendRequest(small, 5s);
  if (ok.code != ErrorCode::kOk) return 170;
  if (handled.load() != 1) return 171;
  return 0;
}

// RPC 响应超限：服务端换成不带负载的错误帧，调用方拿到 kMessageTooLarge。
int TestRpcResponseOverLimit(const std::string& backend,
                             const std::shared_ptr<InjectionContext>& ctx) {
  auto node = firefly::CreateNode("size_rpc_resp_" + backend, "", ctx).value;
  if (!node) return 180;
  const std::string service_name = "size_rpc/" + backend + "/resp";
  auto service =
      node->CreateService<BlobRequest, BlobResponse>(
              service_name,
              [](const std::shared_ptr<const BlobRequest>&)
                  -> firefly::ServiceResult<BlobResponse> {
                auto resp = std::make_shared<BlobResponse>();
                FitContent(resp.get(), firefly::kMaxPayloadBytes + 1);
                return {ErrorCode::kOk, resp};
              })
          .value;
  if (!service) return 181;
  auto client = node->CreateClient<BlobRequest, BlobResponse>(service_name).value;
  if (!client) return 182;
  if (!client->WaitForService(3s)) return 183;

  auto request = std::make_shared<BlobRequest>();  // 0 字节请求
  const auto result = client->SendRequest(request, 5s);
  if (result.code != ErrorCode::kMessageTooLarge) return 184;
  if (service->Stats().oversize != 1) return 185;
  if (client->Stats().oversize != 0) return 186;  // 请求侧没超限
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string backend = argc > 1 ? argv[1] : "memory";
  auto ctx = MakeContext(backend);
  if (!ctx) {
    std::printf("message_size: unknown backend '%s'\n", backend.c_str());
    return 1;
  }
  if (!firefly::Init(("message_size_" + backend).c_str())) return 2;

  struct Case {
    const char* name;
    int (*fn)(const std::string&, const std::shared_ptr<InjectionContext>&);
  };
  const Case cases[] = {
      {"exact_limit_delivered", TestExactLimitDelivered},
      {"one_byte_over_rejected", TestOneByteOverRejected},
      {"empty_payload_delivered", TestEmptyPayloadDelivered},
      {"rpc_request_over_limit", TestRpcRequestOverLimit},
      {"rpc_response_over_limit", TestRpcResponseOverLimit},
  };
  for (const auto& c : cases) {
    if (int e = c.fn(backend, ctx)) {
      std::printf("message_size[%s]: %s FAILED at line %d\n", backend.c_str(),
                  c.name, e);
      return e;
    }
  }
  firefly::Clear();
  std::printf("message_size[%s]: all %zu cases passed\n", backend.c_str(),
              sizeof(cases) / sizeof(cases[0]));
  return 0;
}
