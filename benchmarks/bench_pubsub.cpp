// 3.1 Pub/Sub 吞吐基准（第一版：同进程，回调订阅）。
//
// 口径：
//   - 发布侧统计窗口内的 Write 尝试次数与 kOk 次数（"本地接受"）。
//   - 每个订阅者独立统计收到的条数、首/末 seq，丢失 = (末 - 首 + 1) - 收到。
//     因此它同时反映传输丢弃与回调侧丢弃，不含"窗口边界之外"的偏差。
//   - 延迟只在 --latency 打开时采样：同机 steady_clock 可比，跨机不可比。
//     打开后每消息多一次互斥锁，报告里会标注这个开销。
//
// 这个工具不做参数扫描：扫描与汇总交给 scripts/bench_matrix.py 多次调用，
// 每次只输出一条 JSON。这样单次运行可复现，汇总也能换阈值。

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
using firefly::bench::BenchEnv;
using firefly::bench::BenchMessage;
using firefly::bench::JsonNumber;
using firefly::bench::JsonString;
using firefly::bench::Percentile;
using firefly::bench::ResourceSample;
using firefly::bench::SampleResources;
using firefly::bench::SteadyNowNs;

struct Options {
  std::string mode = "inproc";
  std::string role = "all";  // cross 模式下为 pub / sub
  int rate = 0;              // 条/秒；0 = 不限速
  int size = 64;             // payload 字节数
  double duration = 5.0;     // 采样窗口（秒）
  double warmup = 1.0;       // 预热（秒），不计入结果
  int subscribers = 1;
  int slow = 0;              // 前 N 个订阅者在回调里人为变慢
  bool latency = false;
  std::string channel = "bench/pubsub";
  std::string json;
};

void PrintUsage() {
  std::fprintf(stderr,
               "usage: firefly_bench_pubsub [options]\n"
               "  --mode inproc|cross    cross 需要另一进程配合（--role pub|sub）\n"
               "  --role pub|sub         cross 模式下的本进程角色\n"
               "  --rate N               messages per second, 0 = unthrottled\n"
               "  --size N               payload bytes (default 64)\n"
               "  --duration SEC         sampling window (default 5)\n"
               "  --warmup SEC           warmup before sampling (default 1)\n"
               "  --subscribers N        readers in this process (default 1)\n"
               "  --slow N               first N readers sleep in the callback\n"
               "  --latency              sample per-message latency (adds a lock)\n"
               "  --channel NAME         channel name\n"
               "  --json PATH            write the result JSON to PATH\n");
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
    } else if (arg == "--mode") {
      const char* v = next("--mode");
      if (v == nullptr) return false;
      opt->mode = v;
    } else if (arg == "--role") {
      const char* v = next("--role");
      if (v == nullptr) return false;
      opt->role = v;
    } else if (arg == "--rate") {
      const char* v = next("--rate");
      if (v == nullptr) return false;
      opt->rate = std::atoi(v);
    } else if (arg == "--size") {
      const char* v = next("--size");
      if (v == nullptr) return false;
      opt->size = std::atoi(v);
    } else if (arg == "--duration") {
      const char* v = next("--duration");
      if (v == nullptr) return false;
      opt->duration = std::atof(v);
    } else if (arg == "--warmup") {
      const char* v = next("--warmup");
      if (v == nullptr) return false;
      opt->warmup = std::atof(v);
    } else if (arg == "--subscribers") {
      const char* v = next("--subscribers");
      if (v == nullptr) return false;
      opt->subscribers = std::atoi(v);
    } else if (arg == "--slow") {
      const char* v = next("--slow");
      if (v == nullptr) return false;
      opt->slow = std::atoi(v);
    } else if (arg == "--channel") {
      const char* v = next("--channel");
      if (v == nullptr) return false;
      opt->channel = v;
    } else if (arg == "--json") {
      const char* v = next("--json");
      if (v == nullptr) return false;
      opt->json = v;
    } else if (arg == "--latency") {
      opt->latency = true;
    } else {
      std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
      PrintUsage();
      return false;
    }
  }
  if (opt->subscribers < 1 || opt->size < 0 || opt->duration <= 0.0) {
    std::fprintf(stderr, "invalid numeric option\n");
    return false;
  }
  return true;
}

