// 3.1 RPC 基准：串行单调用、多 Client 并发、服务重启后的恢复。
//
// 口径：
//   - 每个 Client 是一个独立 Node：Core 对同一 Node 的同名 Client 查重，
//     并发必须靠多个 Client 实例，这也更接近"多调用方"的真实形态。
//   - 只统计 SendRequest 的本轮结果：ok / timeout / 其它错误分开计数，
//     延迟只取成功样本（失败样本的耗时没有意义）。
//   - --restart 会在中途删除并重建 Service，客户端下一次调用应当自动恢复；
//     重启前后的失败都计入结果，报告里用 params.restart 标注。
//
// 服务端 handler 原样回显 seq 与 payload：空响应会低估序列化与拷贝成本。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <numeric>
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
using firefly::bench::EchoRequest;
using firefly::bench::EchoResponse;
using firefly::bench::JsonNumber;
using firefly::bench::JsonString;
using firefly::bench::Percentile;
using firefly::bench::ResourceSample;
using firefly::bench::SampleResources;
using firefly::bench::SteadyNowNs;

constexpr int kWarmupCalls = 20;

struct Options {
  std::string mode = "inproc";
  std::string role = "all";  // cross 模式下为 service / client
  double serve = 120.0;      // cross 模式下 service 角色的存活时长（秒）
  int clients = 1;
  int calls = 1000;       // 每个 Client 的调用次数
  int size = 64;
  int timeout_ms = 2000;
  bool restart = false;
  std::string service = "bench/echo";
  std::string json;
};

void PrintUsage() {
  std::fprintf(stderr,
               "usage: firefly_bench_rpc [options]\n"
               "  --mode inproc|cross      cross 需要另一进程配合（--role service|client）\n"
               "  --role service|client    cross 模式下的本进程角色\n"
               "  --serve SEC              service 角色的存活时长（默认 120）\n"
               "  --clients N      concurrent clients, one Node each (default 1)\n"
               "  --calls N        calls per client (default 1000)\n"
               "  --size N         request/response payload bytes (default 64)\n"
               "  --timeout-ms N   per-call budget (default 2000)\n"
               "  --restart        delete and recreate the Service mid-run\n"
               "  --service NAME   service name\n"
               "  --json PATH      write the result JSON to PATH\n");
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
    } else if (arg == "--serve") {
      const char* v = next("--serve");
      if (v == nullptr) return false;
      opt->serve = std::atof(v);
    } else if (arg == "--clients") {
      const char* v = next("--clients");
      if (v == nullptr) return false;
      opt->clients = std::atoi(v);
    } else if (arg == "--calls") {
      const char* v = next("--calls");
      if (v == nullptr) return false;
      opt->calls = std::atoi(v);
    } else if (arg == "--size") {
      const char* v = next("--size");
      if (v == nullptr) return false;
      opt->size = std::atoi(v);
    } else if (arg == "--timeout-ms") {
      const char* v = next("--timeout-ms");
      if (v == nullptr) return false;
      opt->timeout_ms = std::atoi(v);
    } else if (arg == "--service") {
      const char* v = next("--service");
      if (v == nullptr) return false;
      opt->service = v;
    } else if (arg == "--json") {
      const char* v = next("--json");
      if (v == nullptr) return false;
      opt->json = v;
    } else if (arg == "--restart") {
      opt->restart = true;
    } else {
      std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
      PrintUsage();
      return false;
    }
  }
  if (opt->clients < 1 || opt->calls < 1 || opt->size < 0 ||
      opt->timeout_ms <= 0) {
    std::fprintf(stderr, "invalid numeric option\n");
    return false;
  }
  return true;
}

struct ClientResult {
  std::uint64_t ok = 0;
  std::uint64_t timeout = 0;
  std::uint64_t error = 0;
  std::uint64_t seq = 0;
  std::vector<double> latency_us;
};

struct ClientHandles {
  std::unique_ptr<firefly::Node> node;
  std::shared_ptr<firefly::Client<EchoRequest, EchoResponse>> client;
};

