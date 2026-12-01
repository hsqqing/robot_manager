#pragma once
#include "graph/model/parameter.h"
#include "robot_client/robot_client.h"

#include <cmath>
#include <stdexcept>

namespace hf_nodes {
using graph::ParameterMap;
using graph::ParameterValue;
inline const ParameterValue& Required(const ParameterMap& p,
                                      const std::string&  key)
{
  auto it = p.find(key);
  if (it == p.end())
    throw std::invalid_argument("missing parameter: " + key);
  return it->second;
}
template <typename T>
T Get(const ParameterMap& p, const std::string& key)
{
  const auto* v = Required(p, key).GetIf<T>();
  if (!v)
    throw std::invalid_argument("invalid type: " + key);
  return *v;
}
inline int
Integer(const ParameterMap& p, const std::string& key, int min, int max)
{
  auto n = Get<std::int64_t>(p, key);
  if (n < min || n > max)
    throw std::invalid_argument("out of range: " + key);
  return n;
}
inline double Number(const ParameterValue& p)
{
  double v;
  if (auto* d = p.GetIf<double>())
    v = *d;
  else if (auto* i = p.GetIf<std::int64_t>())
    v = *i;
  else
    throw std::invalid_argument("expected number");
  if (!std::isfinite(v))
    throw std::invalid_argument("expected finite number");
  return v;
}
inline robot::v1::CartesianPose Cartesian(const ParameterMap& p, const char* key)
{
  const auto a = Get<graph::ParameterArray>(p, key);
  if (a.size() != 6)
    throw std::invalid_argument("Cartesian target must have 6 values");
  robot::v1::CartesianPose pose;
  pose.set_x_mm(Number(a[0]));
  pose.set_y_mm(Number(a[1]));
  pose.set_z_mm(Number(a[2]));
  pose.set_a_deg(Number(a[3]));
  pose.set_b_deg(Number(a[4]));
  pose.set_c_deg(Number(a[5]));
  return pose;
}
}  // namespace hf_nodes