// 单个订阅者的统计。received/first/last/seen 由该订阅者自己的回调线程写，
// 主线程只读；用 release/acquire 让回调内的延迟样本对主线程可见。
struct SubStats {
  std::uint64_t first_seq = 0;
  std::uint64_t last_seq = 0;
  std::atomic<std::uint64_t> received{0};
  std::atomic<bool> slow{false};
  bool latency_enabled = false;
  std::mutex latency_mutex;
  std::vector<double> latency_us;
};

std::string BuildJson(const Options& opt, const BenchEnv& env,
                      const ResourceSample& before, const ResourceSample& after,
                      std::uint64_t sent, std::uint64_t accepted,
                      double window_s,
                      const std::vector<std::shared_ptr<SubStats>>& subs) {
  std::ostringstream out;
  out << '{';
  out << "\"tool\":\"bench_pubsub\"";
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
      << "\"mode\":" << JsonString(opt.mode)
      << ",\"rate\":" << opt.rate
      << ",\"size\":" << opt.size
      << ",\"duration_s\":" << JsonNumber(opt.duration)
      << ",\"warmup_s\":" << JsonNumber(opt.warmup)
      << ",\"subscribers\":" << opt.subscribers
      << ",\"slow_subscribers\":" << opt.slow
      << ",\"latency_enabled\":" << (opt.latency ? "true" : "false")
      << ",\"channel\":" << JsonString(opt.channel)
      << '}';

  std::uint64_t received_total = 0;
  std::uint64_t lost_total = 0;
  std::uint64_t expected_total = 0;
  out << ",\"subscribers\":[";
  for (std::size_t i = 0; i < subs.size(); ++i) {
    const auto& s = subs[i];
    const std::uint64_t received = s->received.load(std::memory_order_acquire);
    const std::uint64_t expected = s->last_seq >= s->first_seq && s->first_seq != 0
                                       ? s->last_seq - s->first_seq + 1
                                       : 0;
    const std::uint64_t lost = expected > received ? expected - received : 0;
    received_total += received;
    lost_total += lost;
    expected_total += expected;
    if (i != 0) out << ',';
    out << '{' << "\"index\":" << i << ",\"slow\":" << (s->slow.load() ? "true" : "false")
        << ",\"received\":" << received << ",\"first_seq\":" << s->first_seq
        << ",\"last_seq\":" << s->last_seq << ",\"expected\":" << expected
        << ",\"lost\":" << lost
        << ",\"drop_rate\":" << JsonNumber(expected == 0 ? 0.0 : static_cast<double>(lost) / static_cast<double>(expected));
    if (opt.latency) {
      std::vector<double> samples;
      {
        std::lock_guard<std::mutex> lock(s->latency_mutex);
        samples = s->latency_us;
      }
      out << ",\"latency_us\":{"
          << "\"samples\":" << samples.size()
          << ",\"p50\":" << JsonNumber(Percentile(samples, 0.50))
          << ",\"p95\":" << JsonNumber(Percentile(samples, 0.95))
          << ",\"p99\":" << JsonNumber(Percentile(samples, 0.99))
          << '}';
    }
    out << '}';
  }
  out << ']';

  out << ",\"result\":{"
      << "\"sent\":" << sent
      << ",\"accepted\":" << accepted
      << ",\"window_s\":" << JsonNumber(window_s)
      << ",\"publish_rate\":" << JsonNumber(window_s > 0 ? static_cast<double>(sent) / window_s : 0.0)
      << ",\"received_total\":" << received_total
      << ",\"expected_total\":" << expected_total
      << ",\"lost_total\":" << lost_total
      << ",\"effective_throughput\":" << JsonNumber(window_s > 0 ? static_cast<double>(received_total) / window_s : 0.0)
      << ",\"effective_drop_rate\":" << JsonNumber(expected_total == 0 ? 0.0 : static_cast<double>(lost_total) / static_cast<double>(expected_total))
      << '}';

  out << ",\"resources\":{"
      << "\"before\":{\"cpu_s\":" << JsonNumber(before.cpu_seconds)
      << ",\"rss_bytes\":" << before.rss_bytes
      << ",\"threads\":" << before.threads
      << ",\"handles\":" << before.handles
      << ",\"valid\":" << (before.valid ? "true" : "false") << '}'
      << ",\"after\":{\"cpu_s\":" << JsonNumber(after.cpu_seconds)
      << ",\"rss_bytes\":" << after.rss_bytes
      << ",\"threads\":" << after.threads
      << ",\"handles\":" << after.handles
      << ",\"valid\":" << (after.valid ? "true" : "false") << '}'
      << '}';
  out << ",\"notes\":[";
  out << JsonString("delivery is best-effort; loss is expected above the transport's capacity");
  if (opt.latency) {
    out << ',' << JsonString("latency sampling adds one mutex per message and is same-host only");
  }
  out << ']';
  out << '}';
  return out.str();
}

