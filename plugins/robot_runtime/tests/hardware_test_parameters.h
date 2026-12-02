#pragma once

#include <cmath>
#include <istream>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace hardware_test {

inline std::string Field(std::istream& input, std::ostream& output,
                         const char* prompt) {
  output << prompt << " > " << std::flush;
  std::string line;
  std::getline(input, line);
  const auto first = line.find_first_not_of(" \t\r");
  if (!input || first == std::string::npos)
    throw std::invalid_argument("已取消本次输入");
  return line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
}

inline int Integer(std::istream& input, std::ostream& output,
                   const char* prompt, int min, int max) {
  std::istringstream text(Field(input, output, prompt));
  int value;
  if (!(text >> value) || !(text >> std::ws).eof() || value < min || value > max)
    throw std::invalid_argument("需要范围内的整数，本次命令已取消");
  return value;
}

inline nlohmann::json Point(std::istream& input, std::ostream& output,
                            const char* prompt) {
  std::istringstream text(Field(input, output, prompt));
  auto point = nlohmann::json::array();
  for (int axis = 0; axis < 6; ++axis) {
    double value;
    if (!(text >> value) || !std::isfinite(value))
      throw std::invalid_argument("需要六个空格分隔的有限数值，本次命令已取消");
    point.push_back(value);
  }
  if (!(text >> std::ws).eof())
    throw std::invalid_argument("每个点只能有六个数值，本次命令已取消");
  return point;
}

}  // namespace hardware_test

inline bool ReadHardwareParameters(const std::string& name, std::istream& input,
                                   std::ostream& output, nlohmann::json& params) {
  using hardware_test::Field;
  using hardware_test::Integer;
  using hardware_test::Point;
  params = nlohmann::json::object();
  const bool motion = name == "move_j" || name == "move_l" || name == "move_c";
  if (motion) {
    params["tool"] = Field(input, output, "示教时的工具名");
    params["work_object"] = Field(input, output, "示教时的工件名");
    if (name == "move_c")
      params["via"] = Point(input, output, "工件系途经点 X Y Z (mm) A B C (°)");
    if (name == "move_j") {
      params["target"] = Point(input, output, "目标点 J1 J2 J3 J4 J5 J6 绝对角度 (°)");
      params["profile"]["speed_percent"] = Integer(input, output, "核准关节速度 (%)", 1, 100);
    } else {
      params["target"] = Point(input, output, "工件系终点 X Y Z (mm) A B C (°)");
      params["profile"]["speed_mm_per_second"] = Integer(input, output, "核准线速度 (mm/s)", 1, 10000);
    }
  } else if (name == "set_speed") {
    params["ratio"] = Integer(input, output, "核准全局速度倍率 (%)", 1, 100);
  } else if (name == "io_read" || name == "io_write" || name == "wait_di") {
    if (name == "io_read") {
      const auto kind = Field(input, output, "输入 di 或 do");
      if (kind != "di" && kind != "do") throw std::invalid_argument("需要 di 或 do");
      params["kind"] = kind;
    }
    params["channel"] = Integer(input, output, "现场接线表中的服务通道号", 0, 65535);
    if (name != "io_read")
      params["value"] = Integer(input, output, "目标电平 (0 或 1)", 0, 1) == 1;
    if (name == "wait_di")
      params["timeout_ms"] = Integer(input, output, "等待时间 (ms)", 1, 3600000);
  } else if (name == "run_program") {
    params["name"] = Field(input, output, "控制柜上经批准的程序文件名");
  } else if (name == "read_state") {
    params["samples"] = 1;
  } else if (name == "stop") {
    params["mode"] = 0;  // Graph's controlled stop.
  }
  if (motion || name == "run_program" || name == "io_write") {
    output << name << ' ' << params.dump() << '\n'
           << "核对后输入 send 执行，其他输入取消 > " << std::flush;
    std::string response;
    return std::getline(input, response) && response == "send";
  }
  return true;
}
