// 启动/停止 soak：反复建拆端点与实例，记录 CPU、RSS、线程数、句柄（POSIX 为
// 打开的 fd 数）随轮次的变化趋势。
//
// 与其它三个工具的分工：那个测"跑起来有多快"，这里测"反复启停之后有没有涨"。
// 每轮先完整建出端点（订阅者、发布者、服务、客户端），跑一轮最小流量证明它
// 真能用，再全部拆掉；资源快照只在拆完之后取，因此趋势里不会混进"峰值内存"。
//
// 两段：
//   endpoints  一个实例内反复建拆端点。同一批节点名与通道名重复使用，顺带验证
//              节点名表、注册记录与订阅关系在销毁后确实被回收；
//   instances  每轮新建一个实例（同名域 → 同一对派生端口）建端点、跑流量、
//              关停、释放，验证发现端口、线程与句柄随实例回收。
//   A 实例（另一个域）全程存活，两段都跑在它的旁边，同时验证"关停一个实例不
//   影响另一个"。
//
// 口径：
//   - 所有时间点都在"端点全部拆完"之后采样，不测峰值；
//   - 趋势用最小二乘斜率（跳过前 1/5 轮，避免首次加载的台阶混进斜率），同时给出
//     first/last/min/max，单看斜率会漏掉"先涨后回"；
//   - 发送与收到分开记：反复启停后收到的条数掉了，是功能退化，不是性能波动，
//     这种轮直接以非零退出码失败，不写进趋势里当噪声。
//
// 输出一份 JSON（rounds 数组 + 两段的 summary），环境元数据与其它基准同构。

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "bench_messages.pb.h"
#include "bench_support.h"
#include "firefly/firefly.h"