// ---------------- 跨进程模式 ----------------
// 两个进程通过发现中心互相看见：订阅端先起、打印就绪，发布端再起。
// 窗口起点用一条 seq==0 的标记帧对齐：发布端预热结束后连发若干标记，
// 订阅端收到第一条标记后清零计数并开始自己的窗口。标记允许重复（首发可能
// 落在订阅握手完成之前被丢弃），重复标记只清零计数、不重新计时。
constexpr char kSubReady[] = "BENCH_SUB_READY";
constexpr char kPubReady[] = "BENCH_PUB_READY";

struct CrossSignal {
  std::atomic<bool> started{false};
};

int RunCrossSub(const Options& opt) {
  if (!firefly::Init("firefly_bench_pubsub_sub")) {
    std::fprintf(stderr, "firefly::Init failed\n");
    return 3;
  }
  auto signal = std::make_shared<CrossSignal>();
  std::vector<std::shared_ptr<SubStats>> subs;
  std::vector<std::shared_ptr<firefly::Reader<BenchMessage>>> readers;
  std::vector<std::unique_ptr<firefly::Node>> nodes;
  for (int i = 0; i < opt.subscribers; ++i) {
    auto stats = std::make_shared<SubStats>();
    stats->slow.store(i < opt.slow);
    auto node = firefly::CreateNode("cross_sub_" + std::to_string(i));
    if (!node) {
      std::fprintf(stderr, "CreateNode(cross_sub_%d) failed\n", i);
      return 4;
    }
    auto reader = node.value->CreateReader<BenchMessage>(
        opt.channel,
        [stats, signal](const firefly::MessageContext&,
                        const std::shared_ptr<const BenchMessage>& msg) {
          const std::uint64_t seq = msg->seq();
          if (seq == 0) {
            signal->started.store(true, std::memory_order_release);
            return firefly::CallbackResult::kOk;
          }
          if (stats->first_seq == 0) stats->first_seq = seq;
          stats->last_seq = seq;
          if (stats->latency_enabled) {
            const double us =
                static_cast<double>(SteadyNowNs() - msg->sent_ns()) / 1000.0;
            std::lock_guard<std::mutex> lock(stats->latency_mutex);
            stats->latency_us.push_back(us);
          }
          if (stats->slow.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(500us);
          }
          stats->received.fetch_add(1, std::memory_order_release);
          return firefly::CallbackResult::kOk;
        });
    if (!reader) {
      std::fprintf(stderr, "CreateReader(%s) failed\n", opt.channel.c_str());
      return 4;
    }
    subs.push_back(stats);
    readers.push_back(reader.value);
    nodes.push_back(std::move(node.value));
  }

  // 先告诉驱动可以启动发布端；此刻订阅已注册，发布端的 GetWriter 能看到。
  std::fprintf(stderr, "%s\n", kSubReady);
  std::fflush(stderr);

  const auto start_deadline = std::chrono::steady_clock::now() + 15s;
  while (!signal->started.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < start_deadline) {
    std::this_thread::sleep_for(10ms);
  }
  if (!signal->started.load(std::memory_order_acquire)) {
    std::fprintf(stderr, "no marker frame within 15s\n");
    return 6;
  }
  // 标记可能连发多条：等它们与预热帧落定后再清零，避免把预热算进窗口。
  std::this_thread::sleep_for(100ms);
  for (const auto& s : subs) {
    s->received.store(0, std::memory_order_relaxed);
    s->first_seq = 0;
    s->last_seq = 0;
    if (opt.latency) {
      std::lock_guard<std::mutex> lock(s->latency_mutex);
      s->latency_us.clear();
    }
  }

  const ResourceSample before = SampleResources();
  const auto window_start = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(opt.duration)));
  const double window_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                    window_start)
          .count();
  // 有界收尾：合计 300ms 不再增长即停，最多 2 秒。
  {
    std::uint64_t last_total = 0;
    auto quiet_since = std::chrono::steady_clock::now();
    const auto hard_deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < hard_deadline) {
      std::uint64_t total = 0;
      for (const auto& s : subs) {
        total += s->received.load(std::memory_order_acquire);
      }
      if (total != last_total) {
        last_total = total;
        quiet_since = std::chrono::steady_clock::now();
      } else if (std::chrono::steady_clock::now() - quiet_since > 300ms) {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
  }
  const ResourceSample after = SampleResources();
  const BenchEnv env = firefly::bench::CollectEnv(FIREFLY_WITH_NNG ? "nng"
                                                                  : "memory");
  const std::string json =
      BuildJson(opt, env, before, after, 0, 0, window_s, subs);
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "cannot write %s\n", opt.json.c_str());
    firefly::Clear();
    return 7;
  }
  firefly::Clear();
  return 0;
}

