// 扩展性基准：订阅者数量与慢订阅者比例对有效吞吐的影响。
//
// 与 bench_pubsub 的分工：那个工具一次只跑一个场景，扫描交给脚本；这里
// 一次跑完一条曲线（同一进程内依次建 N 个订阅者、各占一个窗口），因为
// "订阅者数量"这条曲线的价值在于同一台机器、同一时刻的相对关系——分批
// 调用会让每点的机器状态不同，曲线反而更不可比。
//
// 口径：
//   - 每个点独立建读者、发布者，测完就拆，避免上一个点的队列残留污染下一个；
//   - 有效吞吐 = 该点所有订阅者实际收到的条数 / 窗口秒数；
//   - 丢失 = (末序号 - 首序号 + 1) - 收到，含传输丢弃与接收侧队列丢弃；
//   - 每个点在窗口开始前确认所有订阅者都至少收到过一帧，否则该点没连上就开测。
//
// 输出是一份 JSON（points 数组），环境元数据与 bench_pubsub 同构。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "bench_messages.pb.h"
#include "bench_support.h"
#include "firefly/firefly.h"

namespace {

using namespace std::chrono_literals;
using firefly::bench::BenchMessage;
using firefly::bench::JsonNumber;
using firefly::bench::JsonString;
using firefly::bench::SteadyNowNs;

struct Options {
  std::vector<int> counts{1, 2, 4, 8};
  double slow_ratio = 0.0;   // 前 round(N * ratio) 个订阅者变慢
  int size = 1024;
  int rate = 0;              // 0 = 不限速
  double duration = 3.0;
  double warmup = 0.5;
  std::string channel = "bench/scaling";
  std::string json;
};

void PrintUsage() {
  std::fprintf(stderr,
               "usage: firefly_bench_scaling [options]\n"
               "  --counts LIST       subscriber counts, comma separated (default 1,2,4,8)\n"
               "  --slow-ratio R      fraction of subscribers that sleep in the callback\n"
               "  --size N            payload bytes (default 1024)\n"
               "  --rate N            messages per second, 0 = unthrottled\n"
               "  --duration SEC      sampling window per point (default 3)\n"
               "  --warmup SEC        warmup per point (default 0.5)\n"
               "  --channel NAME      channel name\n"
               "  --json PATH         write the result JSON to PATH\n");
}

std::vector<int> ParseCounts(const std::string& text) {
  std::vector<int> counts;
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t comma = text.find(',', begin);
    const std::string piece =
        text.substr(begin, comma == std::string::npos ? std::string::npos
                                                      : comma - begin);
    if (!piece.empty()) {
      const int value = std::atoi(piece.c_str());
      if (value >= 1) counts.push_back(value);
    }
    if (comma == std::string::npos) break;
    begin = comma + 1;
  }
  if (counts.empty()) counts.push_back(1);
  return counts;
}

bool ParseArgs(int argc, char** argv, Options* opt) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto next = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", name);
        return nullptr;
      }
      return argv[++i];
    };
    if (arg == "--help" || arg == "-h") {
      PrintUsage();
      return false;
    } else if (arg == "--counts") {
      const char* v = next("--counts");
      if (v == nullptr) return false;
      opt->counts = ParseCounts(v);
    } else if (arg == "--slow-ratio") {
      const char* v = next("--slow-ratio");
      if (v == nullptr) return false;
      opt->slow_ratio = std::atof(v);
    } else if (arg == "--size") {
      const char* v = next("--size");
      if (v == nullptr) return false;
      opt->size = std::atoi(v);
    } else if (arg == "--rate") {
      const char* v = next("--rate");
      if (v == nullptr) return false;
      opt->rate = std::atoi(v);
    } else if (arg == "--duration") {
      const char* v = next("--duration");
      if (v == nullptr) return false;
      opt->duration = std::atof(v);
    } else if (arg == "--warmup") {
      const char* v = next("--warmup");
      if (v == nullptr) return false;
      opt->warmup = std::atof(v);
    } else if (arg == "--channel") {
      const char* v = next("--channel");
      if (v == nullptr) return false;
      opt->channel = v;
    } else if (arg == "--json") {
      const char* v = next("--json");
      if (v == nullptr) return false;
      opt->json = v;
    } else {
      std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
      PrintUsage();
      return false;
    }
  }
  if (opt->size < 0 || opt->duration <= 0.0 || opt->slow_ratio < 0.0 ||
      opt->slow_ratio > 1.0) {
    std::fprintf(stderr, "invalid numeric option\n");
    return false;
  }
  return true;
}

