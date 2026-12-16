// 超时唤醒精度基准：测量 kTimeout 相对预算截止时刻的延后量。
//
// 只测超时/截止路径，不测成功路径（成功路径由数据到达唤醒，不经过定时器）。
// 三条路径分成两次运行：
//   queue  排队到期线程（ClientCore::ExpiryLoop）：前一条请求占住 I/O 执行者，
//          后一条请求的预算到期由独立到期线程兑现；
//   wait   在途等待超时：单条请求在 I/O 执行者里阻塞等响应直至预算耗尽，
//          NNG 构建走 nng RECVTIMEO，内存构建走 wait_until。
// 延迟指标 late_ms = 返回时刻 - 计时起点 - budget。计时起点取在 API 调用之前，
// 早于内部计算 deadline 的时刻，所以该值相对真实延后略偏大（保守）；负值表示
// 在预算耗尽前就返回（违反下界保证），单列 early 计数。
//
// --high-res 只在 Windows 生效：进程内调用 timeBeginPeriod(1) 做对照测量，
// 不代表库默认行为（库不改进程计时分辨率）。stdout 只放 JSON，日志走 stderr。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <process.h>
#else
#include <unistd.h>
#endif

#include "bench_messages.pb.h"
#include "bench_support.h"
#include "firefly/firefly.h"

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using firefly::bench::BenchEnv;
using firefly::bench::EchoRequest;
using firefly::bench::EchoResponse;
using firefly::bench::JsonNumber;
using firefly::bench::JsonString;
using firefly::bench::Percentile;
using firefly::ErrorCode;
using Request = EchoRequest;
using Response = EchoResponse;
using SharedResponse = std::shared_ptr<Response>;
using SharedFuture = std::shared_future<SharedResponse>;
using ClientType = firefly::Client<Request, Response>;

constexpr std::size_t kPayloadBytes = 64;

struct Options {
  std::string path = "both";  // both / queue / wait
  std::vector<int> budgets_ms = {1, 5, 10, 15, 25, 50, 100};
  int rounds = 100;
  int warmup = 3;
  std::string service = "bench/timeout";
  std::string domain;
  bool high_res = false;
  std::string json;
};

void PrintUsage() {
  std::fprintf(stderr,
               "usage: firefly_bench_timeout [options]\n"
               "  --path both|queue|wait    which timeout path to measure (default both)\n"
               "  --budgets LIST            comma separated budgets in ms (default 1,5,10,15,25,50,100)\n"
               "  --rounds N                samples per budget (default 100)\n"
               "  --warmup N                warmup calls before measuring (default 3)\n"
               "  --service NAME            service name (default bench/timeout)\n"
               "  --domain NAME             named discovery domain (default with pid suffix)\n"
               "  --high-res                Windows only: timeBeginPeriod(1) for comparison\n"
               "  --json PATH               write the result JSON to PATH\n");
}

bool ParseBudgets(const std::string& text, std::vector<int>* out,
                  std::string* error) {
  out->clear();
  if (text.empty()) {
    *error = "empty --budgets";
    return false;
  }
  std::size_t start = 0;
  while (true) {
    const std::size_t comma = text.find(',', start);
    const std::string token =
        text.substr(start, comma == std::string::npos ? std::string::npos
                                                      : comma - start);
    if (token.empty()) {
      *error = "empty budget in --budgets";
      return false;
    }
    char* end = nullptr;
    const long value = std::strtol(token.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || value <= 0 || value > 60000) {
      *error = "invalid budget '" + token + "' (need 1..60000 ms)";
      return false;
    }
    out->push_back(static_cast<int>(value));
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return true;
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
    } else if (arg == "--path") {
      const char* v = next("--path");
      if (v == nullptr) return false;
      opt->path = v;
    } else if (arg == "--budgets") {
      const char* v = next("--budgets");
      if (v == nullptr) return false;
      std::string error;
      if (!ParseBudgets(v, &opt->budgets_ms, &error)) {
        std::fprintf(stderr, "--budgets: %s\n", error.c_str());
        return false;
      }
    } else if (arg == "--rounds") {
      const char* v = next("--rounds");
      if (v == nullptr) return false;
      opt->rounds = std::atoi(v);
      if (opt->rounds <= 0) {
        std::fprintf(stderr, "--rounds must be positive\n");
        return false;
      }
    } else if (arg == "--warmup") {
      const char* v = next("--warmup");
      if (v == nullptr) return false;
      opt->warmup = std::atoi(v);
      if (opt->warmup < 0) {
        std::fprintf(stderr, "--warmup must be non-negative\n");
        return false;
      }
    } else if (arg == "--service") {
      const char* v = next("--service");
      if (v == nullptr) return false;
      opt->service = v;
    } else if (arg == "--domain") {
      const char* v = next("--domain");
      if (v == nullptr) return false;
      opt->domain = v;
    } else if (arg == "--high-res") {
      opt->high_res = true;
    } else if (arg == "--json") {
      const char* v = next("--json");
      if (v == nullptr) return false;
      opt->json = v;
    } else {
      std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
      return false;
    }
  }
  if (opt->path != "both" && opt->path != "queue" && opt->path != "wait") {
    std::fprintf(stderr, "--path must be both|queue|wait\n");
    return false;
  }
  if (!opt->high_res) return true;