int RunCrossPub(const Options& opt) {
  if (!firefly::Init("firefly_bench_pubsub_pub")) {
    std::fprintf(stderr, "firefly::Init failed\n");
    return 3;
  }
  auto node = firefly::CreateNode("cross_pub");
  if (!node) {
    std::fprintf(stderr, "CreateNode(cross_pub) failed\n");
    return 3;
  }
  auto writer = node.value->CreateWriter<BenchMessage>(opt.channel);
  if (!writer) {
    std::fprintf(stderr, "CreateWriter(%s) failed\n", opt.channel.c_str());
    return 5;
  }
  const auto ready_deadline = std::chrono::steady_clock::now() + 15s;
  while (!writer.value->HasReader() &&
         std::chrono::steady_clock::now() < ready_deadline) {
    std::this_thread::sleep_for(20ms);
  }
  if (!writer.value->HasReader()) {
    std::fprintf(stderr, "no reader attached within 15s\n");
    return 6;
  }
  std::fprintf(stderr, "%s\n", kPubReady);
  std::fflush(stderr);

  const std::string payload(static_cast<std::size_t>(opt.size), 'x');
  BenchMessage msg;
  msg.set_payload(payload);
  std::uint64_t seq = 0;
  std::uint64_t sent = 0;
  std::uint64_t accepted = 0;
  const auto send_one = [&]() {
    msg.set_seq(++seq);
    msg.set_sent_ns(SteadyNowNs());
    if (writer.value->Write(msg) == firefly::WriteStatus::kAccepted) ++accepted;
    ++sent;
  };
  auto publish_for = [&](double seconds) {
    const auto end =
        std::chrono::steady_clock::now() +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(seconds));
    if (opt.rate > 0) {
      auto tick = std::chrono::steady_clock::now();
      double credit = 0.0;
      while (std::chrono::steady_clock::now() < end) {
        credit += static_cast<double>(opt.rate) / 1000.0;
        const int batch = static_cast<int>(credit);
        credit -= batch;
        for (int i = 0; i < batch; ++i) send_one();
        tick += 1ms;
        std::this_thread::sleep_until(tick);
      }
    } else {
      while (std::chrono::steady_clock::now() < end) send_one();
    }
  };

  publish_for(opt.warmup);
  // 标记帧：连发 20 条，覆盖订阅握手尚未完成的时段；订阅端只认第一条。
  for (int i = 0; i < 20; ++i) {
    BenchMessage marker;
    marker.set_seq(0);
    marker.set_sent_ns(SteadyNowNs());
    writer.value->Write(marker);
    std::this_thread::sleep_for(10ms);
  }
  sent = 0;
  accepted = 0;

  const ResourceSample before = SampleResources();
  const auto window_start = std::chrono::steady_clock::now();
  publish_for(opt.duration);
  const double window_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                    window_start)
          .count();
  const ResourceSample after = SampleResources();
  const BenchEnv env = firefly::bench::CollectEnv(FIREFLY_WITH_NNG ? "nng"
                                                                  : "memory");
  const std::vector<std::shared_ptr<SubStats>> none;
  const std::string json =
      BuildJson(opt, env, before, after, sent, accepted, window_s, none);
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "cannot write %s\n", opt.json.c_str());
    firefly::Clear();
    return 7;
  }
  firefly::Clear();
  return 0;
}