// 一轮压测：每个 Client 一个线程，串行调用。
void RunRound(const std::vector<ClientHandles>& handles,
              const std::string& payload, int calls_per_client,
              int timeout_ms, ClientResult* results) {
  std::vector<std::thread> threads;
  threads.reserve(handles.size());
  for (std::size_t index = 0; index < handles.size(); ++index) {
    threads.emplace_back([&, index]() {
      ClientResult& result = results[index];
      result.latency_us.reserve(static_cast<std::size_t>(calls_per_client));
      const auto timeout = std::chrono::milliseconds(timeout_ms);
      for (int n = 0; n < calls_per_client; ++n) {
        EchoRequest request;
        request.set_seq(++result.seq);
        request.set_payload(payload);
        request.set_sent_ns(SteadyNowNs());
        const auto call_start = std::chrono::steady_clock::now();
        auto response = handles[index].client->SendRequest(request, timeout);
        const auto call_end = std::chrono::steady_clock::now();
        if (!response) {
          if (response.code == firefly::ErrorCode::kTimeout) {
            ++result.timeout;
          } else {
            ++result.error;
          }
          continue;
        }
        ++result.ok;
        result.latency_us.push_back(
            std::chrono::duration<double, std::micro>(call_end - call_start)
                .count());
      }
    });
  }
  for (auto& thread : threads) thread.join();
}

std::string BuildJson(const Options& opt, const BenchEnv& env,
                      const ResourceSample& before, const ResourceSample& after,
                      double elapsed_s, const std::vector<ClientResult>& results,
                      bool restart_performed) {
  std::uint64_t ok = 0;
  std::uint64_t timeout = 0;
  std::uint64_t error = 0;
  std::vector<double> latency;
  for (const auto& result : results) {
    ok += result.ok;
    timeout += result.timeout;
    error += result.error;
    latency.insert(latency.end(), result.latency_us.begin(),
                   result.latency_us.end());
  }
  const double mean =
      latency.empty() ? 0.0
                      : std::accumulate(latency.begin(), latency.end(), 0.0) /
                            static_cast<double>(latency.size());

  std::ostringstream out;
  out << '{';
  out << "\"tool\":\"bench_rpc\"";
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
      << ",\"clients\":" << opt.clients
      << ",\"calls_per_client\":" << opt.calls
      << ",\"size\":" << opt.size
      << ",\"timeout_ms\":" << opt.timeout_ms
      << ",\"restart\":" << (opt.restart ? "true" : "false")
      << ",\"service\":" << JsonString(opt.service)
      << '}';
  out << ",\"result\":{"
      << "\"calls\":" << (ok + timeout + error)
      << ",\"ok\":" << ok
      << ",\"timeout\":" << timeout
      << ",\"error\":" << error
      << ",\"success_rate\":" << JsonNumber(ok + timeout + error == 0
                                                ? 0.0
                                                : static_cast<double>(ok) /
                                                      static_cast<double>(ok + timeout + error))
      << ",\"elapsed_s\":" << JsonNumber(elapsed_s)
      << ",\"qps\":" << JsonNumber(elapsed_s > 0 ? static_cast<double>(ok) / elapsed_s : 0.0)
      << ",\"restart_performed\":" << (restart_performed ? "true" : "false")
      << ",\"latency_us\":{"
      << "\"samples\":" << latency.size()
      << ",\"mean\":" << JsonNumber(mean)
      << ",\"p50\":" << JsonNumber(Percentile(latency, 0.50))
      << ",\"p95\":" << JsonNumber(Percentile(latency, 0.95))
      << ",\"p99\":" << JsonNumber(Percentile(latency, 0.99))
      << ",\"max\":" << JsonNumber(latency.empty() ? 0.0 : *std::max_element(latency.begin(), latency.end()))
      << '}';
  out << '}';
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
  out << ",\"notes\":["
      << JsonString("latency covers successful calls only and is same-host")
      << ']';
  out << '}';
  return out.str();
}

// ---------------- 跨进程模式 ----------------
// service 与 client 分属两个进程，靠发现中心配对；驱动脚本先起 service、
// 等它就绪，再起 client 采集，结束后终止 service。
constexpr char kServiceReady[] = "BENCH_SERVICE_READY";