#if !defined(_WIN32)
  std::fprintf(stderr, "--high-res is only supported on Windows\n");
  return false;
#else
  return true;
#endif
}

int CurrentProcessId() {
#ifdef _WIN32
  return _getpid();
#else
  return static_cast<int>(::getpid());
#endif
}

// 请求门闸：只有 seq == block_seq 的 handler 会在发送应答前等待释放。
// seq 单调递增，warmup 与未阻塞的请求直接通过。
struct Gate {
  std::mutex mu;
  std::condition_variable cv;
  std::uint64_t block_seq = 0;
  std::uint64_t released_seq = 0;
  std::uint64_t entered_seq = 0;
  std::uint64_t finished_seq = 0;
};

template <typename Pred>
bool WaitGate(Gate& gate, std::chrono::milliseconds timeout, Pred pred) {
  std::unique_lock<std::mutex> lock(gate.mu);
  return gate.cv.wait_for(lock, timeout, pred);
}

void ReleaseAll(Gate& gate) {
  {
    std::lock_guard<std::mutex> lock(gate.mu);
    gate.released_seq = std::numeric_limits<std::uint64_t>::max();
  }
  gate.cv.notify_all();
}

std::shared_ptr<Request> MakeRequest(std::uint64_t seq) {
  auto req = std::make_shared<Request>();
  req->set_seq(seq);
  req->set_payload(std::string(kPayloadBytes, 'x'));
  return req;
}

ErrorCode ExtractCode(const SharedFuture& future) {
  try {
    (void)future.get();
    return ErrorCode::kOk;
  } catch (const firefly::FireflyException& exc) {
    return exc.code();
  } catch (...) {
    return ErrorCode::kTransport;
  }
}

struct PathResult {
  std::string path;
  int budget_ms = 0;
  int samples = 0;
  int timeout = 0;
  int other = 0;
  int early = 0;
  int handler_started = 0;
  double min_ms = 0.0;
  double p50_ms = 0.0;
  double p90_ms = 0.0;
  double p99_ms = 0.0;
  double max_ms = 0.0;
  double mean_ms = 0.0;
};

void FinalizeResult(PathResult* result, const std::vector<double>& lates) {
  result->samples = static_cast<int>(lates.size());
  if (lates.empty()) return;
  result->min_ms = *std::min_element(lates.begin(), lates.end());
  result->max_ms = *std::max_element(lates.begin(), lates.end());
  result->p50_ms = Percentile(lates, 0.50);
  result->p90_ms = Percentile(lates, 0.90);
  result->p99_ms = Percentile(lates, 0.99);
  result->mean_ms =
      std::accumulate(lates.begin(), lates.end(), 0.0) /
      static_cast<double>(lates.size());
  result->early = static_cast<int>(
      std::count_if(lates.begin(), lates.end(), [](double v) { return v < 0.0; }));
}

bool Warmup(const Options& opt, ClientType& client, Gate& gate,
            std::uint64_t* seq_counter, std::string* error) {
  for (int i = 0; i < opt.warmup; ++i) {
    const std::uint64_t seq = ++(*seq_counter);
    auto result = client.SendRequest(MakeRequest(seq), 5s);
    if (result.code != ErrorCode::kOk) {
      *error = "warmup request failed: " +
               std::string(firefly::ErrorCodeToString(result.code));
      return false;
    }
    if (!WaitGate(gate, 2000ms,
                  [&] { return gate.finished_seq >= seq; })) {
      *error = "warmup handler did not finish";
      return false;
    }
  }
  return true;
}