namespace {

using namespace std::chrono_literals;
using firefly::bench::BenchEnv;
using firefly::bench::BenchMessage;
using firefly::bench::EchoRequest;
using firefly::bench::EchoResponse;
using firefly::bench::JsonNumber;
using firefly::bench::JsonString;
using firefly::bench::ResourceSample;
using firefly::bench::SampleResources;
using firefly::bench::SteadyNowNs;
using Clock = std::chrono::steady_clock;

// 域名带进程 ID 后缀：派生端口随域走，上一个 soak 进程放下的端口不会再被
// 下一个进程撞上。域内语义不变——同一个进程里的所有轮次仍用同一个域名、
// 同一对端口，"关停后端口能被下一个实例重新绑上"照样验证。
//
// 改名前是固定的 -a/-b 两个域名。bench_baseline 每轮起一个 soak 进程，Linux
// 上第三次在 endpoints 第 1 轮就红了：注册中心的 rep listen 报 EADDRINUSE
// （端口还挂在上一进程的监听上），于是转从实例去 dial，而那个"主实例"已经
// 不在，dial 拿到 Connection refused，CreateReader 直接返回 kTransport。
// 跨进程重启的端口竞争属于 2.1 的选主/重启用例，不该混进资源趋势的测量里。
int ProcessId() {
#ifdef _WIN32
  return _getpid();
#else
  return static_cast<int>(::getpid());
#endif
}

std::string DomainWithPid(const char* base) {
  return std::string(base) + "-" + std::to_string(ProcessId());
}

// 懒初始化：第一次用到时才取 pid，main 里也不再需要显式赋值。
const std::string& PeerDomain() {
  static const std::string value = DomainWithPid("firefly-bench-soak-a");
  return value;
}

const std::string& CycleDomain() {
  static const std::string value = DomainWithPid("firefly-bench-soak-b");
  return value;
}

struct Options {
  std::string phase = "both";  // both / endpoints / instances
  int rounds = 20;             // 每段的轮数
  int endpoints = 2;           // 每轮建几个通道（各自一对读者/写者）
  int messages = 10;           // 每通道每轮发送条数
  int size = 256;              // payload 字节数
  int drain_ms = 1000;         // 实例关停的排空预算
  std::string json;
};

void PrintUsage() {
  std::fprintf(stderr,
               "usage: firefly_bench_soak [options]\n"
               "  --phase both|endpoints|instances  which loop to run (default both)\n"
               "  --rounds N         rounds per phase (default 20)\n"
               "  --endpoints N      channels created per round (default 2)\n"
               "  --messages N       messages per channel per round (default 10)\n"
               "  --size N           payload bytes (default 256)\n"
               "  --drain-ms N       drain budget per instance shutdown (default 1000)\n"
               "  --json PATH        write the result JSON to PATH\n");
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
    } else if (arg == "--phase") {
      const char* v = next("--phase");
      if (v == nullptr) return false;
      opt->phase = v;
    } else if (arg == "--rounds") {
      const char* v = next("--rounds");
      if (v == nullptr) return false;
      opt->rounds = std::atoi(v);
    } else if (arg == "--endpoints") {
      const char* v = next("--endpoints");
      if (v == nullptr) return false;
      opt->endpoints = std::atoi(v);
    } else if (arg == "--messages") {
      const char* v = next("--messages");
      if (v == nullptr) return false;
      opt->messages = std::atoi(v);
    } else if (arg == "--size") {
      const char* v = next("--size");
      if (v == nullptr) return false;
      opt->size = std::atoi(v);
    } else if (arg == "--drain-ms") {
      const char* v = next("--drain-ms");
      if (v == nullptr) return false;
      opt->drain_ms = std::atoi(v);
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
  if (opt->phase != "both" && opt->phase != "endpoints" &&
      opt->phase != "instances") {
    std::fprintf(stderr, "invalid --phase: %s\n", opt->phase.c_str());
    return false;
  }
  if (opt->rounds < 1 || opt->endpoints < 1 || opt->messages < 1 ||
      opt->size < 0 || opt->drain_ms < 0) {
    std::fprintf(stderr, "invalid numeric option\n");
    return false;
  }
  return true;
}

struct RoundSample {
  std::string phase;
  int round = 0;
  double create_ms = 0.0;    // 节点 + 端点建立
  double traffic_ms = 0.0;   // 就绪探测 + 发送 + 等待投递 + 一次 RPC
  double teardown_ms = 0.0;  // 端点销毁（instances 段还含实例关停）
  double cpu_ms = 0.0;       // 本轮的 CPU 时间增量（累计值在 resources 里）
  std::uint64_t sent = 0;
  std::uint64_t received = 0;
  std::uint64_t rpc_ok = 0;
  ResourceSample resources;
};

double MsSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// 一个通道的接收计数。探针（seq==0）只用来判就绪，不计入送达。
struct ChannelStats {
  std::atomic<std::uint64_t> seen{0};
  std::atomic<std::uint64_t> delivered{0};
};

// 建端点 → 探测就绪 → 发一轮消息 + 一次 RPC → 拆端点。
// 返回 false 只用于"建不出来"这类硬失败；送达不足由 delivered 反映，由调用方
// 决定是否判失败。
bool Exchange(firefly::Runtime& rt, const Options& opt, RoundSample* out,
              std::string* error) {
  const auto create_start = Clock::now();
  auto pub_node = rt.CreateNode("soak_pub");
  auto sub_node = rt.CreateNode("soak_sub");
  if (!pub_node || !sub_node) {
    *error = "CreateNode failed: " +
             std::string(firefly::ErrorCodeToString(
                 !pub_node ? pub_node.code : sub_node.code));
    return false;
  }

  std::vector<std::shared_ptr<ChannelStats>> stats;
  std::vector<std::shared_ptr<firefly::Reader<BenchMessage>>> readers;
  stats.reserve(static_cast<std::size_t>(opt.endpoints));
  for (int i = 0; i < opt.endpoints; ++i) {
    auto channel_stats = std::make_shared<ChannelStats>();
    const std::string channel = "soak/ep/" + std::to_string(i);
    auto reader = sub_node.value->CreateReader<BenchMessage>(
        channel,
        [channel_stats](const firefly::MessageContext&,
                        const std::shared_ptr<const BenchMessage>& msg) {
          channel_stats->seen.fetch_add(1, std::memory_order_relaxed);
          if (msg->seq() != 0) {
            channel_stats->delivered.fetch_add(1, std::memory_order_relaxed);
          }
          return firefly::CallbackResult::kOk;
        });
    if (!reader) {
      *error = "CreateReader failed: " +
               std::string(firefly::ErrorCodeToString(reader.code));
      return false;
    }
    stats.push_back(channel_stats);
    readers.push_back(reader.value);
  }

  std::vector<std::shared_ptr<firefly::Writer<BenchMessage>>> writers;
  writers.reserve(static_cast<std::size_t>(opt.endpoints));
  for (int i = 0; i < opt.endpoints; ++i) {
    auto writer = pub_node.value->CreateWriter<BenchMessage>(
        "soak/ep/" + std::to_string(i));
    if (!writer) {
      *error = "CreateWriter failed: " +
               std::string(firefly::ErrorCodeToString(writer.code));
      return false;
    }
    writers.push_back(writer.value);
  }

  auto service = pub_node.value->CreateService<EchoRequest, EchoResponse>(
      "soak/echo",
      [](const std::shared_ptr<const EchoRequest>& req)
          -> firefly::ServiceResult<EchoResponse> {
        auto resp = std::make_shared<EchoResponse>();
        resp->set_seq(req->seq());
        resp->set_payload(req->payload());
        return {firefly::ErrorCode::kOk, resp};
      });
  auto client = sub_node.value->CreateClient<EchoRequest, EchoResponse>("soak/echo");
  if (!service || !client) {
    *error = "CreateService/CreateClient failed";
    return false;
  }
  out->create_ms = MsSince(create_start);

  const auto traffic_start = Clock::now();
  // 就绪：连发探针直到每个通道的回调都跑过至少一次。首发可能落在订阅握手
  // 完成之前被丢弃，所以重发、只判"是否见过"。
  {
    BenchMessage probe;
    probe.set_seq(0);
    const auto deadline = Clock::now() + 5s;
    while (Clock::now() < deadline) {
      probe.set_sent_ns(SteadyNowNs());
      for (auto& writer : writers) writer->Write(probe);
      bool all_seen = true;
      for (const auto& s : stats) {
        if (s->seen.load(std::memory_order_relaxed) == 0) {
          all_seen = false;
          break;
        }
      }
      if (all_seen) break;
      std::this_thread::sleep_for(10ms);
    }
    std::this_thread::sleep_for(20ms);  // 探针落定，别混进投递统计
  }

  BenchMessage msg;
  msg.set_payload(std::string(static_cast<std::size_t>(opt.size), 'x'));
  for (int i = 1; i <= opt.messages; ++i) {
    msg.set_seq(static_cast<std::uint64_t>(i));
    msg.set_sent_ns(SteadyNowNs());
    for (auto& writer : writers) {
      writer->Write(msg);
      ++out->sent;
    }
  }
  if (!client.value->WaitForService(2s)) {
    *error = "service not discovered";
    return false;
  }
  {
    EchoRequest req;
    req.set_seq(1);
    req.set_payload(std::string(static_cast<std::size_t>(opt.size), 'y'));
    const auto resp = client.value->SendRequest(req, 2s);
    if (resp && resp.code == firefly::ErrorCode::kOk && resp->seq() == 1) {
      ++out->rpc_ok;
    }
  }

  // 有界收尾：等到每个通道都收满、或 2 秒到点。反复启停后这里最先出问题
  // （订阅没建起来 / 派发线程没起来），所以按通道逐个判，不看总数。
  {
    const auto deadline = Clock::now() + 2s;
    while (Clock::now() < deadline) {
      bool all_done = true;
      for (const auto& s : stats) {
        if (s->delivered.load(std::memory_order_relaxed) <
            static_cast<std::uint64_t>(opt.messages)) {
          all_done = false;
          break;
        }
      }
      if (all_done) break;
      std::this_thread::sleep_for(10ms);
    }
  }
  out->traffic_ms = MsSince(traffic_start);
  for (const auto& s : stats) {
    out->received += s->delivered.load(std::memory_order_relaxed);
  }

  const auto teardown_start = Clock::now();
  client.value.reset();
  service.value.reset();
  writers.clear();
  readers.clear();
  pub_node.value.reset();
  sub_node.value.reset();
  out->teardown_ms = MsSince(teardown_start);
  return true;
}

// 建实例；失败时把错误码与定位串一起带回去（端口被占 vs 发现中心不可用
// 的处理方式完全不同，只报"创建失败"没法排查）。
bool MakePeer(firefly::RuntimeOptions options, std::shared_ptr<firefly::Runtime>* out,
              std::string* error) {
  auto result = firefly::Runtime::Create(options);
  if (!result) {
    *error = std::string(firefly::ErrorCodeToString(result.code)) + ": " +
             result.message;
    return false;
  }
  *out = result.value;
  return true;
}

// 固定域 + 排空预算的选项：循环里每轮都用同一份，端口因此也固定。
firefly::RuntimeOptions OptionsFor(const std::string& domain, int drain_ms) {
  firefly::RuntimeOptions options;
  options.domain = domain;
  options.drain_budget = std::chrono::milliseconds(drain_ms);
  return options;
}

// endpoints 段：同一个实例内反复建拆端点。
bool RunEndpointRound(firefly::Runtime& peer, const Options& opt, int round,
                      RoundSample* sample, std::string* error) {
  *sample = RoundSample{};
  sample->phase = "endpoints";
  sample->round = round;
  if (!Exchange(peer, opt, sample, error)) return false;
  sample->resources = SampleResources();
  return true;
}

// instances 段：每轮新建实例 → 建端点跑流量 → 关停 → 释放。
bool RunInstanceRound(const Options& opt, int round, RoundSample* sample,
                      std::string* error) {
  *sample = RoundSample{};
  sample->phase = "instances";
  sample->round = round;

  const auto create_start = Clock::now();
  std::shared_ptr<firefly::Runtime> rt;
  if (!MakePeer(OptionsFor(CycleDomain(), opt.drain_ms), &rt, error)) return false;
  RoundSample exchange;
  if (!Exchange(*rt, opt, &exchange, error)) return false;
  sample->create_ms = MsSince(create_start);  // 实例 + 端点
  sample->traffic_ms = exchange.traffic_ms;
  sample->sent = exchange.sent;
  sample->received = exchange.received;
  sample->rpc_ok = exchange.rpc_ok;

  const auto teardown_start = Clock::now();
  rt->Shutdown(std::chrono::milliseconds(opt.drain_ms));
  rt.reset();  // 析构不再关停，但把持有点放掉，让下一轮从零开始
  sample->teardown_ms = MsSince(teardown_start);  // 端点 + 实例
  sample->resources = SampleResources();
  return true;
}

struct Series {
  double first = 0.0;
  double last = 0.0;
  double min = 0.0;
  double max = 0.0;
  double slope = 0.0;  // 跳过前 1/5 轮后的最小二乘斜率，单位「每轮」
};

Series Summarize(const std::vector<RoundSample>& rounds,
                 const std::function<double(const RoundSample&)>& pick) {
  Series series;
  if (rounds.empty()) return series;
  series.first = pick(rounds.front());
  series.last = pick(rounds.back());
  series.min = series.max = series.first;
  for (const auto& round : rounds) {
    const double value = pick(round);
    if (value < series.min) series.min = value;
    if (value > series.max) series.max = value;
  }
  // 前 1/5 轮是冷启动台阶（首次分配、首次建连），把它算进斜率会把"一次性的
  // 抬升"读成"每轮都在涨"。
  const std::size_t skip = rounds.size() / 5;
  if (rounds.size() - skip < 2) return series;
  double sum_x = 0.0;
  double sum_y = 0.0;
  double sum_xy = 0.0;
  double sum_xx = 0.0;
  const double count = static_cast<double>(rounds.size() - skip);
  for (std::size_t i = skip; i < rounds.size(); ++i) {
    const double x = static_cast<double>(i + 1);
    const double y = pick(rounds[i]);
    sum_x += x;
    sum_y += y;
    sum_xy += x * y;
    sum_xx += x * x;
  }
  const double denominator = count * sum_xx - sum_x * sum_x;
  if (denominator != 0.0) {
    series.slope = (count * sum_xy - sum_x * sum_y) / denominator;
  }
  return series;
}

void WriteSeries(std::ostringstream& out, const std::vector<RoundSample>& rounds,
                 const std::function<double(const RoundSample&)>& pick) {
  const Series series = Summarize(rounds, pick);
  out << "{\"first\":" << JsonNumber(series.first)
      << ",\"last\":" << JsonNumber(series.last)
      << ",\"min\":" << JsonNumber(series.min)
      << ",\"max\":" << JsonNumber(series.max)
      << ",\"slope_per_round\":" << JsonNumber(series.slope) << '}';
}

void WriteSummary(std::ostringstream& out, const std::vector<RoundSample>& all,
                  const std::string& phase) {
  std::vector<RoundSample> rounds;
  std::uint64_t sent = 0;
  std::uint64_t received = 0;
  std::uint64_t rpc_ok = 0;
  for (const auto& round : all) {
    if (round.phase != phase) continue;
    rounds.push_back(round);
    sent += round.sent;
    received += round.received;
    rpc_ok += round.rpc_ok;
  }
  out << "\"rounds\":" << rounds.size();
  out << ",\"sent\":" << sent;
  out << ",\"received\":" << received;
  out << ",\"delivery_ratio\":"
      << JsonNumber(sent == 0 ? 0.0
                              : static_cast<double>(received) /
                                    static_cast<double>(sent));
  out << ",\"rpc_ok\":" << rpc_ok;
  out << ",\"create_ms\":";
  WriteSeries(out, rounds, [](const RoundSample& r) { return r.create_ms; });
  out << ",\"teardown_ms\":";
  WriteSeries(out, rounds, [](const RoundSample& r) { return r.teardown_ms; });
  out << ",\"cpu_ms\":";
  WriteSeries(out, rounds, [](const RoundSample& r) { return r.cpu_ms; });
  out << ",\"rss_bytes\":";
  WriteSeries(out, rounds,
              [](const RoundSample& r) {
                return static_cast<double>(r.resources.rss_bytes);
              });
  out << ",\"threads\":";
  WriteSeries(out, rounds, [](const RoundSample& r) {
    return static_cast<double>(r.resources.threads);
  });
  out << ",\"handles\":";
  WriteSeries(out, rounds, [](const RoundSample& r) {
    return static_cast<double>(r.resources.handles);
  });
}

std::string BuildJson(const Options& opt, const BenchEnv& env,
                      const std::vector<RoundSample>& rounds) {
  std::ostringstream out;
  out << '{';
  out << "\"tool\":\"bench_soak\"";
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
      << "\"phase\":" << JsonString(opt.phase)
      << ",\"rounds\":" << opt.rounds
      << ",\"endpoints\":" << opt.endpoints
      << ",\"messages\":" << opt.messages
      << ",\"size\":" << opt.size
      << ",\"drain_ms\":" << opt.drain_ms
      << ",\"peer_domain\":" << JsonString(PeerDomain())
      << ",\"cycle_domain\":" << JsonString(CycleDomain())
      << '}';
  out << ",\"rounds\":[";
  for (std::size_t i = 0; i < rounds.size(); ++i) {
    const auto& round = rounds[i];
    if (i != 0) out << ',';
    out << '{' << "\"phase\":" << JsonString(round.phase)
        << ",\"round\":" << round.round
        << ",\"create_ms\":" << JsonNumber(round.create_ms)
        << ",\"traffic_ms\":" << JsonNumber(round.traffic_ms)
        << ",\"teardown_ms\":" << JsonNumber(round.teardown_ms)
        << ",\"sent\":" << round.sent
        << ",\"received\":" << round.received
        << ",\"rpc_ok\":" << round.rpc_ok
        << ",\"cpu_s\":" << JsonNumber(round.resources.cpu_seconds)
        << ",\"cpu_ms\":" << JsonNumber(round.cpu_ms)
        << ",\"rss_bytes\":" << round.resources.rss_bytes
        << ",\"threads\":" << round.resources.threads
        << ",\"handles\":" << round.resources.handles
        << ",\"resources_valid\":"
        << (round.resources.valid ? "true" : "false") << '}';
  }
  out << ']';
  out << ",\"summary\":{";
  out << "\"endpoints\":{";
  WriteSummary(out, rounds, "endpoints");
  out << '}';
  out << ",\"instances\":{";
  WriteSummary(out, rounds, "instances");
  out << '}';
  out << '}';
  out << ",\"notes\":["
      << JsonString("resources are sampled after every endpoint is torn down, not at peak")
      << ',' << JsonString("slope skips the first fifth of the rounds to ignore cold-start steps")
      << ',' << JsonString("a phase that fails to deliver traffic exits non-zero instead of recording noise")
      << ']';
  out << '}';
  return out.str();
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!ParseArgs(argc, argv, &opt)) return 2;