int RunCrossService(const Options& opt) {
  if (!firefly::Init("firefly_bench_rpc_srv")) {
    std::fprintf(stderr, "firefly::Init failed\n");
    return 3;
  }
  auto node = firefly::CreateNode("cross_rpc_srv");
  if (!node) {
    std::fprintf(stderr, "CreateNode(cross_rpc_srv) failed\n");
    return 3;
  }
  const auto handler = [](const std::shared_ptr<const EchoRequest>& request)
      -> firefly::ServiceResult<EchoResponse> {
    auto response = std::make_shared<EchoResponse>();
    response->set_seq(request->seq());
    response->set_payload(request->payload());
    return {firefly::ErrorCode::kOk, response};
  };
  auto service = node.value->CreateService<EchoRequest, EchoResponse>(
      opt.service, handler);
  if (!service) {
    std::fprintf(stderr, "CreateService(%s) failed\n", opt.service.c_str());
    return 4;
  }
  std::fprintf(stderr, "%s\n", kServiceReady);
  std::fflush(stderr);
  std::this_thread::sleep_for(
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
          std::chrono::duration<double>(opt.serve)));
  return 0;
}

int RunCrossClient(const Options& opt) {
  if (!firefly::Init("firefly_bench_rpc_cli")) {
    std::fprintf(stderr, "firefly::Init failed\n");
    return 3;
  }
  std::vector<ClientHandles> handles;
  handles.reserve(static_cast<std::size_t>(opt.clients));
  for (int i = 0; i < opt.clients; ++i) {
    ClientHandles entry;
    entry.node = firefly::CreateNode("cross_rpc_cli_" + std::to_string(i)).value;
    if (!entry.node) {
      std::fprintf(stderr, "CreateNode(cross_rpc_cli_%d) failed\n", i);
      return 5;
    }
    auto client = entry.node->CreateClient<EchoRequest, EchoResponse>(
        opt.service);
    if (!client) {
      std::fprintf(stderr, "CreateClient(%s) failed\n", opt.service.c_str());
      return 5;
    }
    entry.client = client.value;
    handles.push_back(std::move(entry));
  }
  const auto wait_budget = std::chrono::milliseconds(opt.timeout_ms);
  for (const auto& entry : handles) {
    // 跨进程启动有先后，服务端注册可能晚于客户端创建：给 15 秒窗口。
    if (!entry.client->WaitForService(std::max(wait_budget, std::chrono::milliseconds(15000)))) {
      std::fprintf(stderr, "service '%s' did not become ready\n",
                   opt.service.c_str());
      return 6;
    }
  }
  const std::string payload(static_cast<std::size_t>(opt.size), 'x');
  {
    std::vector<ClientResult> warm(handles.size());
    RunRound(handles, payload, kWarmupCalls, opt.timeout_ms, warm.data());
  }
  const ResourceSample before = SampleResources();
  std::vector<ClientResult> results(handles.size());
  const auto total_start = std::chrono::steady_clock::now();
  RunRound(handles, payload, opt.calls, opt.timeout_ms, results.data());
  const double elapsed_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                    total_start)
          .count();
  const ResourceSample after = SampleResources();
  const BenchEnv env = firefly::bench::CollectEnv(FIREFLY_WITH_NNG ? "nng"
                                                                  : "memory");
  const std::string json = BuildJson(opt, env, before, after, elapsed_s,
                                     results, false);
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "cannot write %s\n", opt.json.c_str());
    firefly::Clear();
    return 8;
  }
  firefly::Clear();
  return 0;
}