bool RunQueuePath(const Options& opt, ClientType& client, Gate& gate,
                  std::uint64_t* seq_counter,
                  std::vector<PathResult>* results, std::string* error) {
  for (const int budget : opt.budgets_ms) {
    PathResult pr;
    pr.path = "queue";
    pr.budget_ms = budget;
    std::vector<double> lates;
    lates.reserve(static_cast<std::size_t>(opt.rounds));
    const auto budget_ms = std::chrono::milliseconds(budget);
    for (int i = 0; i < opt.rounds; ++i) {
      const std::uint64_t first_seq = ++(*seq_counter);
      const std::uint64_t second_seq = ++(*seq_counter);
      {
        std::lock_guard<std::mutex> lock(gate.mu);
        gate.block_seq = first_seq;
      }
      // 前一条请求占住唯一执行者，进入 handler 后停在门闸上。
      auto first = client.AsyncSendRequest(MakeRequest(first_seq), 5s);
      if (!WaitGate(gate, 2000ms,
                    [&] { return gate.entered_seq >= first_seq; })) {
        *error = "queue: first request handler did not start";
        return false;
      }
      ++pr.handler_started;

      const auto t0 = Clock::now();
      auto second = client.AsyncSendRequest(MakeRequest(second_seq), budget_ms);
      const auto wait_limit = budget_ms + 5000ms;
      if (second.future.wait_for(wait_limit) != std::future_status::ready) {
        *error = "queue: queued request did not settle";
        return false;
      }
      const auto t1 = Clock::now();
      const ErrorCode code = ExtractCode(second.future);
      if (code != ErrorCode::kTimeout) {
        *error = "queue: expected kTimeout, got " +
                 std::string(firefly::ErrorCodeToString(code));
        return false;
      }
      ++pr.timeout;
      const double late_ms =
          std::chrono::duration<double, std::milli>(t1 - t0).count() -
          static_cast<double>(budget);
      lates.push_back(late_ms);

      // 放行前一条请求，等它完成后再进入下一轮，避免残留影响下一轮排队。
      {
        std::lock_guard<std::mutex> lock(gate.mu);
        gate.released_seq = first_seq;
      }
      gate.cv.notify_all();
      if (first.future.wait_for(2000ms) != std::future_status::ready) {
        *error = "queue: in-flight request did not finish after release";
        return false;
      }
      const ErrorCode first_code = ExtractCode(first.future);
      if (first_code != ErrorCode::kOk) {
        *error = "queue: in-flight request failed: " +
                 std::string(firefly::ErrorCodeToString(first_code));
        return false;
      }
      if (!WaitGate(gate, 2000ms,
                    [&] { return gate.finished_seq >= first_seq; })) {
        *error = "queue: handler did not finish after release";
        return false;
      }
    }
    FinalizeResult(&pr, lates);
    std::fprintf(stderr,
                 "bench_timeout: queue budget=%dms n=%d late_ms min=%.3f "
                 "p50=%.3f p90=%.3f p99=%.3f max=%.3f early=%d\n",
                 pr.budget_ms, pr.samples, pr.min_ms, pr.p50_ms, pr.p90_ms,
                 pr.p99_ms, pr.max_ms, pr.early);
    results->push_back(pr);
  }
  return true;
}

