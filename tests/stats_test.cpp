// stats_test.cpp：EndpointStats 实时积压、dropped 统计与假 getter 消除。
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>

#include "firefly/firefly.h"
#include "test_messages.pb.h"

using firefly::CallbackResult;
using firefly::EndpointStats;
using firefly::test::Chatter;

// 编译期确认假 getter 已删除（原实现返回配置值而非实时深度）。
template <typename T, typename = void>
struct HasPendingQueueSize : std::false_type {};
template <typename T>
struct HasPendingQueueSize<
    T, std::void_t<decltype(&T::PendingQueueSize)>> : std::true_type {};
static_assert(!HasPendingQueueSize<firefly::Reader<Chatter>>::value,
              "PendingQueueSize fake getter must be removed");

static std::shared_ptr<Chatter> Msg(long long seq) {
  auto msg = std::make_shared<Chatter>();
  msg->set_seq(seq);
  return msg;
}

int main() {
  firefly::Init("stats_test");
  auto node = firefly::CreateNode("stats_node").value;
  if (!node) return 1;

  // depth=1，灌 2 条：保留最新 1 条，queue_depth 实时反映 1。
  firefly::ReaderConfig cfg;
  cfg.channel_name = "stats_ch";
  cfg.qos_profile.depth = 1;
  auto reader = node->CreateReader<Chatter>(cfg, nullptr).value;
  if (!reader) return 2;
  auto writer = node->CreateWriter<Chatter>("stats_ch").value;
  if (!writer) return 3;
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  if (writer->Write(Msg(1)) != firefly::WriteStatus::kAccepted) return 4;
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  if (writer->Write(Msg(2)) != firefly::WriteStatus::kAccepted) return 5;
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  EndpointStats rs = reader->Stats();
  if (rs.recv != 2) return 6;
  if (rs.queue_depth != 1) return 7;
  if (reader->GetAllObserved().size() != 1) return 8;
  if (reader->GetAllObserved().front()->seq() != 2) return 9;
  // 历史缓存覆盖：depth=1 时第二条把第一条挤出，精确计 1 次淘汰。
  if (rs.evicted != 1) return 15;
  if (rs.history_capacity != 1) return 16;
  if (rs.oversize != 0) return 17;

  EndpointStats ws = writer->Stats();
  if (ws.sent != 2) return 10;
  // Writer 的 queue_depth 恒为 0（无 Observe 队列）
  if (ws.queue_depth != 0) return 11;
  if (ws.evicted != 0) return 18;
  if (ws.history_capacity != 0) return 19;
  if (ws.oversize != 0) return 22;

  // kDropped 与队列满合并计数：用回调模式验证 kDropped 分支
  std::atomic<int> seen{0};
  auto drop_reader = node->CreateReader<Chatter>(
      "stats_drop_ch",
      [&](const firefly::MessageContext&,
          const std::shared_ptr<const Chatter>&) {
        ++seen;
        return seen.load() == 1 ? CallbackResult::kDropped
                                : CallbackResult::kOk;
      }).value;
  auto drop_writer = node->CreateWriter<Chatter>("stats_drop_ch").value;
  if (!drop_reader || !drop_writer) return 20;
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  drop_writer->Write(Msg(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  drop_writer->Write(Msg(2));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  if (drop_reader->Stats().dropped != 1) return 21;

  // 历史缓存覆盖率：depth=3 收满 3 条后 queue_depth==capacity、未发生淘汰；
  // 主动收缩到 1 时挤出的条数精确计入 evicted。
  firefly::ReaderConfig hcfg;
  hcfg.channel_name = "stats_hist_ch";
  hcfg.qos_profile.depth = 3;
  auto hist_reader = node->CreateReader<Chatter>(hcfg, nullptr).value;
  auto hist_writer = node->CreateWriter<Chatter>("stats_hist_ch").value;
  if (!hist_reader || !hist_writer) return 23;
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  for (int seq = 1; seq <= 3; ++seq) {
    if (hist_writer->Write(Msg(seq)) != firefly::WriteStatus::kAccepted) return 24;
  }
  const auto full = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (hist_reader->Stats().queue_depth != 3) {
    if (std::chrono::steady_clock::now() >= full) return 25;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EndpointStats full_stats = hist_reader->Stats();
  if (full_stats.history_capacity != 3) return 26;
  if (full_stats.evicted != 0) return 27;
  hist_reader->SetHistoryDepth(1);
  EndpointStats trimmed = hist_reader->Stats();
  if (trimmed.queue_depth != 1) return 28;
  if (trimmed.history_capacity != 1) return 29;
  if (trimmed.evicted != 2) return 30;

  firefly::Clear();
  return 0;
}
