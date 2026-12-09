#include "bench_support.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

#include <google/protobuf/stubs/common.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <winternl.h>
#else
#include <dirent.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#endif

#if FIREFLY_WITH_NNG
#include <nng/nng.h>
#endif

namespace firefly {
namespace bench {
namespace {

std::string TrimRight(std::string s) {
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\0' || s.back() == '\t')) {
    s.pop_back();
  }
  return s;
}

std::string CpuBrand() {
#if defined(_MSC_VER)
  int regs[4] = {0, 0, 0, 0};
  __cpuid(regs, static_cast<int>(0x80000000));
  if (static_cast<unsigned>(regs[0]) < 0x80000004u) return std::string();
  char brand[49] = {0};
  for (int i = 0; i < 3; ++i) {
    __cpuid(regs, static_cast<int>(0x80000002 + i));
    std::memcpy(brand + i * 16, regs, 16);
  }
  return TrimRight(std::string(brand));
#elif defined(__x86_64__) || defined(__i386__)
  if (__get_cpuid_max(0x80000000, nullptr) < 0x80000004u) return std::string();
  unsigned int regs[4];
  char brand[49] = {0};
  for (int i = 0; i < 3; ++i) {
    __cpuid(0x80000002 + i, regs[0], regs[1], regs[2], regs[3]);
    std::memcpy(brand + i * 16, regs, 16);
  }
  return TrimRight(std::string(brand));
#else
  return std::string();
#endif
}

std::string ArchName() {
#if defined(_M_X64) || defined(__x86_64__)
  return "x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
  return "arm64";
#elif defined(_M_IX86) || defined(__i386__)
  return "x86";
#else
  return "unknown";
#endif
}

std::string CompilerName() {
#if defined(_MSC_VER)
  std::ostringstream out;
  out << "MSVC " << _MSC_FULL_VER;
  return out.str();
#elif defined(__clang__)
  std::ostringstream out;
  out << "clang " << __clang_major__ << '.' << __clang_minor__ << '.'
      << __clang_patchlevel__;
  return out.str();
#elif defined(__GNUC__)
  std::ostringstream out;
  out << "gcc " << __GNUC__ << '.' << __GNUC_MINOR__ << '.' << __GNUC_PATCHLEVEL__;
  return out.str();
#else
  return "unknown";
#endif
}

#if defined(_WIN32)
std::string WindowsVersion() {
  const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) return "Windows";
  using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
  const auto fn = reinterpret_cast<RtlGetVersionFn>(
      GetProcAddress(ntdll, "RtlGetVersion"));
  if (fn == nullptr) return "Windows";
  RTL_OSVERSIONINFOW info{};
  info.dwOSVersionInfoSize = sizeof(info);
  if (fn(&info) != 0) return "Windows";
  std::ostringstream out;
  out << "Windows " << info.dwMajorVersion << '.' << info.dwMinorVersion << '.'
      << info.dwBuildNumber;
  return out.str();
}

unsigned ProcessThreadCount() {
  const DWORD pid = GetCurrentProcessId();
  const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  unsigned count = 0;
  if (Thread32First(snap, &entry)) {
    do {
      if (entry.th32OwnerProcessID == pid) ++count;
    } while (Thread32Next(snap, &entry));
  }
  CloseHandle(snap);
  return count;
}
#else
std::string ReadFirstLine(const char* path) {
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  return line;
}

bool ReadStatusField(const char* name, std::uint64_t* out) {
  std::ifstream in("/proc/self/status");
  std::string line;
  const std::string key(name);
  while (std::getline(in, line)) {
    if (line.compare(0, key.size(), key) != 0) continue;
    std::istringstream rest(line.substr(key.size()));
    std::uint64_t value = 0;
    rest >> value;
    *out = value;
    return true;
  }
  return false;
}

std::string PosixOsName() {
  std::ifstream in("/etc/os-release");
  std::string line;
  while (std::getline(in, line)) {
    if (line.compare(0, 11, "PRETTY_NAME") != 0) continue;
    const auto eq = line.find('=');
    if (eq == std::string::npos) break;
    std::string value = line.substr(eq + 1);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
      value = value.substr(1, value.size() - 2);
    }
    return value;
  }
  const std::string kernel = ReadFirstLine("/proc/sys/kernel/osrelease");
  return kernel.empty() ? "POSIX" : ("Linux " + kernel);
}
#endif

}  // namespace