int RunCross(const Options& opt) {
  if (opt.role == "service") return RunCrossService(opt);
  if (opt.role == "client") return RunCrossClient(opt);
  std::fprintf(stderr, "cross mode needs --role service|client\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!ParseArgs(argc, argv, &opt)) return 2;
  if (opt.mode == "cross") return RunCross(opt);
  if (opt.mode != "inproc") {
    std::fprintf(stderr, "bench_rpc: unknown mode '%s' (inproc|cross)\n",
                 opt.mode.c_str());
    return 2;
  }

  if (!firefly::Init("firefly_bench_rpc")) {
    std::fprintf(stderr, "firefly::Init failed\n");
    return 3;
  }

  auto server_node = firefly::CreateNode("bench_rpc_srv");
  if (!server_node) {
    std::fprintf(stderr, "CreateNode(bench_rpc_srv) failed: %s\n",
                 server_node.message.c_str());
    return 3;
  }

  const std::string payload(static_cast<std::size_t>(opt.size), 'x');
  const auto handler = [](const std::shared_ptr<const EchoRequest>& request)
      -> firefly::ServiceResult<EchoResponse> {
    auto response = std::make_shared<EchoResponse>();
    response->set_seq(request->seq());
    response->set_payload(request->payload());
    return {firefly::ErrorCode::kOk, response};
  };

  auto service =
      server_node.value->CreateService<EchoRequest, EchoResponse>(opt.service,
                                                                  handler);
  if (!service) {
    std::fprintf(stderr, "CreateService(%s) failed: %s\n", opt.service.c_str(),
                 service.message.c_str());
    return 4;
  }

  std::vector<ClientHandles> handles;
  handles.reserve(static_cast<std::size_t>(opt.clients));
  for (int i = 0; i < opt.clients; ++i) {
    ClientHandles entry;
    entry.node = firefly::CreateNode("bench_rpc_cli_" + std::to_string(i)).value;
    if (!entry.node) {
      std::fprintf(stderr, "CreateNode(bench_rpc_cli_%d) failed\n", i);
      return 5;
    }
    auto client =
        entry.node->CreateClient<EchoRequest, EchoResponse>(opt.service);
    if (!client) {
      std::fprintf(stderr, "CreateClient(%s) failed: %s\n", opt.service.c_str(),
                   client.message.c_str());
      return 5;
    }
    entry.client = client.value;
    handles.push_back(std::move(entry));
  }

  const auto wait_budget = std::chrono::milliseconds(opt.timeout_ms);
  for (const auto& entry : handles) {
    if (!entry.client->WaitForService(wait_budget)) {
      std::fprintf(stderr, "service '%s' did not become ready\n",
                   opt.service.c_str());
      return 6;
    }
  }

  // 预热：把发现、建连与首次序列化的固定成本挪出采样区间。
  {
    std::vector<ClientResult> warm(handles.size());
    RunRound(handles, payload, kWarmupCalls, opt.timeout_ms, warm.data());
  }

  const ResourceSample before = SampleResources();
  std::vector<ClientResult> results(handles.size());
  bool restart_performed = false;
  const auto total_start = std::chrono::steady_clock::now();
  if (opt.restart) {
    // 前半正常跑；然后删服务、重建，再跑后半。恢复失败的样本会落在
    // timeout/error 里，正好是这条场景要暴露的东西。
    const int first = opt.calls / 2;
    const int second = opt.calls - first;
    std::vector<ClientResult> first_half(handles.size());
    RunRound(handles, payload, first, opt.timeout_ms, first_half.data());
    server_node.value->DeleteService(opt.service);
    std::this_thread::sleep_for(300ms);
    service =
        server_node.value->CreateService<EchoRequest, EchoResponse>(opt.service,
                                                                    handler);
    if (!service) {
      std::fprintf(stderr, "recreating service '%s' failed: %s\n",
                   opt.service.c_str(), service.message.c_str());
      return 7;
    }
    restart_performed = true;
    for (const auto& entry : handles) {
      entry.client->WaitForService(wait_budget);
    }
    std::vector<ClientResult> second_half(handles.size());
    RunRound(handles, payload, second, opt.timeout_ms, second_half.data());
    for (std::size_t i = 0; i < results.size(); ++i) {
      results[i].ok = first_half[i].ok + second_half[i].ok;
      results[i].timeout = first_half[i].timeout + second_half[i].timeout;
      results[i].error = first_half[i].error + second_half[i].error;
      results[i].latency_us = first_half[i].latency_us;
      results[i].latency_us.insert(results[i].latency_us.end(),
                                   second_half[i].latency_us.begin(),
                                   second_half[i].latency_us.end());
    }
  } else {
    RunRound(handles, payload, opt.calls, opt.timeout_ms, results.data());
  }
  // 计时覆盖整个窗口（含 restart 期间的停顿），qps 才可比。
  const double elapsed_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                    total_start)
          .count();

  const ResourceSample after = SampleResources();
  const BenchEnv env = firefly::bench::CollectEnv(
      FIREFLY_WITH_NNG ? "nng" : "memory");
  const std::string json = BuildJson(opt, env, before, after, elapsed_s, results,
                                     restart_performed);
  if (!firefly::bench::WriteJson(opt.json, json)) {
    std::fprintf(stderr, "cannot write %s\n", opt.json.c_str());
    firefly::Clear();
    return 8;
  }

  firefly::Clear();
  return 0;
}