  // 旁观实例：全程存活，两段循环都在它旁边跑，顺带验证实例级关停互不影响。
  std::string error;
  std::shared_ptr<firefly::Runtime> peer;
  if (!MakePeer(OptionsFor(PeerDomain(), opt.drain_ms), &peer, &error)) {
    std::fprintf(stderr, "create peer runtime failed: %s\n", error.c_str());
    return 3;
  }

  std::vector<RoundSample> rounds;
  const bool run_endpoints = opt.phase != "instances";
  const bool run_instances = opt.phase != "endpoints";
  bool traffic_broken = false;
  // CPU 是进程累计值，直接对累计值求斜率没有意义；每轮减掉上一次的快照，
  // 得到「这一轮花了多少 CPU」，趋势才可比。
  double prev_endpoints_cpu = 0.0;
  double prev_instances_cpu = 0.0;

  if (run_endpoints) {
    for (int round = 1; round <= opt.rounds; ++round) {
      RoundSample sample;
      if (!RunEndpointRound(*peer, opt, round, &sample, &error)) {
        std::fprintf(stderr, "endpoints round %d failed: %s\n", round,
                     error.c_str());
        peer->Shutdown();
        return 4;
      }
      if (sample.received < sample.sent) traffic_broken = true;
      sample.cpu_ms =
          (sample.resources.cpu_seconds - prev_endpoints_cpu) * 1000.0;
      prev_endpoints_cpu = sample.resources.cpu_seconds;
      std::fprintf(stderr,
                   "endpoints %d/%d create=%.1fms teardown=%.1fms "
                   "rss=%lluKiB threads=%u handles=%llu delivered=%llu/%llu\n",
                   round, opt.rounds, sample.create_ms, sample.teardown_ms,
                   static_cast<unsigned long long>(sample.resources.rss_bytes / 1024),
                   sample.resources.threads,
                   static_cast<unsigned long long>(sample.resources.handles),
                   static_cast<unsigned long long>(sample.received),
                   static_cast<unsigned long long>(sample.sent));
      std::fflush(stderr);
      rounds.push_back(sample);
    }
  }

