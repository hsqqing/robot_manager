#ifndef ROBOT_ADAPTERS_EFORT_EFORT_MODEL_H_
#define ROBOT_ADAPTERS_EFORT_EFORT_MODEL_H_

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>

namespace robot {

inline constexpr std::size_t kEfortAxisCount = 6;
// 数字 I/O 的 SDK 索引为 0～175，实际可用的端子取决于柜内模块和 I/O 映射。
inline constexpr std::uint32_t kEfortDigitalIoCount = 176;
// ER 系列操作手册 §5.5.5 给出的 T1 全局速度倍率上限，单位为百分比。
inline constexpr int kEfortT1MaxSpeedPercent = 20;

// 配置校验与连接握手共用这一规则，例如 ER7-900 和 EFORT_ER7_900 匹配同一型号。
inline std::string EfortModelIdentifier(const std::string& name) {
  std::string id;
  for (const char c : name) {
    const auto ch = static_cast<unsigned char>(c);
    if (std::isalnum(ch)) id.push_back(static_cast<char>(std::toupper(ch)));
  }
  if (id.rfind("EFORT", 0) == 0) id.erase(0, 5);
  return id;
}

}  // namespace robot

#endif  // ROBOT_ADAPTERS_EFORT_EFORT_MODEL_H_