bool RunWaitPath(const Options& opt, ClientType& client, Gate& gate,
                 std::uint64_t* seq_counter,
                 std::vector<PathResult>* results, std::string* error) {
  for (const int budget : opt.budgets_ms) {
    PathResult pr;
    pr.path = "wait";
    pr.budget_ms = budget;
    std::vector<double> lates;
    lates.reserve(static_cast<std::size_t>(opt.rounds));
    const auto budget_ms = std::chrono::milliseconds(budget);
    for (int i = 0; i < opt.rounds; ++i) {
      const std::uint64_t seq = ++(*seq_counter);
      {
        std::lock_guard<std::mutex> lock(gate.mu);
        gate.block_seq = seq;
      }
      const auto t0 = Clock::now();
      const auto result = client.SendRequest(MakeRequest(seq), budget_ms);
      const auto t1 = Clock::now();
      if (result.code != ErrorCode::kTimeout) {
        *error = "wait: expected kTimeout, got " +
                 std::string(firefly::ErrorCodeToString(result.code));
        return false;
      }
      ++pr.timeout;

      bool entered = false;
      {
        std::lock_guard<std::mutex> lock(gate.mu);
        entered = gate.entered_seq >= seq;
        gate.released_seq = seq;
      }
      gate.cv.notify_all();
      if (entered) {
        ++pr.handler_started;
        if (!WaitGate(gate, 2000ms,
                      [&] { return gate.finished_seq >= seq; })) {
          *error = "wait: handler did not finish after release";
          return false;
        }
      }
      const double late_ms =
          std::chrono::duration<double, std::milli>(t1 - t0).count() -
          static_cast<double>(budget);
      lates.push_back(late_ms);
    }
    FinalizeResult(&pr, lates);
    std::fprintf(stderr,
                 "bench_timeout: wait budget=%dms n=%d late_ms min=%.3f "
                 "p50=%.3f p90=%.3f p99=%.3f max=%.3f early=%d handler_started=%d\n",
                 pr.budget_ms, pr.samples, pr.min_ms, pr.p50_ms, pr.p90_ms,
                 pr.p99_ms, pr.max_ms, pr.early, pr.handler_started);
    results->push_back(pr);
  }
  return true;
}

std::string BuildJson(const Options& opt, const BenchEnv& env,
                      bool high_res_applied,
                      const std::vector<PathResult>& results) {
  std::ostringstream out;
  out << '{';
  out << "\"tool\":\"bench_timeout\"";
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
      << "\"path\":" << JsonString(opt.path)
      << ",\"budgets_ms\":[";
  for (std::size_t i = 0; i < opt.budgets_ms.size(); ++i) {
    if (i != 0) out << ',';
    out << opt.budgets_ms[i];
  }
  out << ']'
      << ",\"rounds\":" << opt.rounds
      << ",\"warmup\":" << opt.warmup
      << ",\"payload_bytes\":" << kPayloadBytes
      << ",\"service\":" << JsonString(opt.service)
      << ",\"high_res_requested\":" << (opt.high_res ? "true" : "false")
      << ",\"high_res_applied\":" << (high_res_applied ? "true" : "false")
      << '}';
  out << ",\"results\":[";
  for (std::size_t i = 0; i < results.size(); ++i) {
    const PathResult& r = results[i];
    if (i != 0) out << ',';
    out << '{'
        << "\"path\":" << JsonString(r.path)
        << ",\"budget_ms\":" << r.budget_ms
        << ",\"samples\":" << r.samples
        << ",\"timeout\":" << r.timeout
        << ",\"other\":" << r.other
        << ",\"early\":" << r.early
        << ",\"handler_started\":" << r.handler_started
        << ",\"late_ms\":{"
        << "\"min\":" << JsonNumber(r.min_ms)
        << ",\"p50\":" << JsonNumber(r.p50_ms)
        << ",\"p90\":" << JsonNumber(r.p90_ms)
        << ",\"p99\":" << JsonNumber(r.p99_ms)
        << ",\"max\":" << JsonNumber(r.max_ms)
        << ",\"mean\":" << JsonNumber(r.mean_ms)
        << "}}";
  }
  out << ']';
  out << ",\"notes\":["
      << JsonString("late_ms = return_time - t0 - budget; t0 is before the API call so late_ms is conservative") << ','
      << JsonString("early counts samples returning before the budget elapsed; contract requires 0") << ','
      << JsonString("--high-res calls timeBeginPeriod(1) inside this process for comparison only; the library does not change timer resolution") << ','
      << JsonString("wait path on NNG rebuilds the request socket after each timeout, so late_ms also carries reconnect overhead")
      << ']';
  out << '}';
  return out.str();
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!ParseArgs(argc, argv, &opt)) return 2;

  bool high_res_applied = false;
#ifdef _WIN32
  if (opt.high_res) {
    if (timeBeginPeriod(1) != TIMERR_NOERROR) {
      std::fprintf(stderr, "bench_timeout: timeBeginPeriod(1) failed\n");
      return 2;
    }
    high_res_applied = true;
  }