  if (run_instances) {
    for (int round = 1; round <= opt.rounds; ++round) {
      RoundSample sample;
      if (!RunInstanceRound(opt, round, &sample, &error)) {
        std::fprintf(stderr, "instances round %d failed: %s\n", round,
                     error.c_str());
        peer->Shutdown();
        return 4;
      }
      if (sample.received < sample.sent) traffic_broken = true;
      sample.cpu_ms =
          (sample.resources.cpu_seconds - prev_instances_cpu) * 1000.0;
      prev_instances_cpu = sample.resources.cpu_seconds;
      std::fprintf(stderr,
                   "instances %d/%d create=%.1fms teardown=%.1fms "
                   "rss=%lluKiB threads=%u handles=%llu delivered=%llu/%llu\n",
                   round, opt.rounds, sample.create_ms, sample.teardown_ms,
                   static_cast<unsigned long long>(sample.resources.rss_bytes / 1024),
                   sample.resources.threads,
                   static_cast<unsigned long long>(sample.resources.handles),
                   static_cast<unsigned long long>(sample.received),
                   static_cast<unsigned long long>(sample.sent));
      std::fflush(stderr);
      rounds.push_back(sample);
    }
  }

  const bool peer_alive = peer->OK();
  peer->Shutdown();
  if (!peer_alive) {
    std::fprintf(stderr, "peer runtime left kRunning during the loops\n");
    return 5;
  }

  const BenchEnv env = firefly::bench::CollectEnv(
      FIREFLY_WITH_NNG ? "nng" : "memory");
  const std::string json = BuildJson(opt, env, rounds);
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "cannot write %s\n", opt.json.c_str());
    return 6;
  }
  if (traffic_broken) {
    std::fprintf(stderr,
                 "soak: at least one round delivered less than it sent\n");
    return 7;
  }
  return 0;
}