int RunCross(const Options& opt) {
  if (opt.role == "sub") return RunCrossSub(opt);
  if (opt.role == "pub") return RunCrossPub(opt);
  std::fprintf(stderr, "cross mode needs --role pub|sub\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!ParseArgs(argc, argv, &opt)) return 2;
  if (opt.mode == "cross") return RunCross(opt);
  if (opt.mode != "inproc") {
    std::fprintf(stderr,
                 "bench_pubsub: unknown mode '%s' (inproc|cross)\n",
                 opt.mode.c_str());
    return 2;
  }

  if (!firefly::Init("firefly_bench_pubsub")) {
    std::fprintf(stderr, "firefly::Init failed\n");
    return 3;
  }

  auto pub_node = firefly::CreateNode("bench_pub");
  if (!pub_node) {
    std::fprintf(stderr, "CreateNode(bench_pub) failed: %s\n",
                 pub_node.message.c_str());
    return 3;
  }

  std::vector<std::shared_ptr<SubStats>> subs;
  std::vector<std::shared_ptr<firefly::Reader<BenchMessage>>> readers;
  // 订阅者节点的生命周期必须覆盖 reader：节点析构会把端点和回调一起收掉。
  std::vector<std::unique_ptr<firefly::Node>> sub_nodes;
  subs.reserve(static_cast<std::size_t>(opt.subscribers));
  readers.reserve(static_cast<std::size_t>(opt.subscribers));
  sub_nodes.reserve(static_cast<std::size_t>(opt.subscribers));
  for (int i = 0; i < opt.subscribers; ++i) {
    auto stats = std::make_shared<SubStats>();
    stats->latency_enabled = opt.latency;
    stats->slow.store(i < opt.slow);
    auto sub_node = firefly::CreateNode("bench_sub_" + std::to_string(i));
    if (!sub_node) {
      std::fprintf(stderr, "CreateNode(bench_sub_%d) failed\n", i);
      return 4;
    }
    auto reader = sub_node.value->CreateReader<BenchMessage>(
        opt.channel,
        [stats](const firefly::MessageContext&,
                const std::shared_ptr<const BenchMessage>& msg) {
          const std::uint64_t seq = msg->seq();
          if (stats->first_seq == 0) stats->first_seq = seq;
          stats->last_seq = seq;
          if (stats->latency_enabled) {
            const double us =
                static_cast<double>(SteadyNowNs() - msg->sent_ns()) / 1000.0;
            std::lock_guard<std::mutex> lock(stats->latency_mutex);
            stats->latency_us.push_back(us);
          }
          // 慢订阅者：故意拖住回调线程，让上游队列承压。
          if (stats->slow.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(500us);
          }
          stats->received.fetch_add(1, std::memory_order_release);
          return firefly::CallbackResult::kOk;
        });
    if (!reader) {
      std::fprintf(stderr, "CreateReader(%s) failed: %s\n", opt.channel.c_str(),
                   reader.message.c_str());
      return 4;
    }
    subs.push_back(stats);
    readers.push_back(reader.value);
    sub_nodes.push_back(std::move(sub_node.value));
  }

  auto writer = pub_node.value->CreateWriter<BenchMessage>(opt.channel);
  if (!writer) {
    std::fprintf(stderr, "CreateWriter(%s) failed: %s\n", opt.channel.c_str(),
                 writer.message.c_str());
    return 5;
  }

  // 发现的拨号是异步的：固定等待一次，再用 HasReader 等到订阅关系建立。
  const auto ready_deadline = std::chrono::steady_clock::now() + 5s;
  while (!writer.value->HasReader() &&
         std::chrono::steady_clock::now() < ready_deadline) {
    std::this_thread::sleep_for(20ms);
  }
  if (!writer.value->HasReader()) {
    std::fprintf(stderr, "no reader attached within 5s\n");
    return 6;
  }

  const std::string payload(static_cast<std::size_t>(opt.size), 'x');
  BenchMessage msg;
  msg.set_payload(payload);
  std::uint64_t seq = 0;
  std::uint64_t sent = 0;
  std::uint64_t accepted = 0;

  const auto send_one = [&]() {
    msg.set_seq(++seq);
    msg.set_sent_ns(SteadyNowNs());
    if (writer.value->Write(msg) == firefly::WriteStatus::kAccepted) ++accepted;
    ++sent;
  };

  // ---- 预热：不计入结果，结束后停 100ms 让在途消息落地 ----
  {
    const auto warm_end = std::chrono::steady_clock::now() +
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

  // 重置窗口统计：warmup 的消息不再影响 first/last。
  sent = 0;
  accepted = 0;
  for (const auto& s : subs) {
    s->received.store(0, std::memory_order_relaxed);
    s->first_seq = 0;
    s->last_seq = 0;
    if (opt.latency) {
      std::lock_guard<std::mutex> lock(s->latency_mutex);
      s->latency_us.clear();
    }
  }

  const ResourceSample before = SampleResources();
  const auto window_start = std::chrono::steady_clock::now();
  const auto window_end = window_start +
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
  const double window_s = std::chrono::duration<double>(
                              std::chrono::steady_clock::now() - window_start)
                              .count();

  // 有界收尾：等到所有订阅者的 received 300ms 不再增长，最多再等 2 秒。
  {
    std::uint64_t last_total = 0;
    auto quiet_since = std::chrono::steady_clock::now();
    const auto hard_deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < hard_deadline) {
      std::uint64_t total = 0;
      for (const auto& s : subs) {
        total += s->received.load(std::memory_order_acquire);
      }
      if (total != last_total) {
        last_total = total;
        quiet_since = std::chrono::steady_clock::now();
      } else if (std::chrono::steady_clock::now() - quiet_since > 300ms) {
        break;
      }
      std::this_thread::sleep_for(20ms);
    }
  }

  const ResourceSample after = SampleResources();
  const BenchEnv env = firefly::bench::CollectEnv(
      FIREFLY_WITH_NNG ? "nng" : "memory");
  const std::string json =
      BuildJson(opt, env, before, after, sent, accepted, window_s, subs);
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "cannot write %s\n", opt.json.c_str());
    firefly::Clear();
    return 7;
  }

  firefly::Clear();
  return 0;
}