#endif
  const auto end_high_res = [&]() {
#ifdef _WIN32
    if (high_res_applied) {
      timeEndPeriod(1);
      high_res_applied = false;
    }
#endif
  };

  firefly::RuntimeOptions runtime_options;
  runtime_options.domain =
      opt.domain.empty()
          ? ("firefly-bench-timeout-" + std::to_string(CurrentProcessId()))
          : opt.domain;
  runtime_options.drain_budget = 2000ms;
  auto runtime_result = firefly::Runtime::Create(runtime_options);
  if (!runtime_result) {
    std::fprintf(stderr, "bench_timeout: Runtime::Create failed: %s (%s)\n",
                 firefly::ErrorCodeToString(runtime_result.code),
                 runtime_result.message.c_str());
    end_high_res();
    return 3;
  }
  auto runtime = std::move(runtime_result.value);
  auto srv_node_result = runtime->CreateNode("bench_timeout_srv");
  auto cli_node_result = runtime->CreateNode("bench_timeout_cli");
  if (!srv_node_result || !cli_node_result) {
    const auto& bad = !srv_node_result ? srv_node_result : cli_node_result;
    std::fprintf(stderr, "bench_timeout: CreateNode failed: %s\n",
                 firefly::ErrorCodeToString(bad.code));
    runtime->Shutdown();
    end_high_res();
    return 3;
  }
  auto srv_node = std::move(srv_node_result.value);
  auto cli_node = std::move(cli_node_result.value);

  Gate gate;
  const auto handler = [&gate](const std::shared_ptr<const Request>& request)
      -> firefly::ServiceResult<Response> {
    const std::uint64_t seq = request->seq();
    {
      std::unique_lock<std::mutex> lock(gate.mu);
      if (seq > gate.entered_seq) gate.entered_seq = seq;
      gate.cv.notify_all();
      if (seq == gate.block_seq) {
        gate.cv.wait(lock, [&] { return gate.released_seq >= seq; });
      }
      if (seq > gate.finished_seq) gate.finished_seq = seq;
      gate.cv.notify_all();
    }
    auto response = std::make_shared<Response>();
    response->set_seq(request->seq());
    response->set_payload(request->payload());
    return {ErrorCode::kOk, response};
  };

  auto service_result = srv_node->CreateService<Request, Response>(
      opt.service, handler);
  if (!service_result) {
    std::fprintf(stderr, "bench_timeout: CreateService failed: %s (%s)\n",
                 firefly::ErrorCodeToString(service_result.code),
                 service_result.message.c_str());
    srv_node.reset();
    cli_node.reset();
    runtime->Shutdown();
    end_high_res();
    return 4;
  }
  auto service = service_result.value;
  auto client_result =
      cli_node->CreateClient<Request, Response>(opt.service);
  if (!client_result) {
    std::fprintf(stderr, "bench_timeout: CreateClient failed: %s (%s)\n",
                 firefly::ErrorCodeToString(client_result.code),
                 client_result.message.c_str());
    service->Shutdown();
    service.reset();
    srv_node.reset();
    cli_node.reset();
    runtime->Shutdown();
    end_high_res();
    return 4;
  }
  auto client = client_result.value;

  std::vector<PathResult> results;
  std::string error;
  int exit_code = 0;
  if (!client->WaitForService(15000ms)) {
    error = "service did not become ready";
    exit_code = 4;
  }
  std::uint64_t seq_counter = 0;
  if (exit_code == 0 && !Warmup(opt, *client, gate, &seq_counter, &error)) {
    exit_code = 5;
  }
  if (exit_code == 0 && (opt.path == "both" || opt.path == "queue")) {
    if (!RunQueuePath(opt, *client, gate, &seq_counter, &results, &error)) {
      exit_code = 5;
    }
  }
  if (exit_code == 0 && (opt.path == "both" || opt.path == "wait")) {
    if (!RunWaitPath(opt, *client, gate, &seq_counter, &results, &error)) {
      exit_code = 5;
    }
  }
  if (exit_code != 0) {
    std::fprintf(stderr, "bench_timeout: %s\n", error.c_str());
  }

  const BenchEnv env = firefly::bench::CollectEnv(FIREFLY_WITH_NNG ? "nng"
                                                                  : "memory");
  const std::string json = BuildJson(opt, env, high_res_applied, results);

  ReleaseAll(gate);
  client->Shutdown();
  service->Shutdown();
  client.reset();
  service.reset();
  cli_node.reset();
  srv_node.reset();
  runtime->Shutdown();
  runtime.reset();
  end_high_res();

  if (exit_code != 0) return exit_code;
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "bench_timeout: cannot write %s\n", opt.json.c_str());
    return 6;
  }
  return 0;
}