BenchEnv CollectEnv(const std::string& backend) {
  BenchEnv env;
  env.backend = backend;
  env.build_type =
#ifdef FIREFLY_BENCH_BUILD_TYPE
      FIREFLY_BENCH_BUILD_TYPE;
#else
      "unknown";
#endif
  env.commit =
#ifdef FIREFLY_BENCH_COMMIT
      FIREFLY_BENCH_COMMIT;
#else
      "unknown";
#endif
  env.firefly_version =
#ifdef FIREFLY_BENCH_VERSION
      FIREFLY_BENCH_VERSION;
#else
      "unknown";
#endif
  env.compiler = CompilerName();
  env.arch = ArchName();
  env.cpu = CpuBrand();
  env.cores = std::thread::hardware_concurrency();
#if defined(_WIN32)
  env.os = WindowsVersion();
#else
  env.os = PosixOsName();
#endif
  {
    constexpr int kVersion = GOOGLE_PROTOBUF_VERSION;
    std::ostringstream out;
    out << (kVersion / 1000000) << '.' << (kVersion / 1000 % 1000) << '.'
        << (kVersion % 1000);
    env.protobuf_version = out.str();
  }
#if FIREFLY_WITH_NNG
  env.nng_version = nng_version();
#endif
  return env;
}

std::uint64_t SteadyNowNs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

std::string JsonString(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 2);
  out.push_back('"');
  for (const char c : value) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x",
                        static_cast<unsigned>(static_cast<unsigned char>(c)));
          out += buf;
        } else {
          out.push_back(c);
        }
    }
  }
  out.push_back('"');
  return out;
}

std::string JsonNumber(double value) {
  if (!std::isfinite(value)) return "null";
  std::ostringstream out;
  out << value;
  return out.str();
}

double Percentile(std::vector<double> samples, double p) {
  if (samples.empty()) return 0.0;
  std::sort(samples.begin(), samples.end());
  const double clamped = std::min(1.0, std::max(0.0, p));
  const double pos = clamped * static_cast<double>(samples.size() - 1);
  const std::size_t low = static_cast<std::size_t>(pos);
  const std::size_t high = std::min(samples.size() - 1, low + 1);
  const double frac = pos - static_cast<double>(low);
  return samples[low] * (1.0 - frac) + samples[high] * frac;
}

ResourceSample SampleResources() {
  ResourceSample sample;
#if defined(_WIN32)
  FILETIME created{}, exited{}, kernel{}, user{};
  if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
    const auto to_seconds = [](const FILETIME& ft) {
      const std::uint64_t ticks =
          (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) |
          ft.dwLowDateTime;
      return static_cast<double>(ticks) * 1e-7;  // 100ns
    };
    sample.cpu_seconds = to_seconds(kernel) + to_seconds(user);
    sample.valid = true;
  }
  PROCESS_MEMORY_COUNTERS_EX counters{};
  if (GetProcessMemoryInfo(
          GetCurrentProcess(),
          reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
          sizeof(counters))) {
    sample.rss_bytes = counters.WorkingSetSize;
    sample.valid = true;
  }
  DWORD handles = 0;
  if (GetProcessHandleCount(GetCurrentProcess(), &handles)) {
    sample.handles = handles;
  }
  sample.threads = ProcessThreadCount();
#else
  // utime/stime 在 /proc/self/stat 的第 14/15 个字段（1 基），单位是时钟滴答。
  {
    std::ifstream in("/proc/self/stat");
    std::string line;
    if (std::getline(in, line)) {
      // 进程名可能含空格，从最后一个 ')' 之后开始切分。
      const auto close = line.rfind(')');
      if (close != std::string::npos) {
        std::istringstream rest(line.substr(close + 2));
        std::string field;
        std::uint64_t utime = 0;
        std::uint64_t stime = 0;
        for (int index = 3; index <= 15 && (rest >> field); ++index) {
          if (index == 14) utime = std::strtoull(field.c_str(), nullptr, 10);
          if (index == 15) stime = std::strtoull(field.c_str(), nullptr, 10);
        }
        const long ticks = sysconf(_SC_CLK_TCK);
        if (ticks > 0) {
          sample.cpu_seconds =
              static_cast<double>(utime + stime) / static_cast<double>(ticks);
          sample.valid = true;
        }
      }
    }
  }
  {
    std::uint64_t rss_kb = 0;
    if (ReadStatusField("VmRSS:", &rss_kb)) {
      sample.rss_bytes = rss_kb * 1024;
    } else {
      std::ifstream in("/proc/self/statm");
      std::uint64_t size = 0;
      std::uint64_t resident = 0;
      if (in >> size >> resident) {
        sample.rss_bytes = resident * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
      }
    }
  }
  {
    std::uint64_t threads = 0;
    if (ReadStatusField("Threads:", &threads)) {
      sample.threads = static_cast<unsigned>(threads);
    }
  }
  {
    DIR* dir = opendir("/proc/self/fd");
    if (dir != nullptr) {
      std::uint64_t fds = 0;
      while (dirent* entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        ++fds;
      }
      closedir(dir);
      sample.handles = fds;
    }
  }
#endif
  return sample;
}

bool WriteJson(const std::string& path, const std::string& json) {
  if (path.empty()) {
    std::fputs(json.c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    return true;
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out << json << '\n';
  return static_cast<bool>(out);
}

}  // namespace bench
}  // namespace firefly