struct SubStats {
  std::atomic<std::uint64_t> received{0};
  std::atomic<std::uint64_t> seen{0};  // 回调被调用次数，只用于就绪判定
  std::atomic<bool> slow{false};
  std::atomic<bool> recording{false};  // 主线程开关；回调只在窗口内计数
  std::uint64_t first_seq = 0;         // 仅回调线程写，窗口结束后主线程读
  std::uint64_t last_seq = 0;
};

struct PointResult {
  int subscribers = 0;
  int slow = 0;
  std::uint64_t sent = 0;
  std::uint64_t accepted = 0;
  std::uint64_t received_total = 0;
  std::uint64_t expected_total = 0;
  std::uint64_t lost_total = 0;
  double window_s = 0.0;
};

// 一个点：建 N 个订阅者 + 1 个发布者，预热、采样、收尾，然后全部拆掉。
bool RunPoint(const Options& opt, int subscribers, int slow_count,
              PointResult* out, std::string* error) {
  std::vector<std::shared_ptr<SubStats>> subs;
  std::vector<std::unique_ptr<firefly::Node>> sub_nodes;
  std::vector<std::shared_ptr<firefly::Reader<BenchMessage>>> readers;

  auto pub_node = firefly::CreateNode("scale_pub_" + std::to_string(subscribers));
  if (!pub_node) {
    *error = "CreateNode(pub) failed";
    return false;
  }

  for (int i = 0; i < subscribers; ++i) {
    auto stats = std::make_shared<SubStats>();
    stats->slow.store(i < slow_count);
    auto sub_node =
        firefly::CreateNode("scale_sub_" + std::to_string(subscribers) + "_" +
                            std::to_string(i));
    if (!sub_node) {
      *error = "CreateNode(sub) failed";
      return false;
    }
    auto reader = sub_node.value->CreateReader<BenchMessage>(
        opt.channel,
        [stats](const firefly::MessageContext&,
                const std::shared_ptr<const BenchMessage>& msg) {
          const std::uint64_t seq = msg->seq();
          stats->seen.fetch_add(1, std::memory_order_relaxed);
          if (!stats->recording.load(std::memory_order_relaxed)) {
            return firefly::CallbackResult::kOk;
          }
          if (stats->first_seq == 0) stats->first_seq = seq;
          stats->last_seq = seq;
          if (stats->slow.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(500us);
          }
          stats->received.fetch_add(1, std::memory_order_release);
          return firefly::CallbackResult::kOk;
        });
    if (!reader) {
      *error = "CreateReader failed";
      return false;
    }
    subs.push_back(stats);
    readers.push_back(reader.value);
    sub_nodes.push_back(std::move(sub_node.value));
  }

  auto writer = pub_node.value->CreateWriter<BenchMessage>(opt.channel);
  if (!writer) {
    *error = "CreateWriter failed";
    return false;
  }

  // 订阅关系全部建立后再开测：HasReader 只说明至少一个，所以再用「每个
  // 订阅者的回调都跑过至少一次」补齐。
  const auto ready_deadline = std::chrono::steady_clock::now() + 10s;
  while (std::chrono::steady_clock::now() < ready_deadline) {
    BenchMessage probe;
    probe.set_seq(0);
    probe.set_sent_ns(SteadyNowNs());
    writer.value->Write(probe);
    bool all_seen = true;
    for (const auto& s : subs) {
      if (s->seen.load(std::memory_order_relaxed) == 0) {
        all_seen = false;
        break;
      }
    }
    if (all_seen) break;
    std::this_thread::sleep_for(20ms);
  }
  std::this_thread::sleep_for(100ms);  // 探针落定，避免带进采样窗口

  BenchMessage msg;
  msg.set_payload(std::string(static_cast<std::size_t>(opt.size), 'x'));
  std::uint64_t seq = 0;
  std::uint64_t sent = 0;
  std::uint64_t accepted = 0;
  const auto send_one = [&]() {
    msg.set_seq(++seq);
    msg.set_sent_ns(SteadyNowNs());
    if (writer.value->Write(msg) == firefly::WriteStatus::kAccepted) ++accepted;
    ++sent;
  };

  // 预热
  {
    const auto warm_end =
        std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(opt.warmup));
    if (opt.rate > 0) {
      auto tick = std::chrono::steady_clock::now();
      double credit = 0.0;
      while (std::chrono::steady_clock::now() < warm_end) {
        credit += static_cast<double>(opt.rate) / 1000.0;
        const int batch = static_cast<int>(credit);
        credit -= batch;
        for (int i = 0; i < batch; ++i) send_one();
        tick += 1ms;
        std::this_thread::sleep_until(tick);
      }
    } else {
      while (std::chrono::steady_clock::now() < warm_end) send_one();
    }
    std::this_thread::sleep_for(100ms);
  }

  // 打开采样开关：清空探针累积，之后回调只统计窗口内的帧。
  sent = 0;
  accepted = 0;
  for (const auto& s : subs) {
    s->received.store(0, std::memory_order_relaxed);
    s->first_seq = 0;
    s->last_seq = 0;
    s->recording.store(true, std::memory_order_relaxed);
  }

  const auto window_start = std::chrono::steady_clock::now();
  const auto window_end =
      window_start +
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(opt.duration));
  if (opt.rate > 0) {
    auto tick = window_start;
    double credit = 0.0;
    while (std::chrono::steady_clock::now() < window_end) {
      credit += static_cast<double>(opt.rate) / 1000.0;
      const int batch = static_cast<int>(credit);
      credit -= batch;
      for (int i = 0; i < batch; ++i) send_one();
      tick += 1ms;
      std::this_thread::sleep_until(tick);
    }
  } else {
    while (std::chrono::steady_clock::now() < window_end) send_one();
  }
  const double window_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                    window_start)
          .count();
  // 先关采样开关再收尾：窗口边界之后派发的帧不再计入。
  for (const auto& s : subs) {
    s->recording.store(false, std::memory_order_relaxed);
  }

  // 有界收尾：所有订阅者合计 300ms 不再增长即停，最多 3 秒。
  {
    std::uint64_t last_total = 0;
    auto quiet_since = std::chrono::steady_clock::now();
    const auto hard_deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < hard_deadline) {
      std::uint64_t total = 0;
      for (const auto& s : subs) total += s->received.load(std::memory_order_acquire);
      if (total != last_total) {
        last_total = total;
        quiet_since = std::chrono::steady_clock::now();
      } else if (std::chrono::steady_clock::now() - quiet_since > 300ms) {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
  }

  out->subscribers = subscribers;
  out->slow = slow_count;
  out->sent = sent;
  out->accepted = accepted;
  out->window_s = window_s;
  for (const auto& s : subs) {
    const std::uint64_t received = s->received.load(std::memory_order_acquire);
    const std::uint64_t expected =
        s->last_seq >= s->first_seq && s->first_seq != 0
            ? s->last_seq - s->first_seq + 1
            : 0;
    out->received_total += received;
    out->expected_total += expected;
    if (expected > received) out->lost_total += expected - received;
  }

  readers.clear();
  sub_nodes.clear();
  writer.value.reset();
  pub_node.value.reset();
  std::this_thread::sleep_for(100ms);  // 让端口与注册记录落定
  return true;
}

