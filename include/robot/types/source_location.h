#ifndef ROBOT_TYPES_SOURCE_LOCATION_H_
#define ROBOT_TYPES_SOURCE_LOCATION_H_

#include <ostream>

namespace robot {

struct SourceLocation {
  const char* file = "";
  int line = 0;

  // GCC and Clang evaluate these default arguments at the caller in C++17.
  static constexpr SourceLocation Current(const char* file = __builtin_FILE(),
                                          int line = __builtin_LINE()) {
    return {file, line};
  }
};

inline std::ostream& operator<<(std::ostream& out, SourceLocation location) {
  return out << '[' << location.file << ':' << location.line << ']';
}

}  // namespace robot

#endif  // ROBOT_TYPES_SOURCE_LOCATION_H_
