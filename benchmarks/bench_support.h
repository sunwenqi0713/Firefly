#ifndef FIREFLY_BENCH_SUPPORT_H_
#define FIREFLY_BENCH_SUPPORT_H_

// 基准工具的公共支撑：环境元数据、JSON 输出、分位统计与资源采样。
// 只依赖标准库 + 平台 API；NNG 版本字符串按 FIREFLY_WITH_NNG 条件编译。
//
// 设计取舍：
//   - 不引入第三方 JSON 库。结果结构固定且字段少，手写输出比多一个依赖划算，
//     而且 CI smoke 只需要"能被 json.load 解析"这一条。
//   - 环境信息在编译期与运行期各取一半：commit/构建类型来自 CMake 注入，
//     OS/CPU/依赖版本在运行时读取，避免报告里出现"和二进制不符"的构建信息。

#include <cstdint>
#include <string>
#include <vector>

namespace firefly {
namespace bench {

struct BenchEnv {
  std::string backend;           // "nng" / "memory"
  std::string build_type;        // CMake 注入：Debug / Release / ...
  std::string compiler;          // 编译器与版本（编译期）
  std::string os;                // 运行期
  std::string arch;              // "x64" / "arm64" / ...
  std::string cpu;               // CPU 品牌串（取不到时为空）
  unsigned cores = 0;            // 逻辑核数
  std::string commit;            // CMake 注入的 git 提交号
  std::string firefly_version;   // CMake 注入的项目版本
  std::string protobuf_version;  // 编译期宏换算
  std::string nng_version;       // 运行期 nng_version()，无 NNG 时为空
};

BenchEnv CollectEnv(const std::string& backend);

// 单调时钟纳秒。跨进程同机可比，跨机不可比。
std::uint64_t SteadyNowNs();

// JSON 片段：字符串转义 / 数值格式化（nan、inf 输出 null）。
std::string JsonString(const std::string& value);
std::string JsonNumber(double value);

// 分位：p ∈ [0,1]。内部复制排序，空样本返回 0。
double Percentile(std::vector<double> samples, double p);

// 进程资源快照。字段取不到时保持 0 且 valid=false。
struct ResourceSample {
  double cpu_seconds = 0.0;      // 进程累计 CPU 时间（user + kernel）
  std::uint64_t rss_bytes = 0;   // 常驻内存
  unsigned threads = 0;          // 线程数
  std::uint64_t handles = 0;     // 句柄数（Windows）/ 打开的 fd 数（POSIX）
  bool valid = false;
};

ResourceSample SampleResources();

// 把一行 JSON 写到 path；path 为空时写 stdout。失败返回 false。
bool WriteJson(const std::string& path, const std::string& json);

}  // namespace bench
}  // namespace firefly

#endif  // FIREFLY_BENCH_SUPPORT_H_