std::string BuildJson(const Options& opt,
                      const firefly::bench::BenchEnv& env,
                      const std::vector<PointResult>& points) {
  std::ostringstream out;
  out << '{';
  out << "\"tool\":\"bench_scaling\"";
  out << ",\"schema\":1";
  out << ",\"env\":{"
      << "\"backend\":" << JsonString(env.backend)
      << ",\"build_type\":" << JsonString(env.build_type)
      << ",\"compiler\":" << JsonString(env.compiler)
      << ",\"os\":" << JsonString(env.os)
      << ",\"arch\":" << JsonString(env.arch)
      << ",\"cpu\":" << JsonString(env.cpu)
      << ",\"cores\":" << env.cores
      << ",\"commit\":" << JsonString(env.commit)
      << ",\"firefly_version\":" << JsonString(env.firefly_version)
      << ",\"protobuf_version\":" << JsonString(env.protobuf_version)
      << ",\"nng_version\":" << JsonString(env.nng_version)
      << '}';
  out << ",\"params\":{"
      << "\"mode\":\"inproc\""
      << ",\"size\":" << opt.size
      << ",\"rate\":" << opt.rate
      << ",\"duration_s\":" << JsonNumber(opt.duration)
      << ",\"warmup_s\":" << JsonNumber(opt.warmup)
      << ",\"slow_ratio\":" << JsonNumber(opt.slow_ratio)
      << ",\"channel\":" << JsonString(opt.channel)
      << '}';
  out << ",\"points\":[";
  for (std::size_t i = 0; i < points.size(); ++i) {
    const auto& p = points[i];
    if (i != 0) out << ',';
    out << '{' << "\"subscribers\":" << p.subscribers
        << ",\"slow_subscribers\":" << p.slow
        << ",\"sent\":" << p.sent
        << ",\"accepted\":" << p.accepted
        << ",\"received_total\":" << p.received_total
        << ",\"expected_total\":" << p.expected_total
        << ",\"lost_total\":" << p.lost_total
        << ",\"window_s\":" << JsonNumber(p.window_s)
        << ",\"effective_throughput\":"
        << JsonNumber(p.window_s > 0
                          ? static_cast<double>(p.received_total) / p.window_s
                          : 0.0)
        << ",\"effective_drop_rate\":"
        << JsonNumber(p.expected_total == 0
                          ? 0.0
                          : static_cast<double>(p.lost_total) /
                                static_cast<double>(p.expected_total))
        << '}';
  }
  out << ']';
  out << ",\"notes\":["
      << JsonString("each point rebuilds its publishers and subscribers")
      << ',' << JsonString("loss is expected above the transport's capacity")
      << ']';
  out << '}';
  return out.str();
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!ParseArgs(argc, argv, &opt)) return 2;
  if (!firefly::Init("firefly_bench_scaling")) {
    std::fprintf(stderr, "firefly::Init failed\n");
    return 3;
  }

  std::vector<PointResult> points;
  points.reserve(opt.counts.size());
  for (const int count : opt.counts) {
    const int slow = static_cast<int>(opt.slow_ratio * count + 0.5);
    PointResult point;
    std::string error;
    if (!RunPoint(opt, count, std::min(slow, count - 1), &point, &error)) {
      std::fprintf(stderr, "scaling point (%d subscribers) failed: %s\n", count,
                   error.c_str());
      firefly::Clear();
      return 4;
    }
    points.push_back(point);
    // 进度行走 stderr：stdout 只放 JSON，脚本直接 json.loads(stdout)。
    std::fprintf(stderr, "subscribers=%d slow=%d throughput=%.1f/s drop=%.3f\n",
                 count, point.slow,
                 point.window_s > 0
                     ? static_cast<double>(point.received_total) / point.window_s
                     : 0.0,
                 point.expected_total == 0
                     ? 0.0
                     : static_cast<double>(point.lost_total) /
                           static_cast<double>(point.expected_total));
    std::fflush(stderr);
  }

  const firefly::bench::BenchEnv env = firefly::bench::CollectEnv(
      FIREFLY_WITH_NNG ? "nng" : "memory");
  const std::string json = BuildJson(opt, env, points);
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "cannot write %s\n", opt.json.c_str());
    firefly::Clear();
    return 5;
  }
  firefly::Clear();
  return 0;
}
