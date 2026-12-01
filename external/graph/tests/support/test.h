#ifndef GRAPH_TESTS_SUPPORT_TEST_H_
#define GRAPH_TESTS_SUPPORT_TEST_H_

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace graph::test {

inline void Fail(const char*        expression,
                 const char*        file,
                 int                line,
                 const std::string& detail = {})
{
  std::ostringstream message;
  message << file << ':' << line << ": expectation failed: " << expression;
  if (!detail.empty()) message << " (" << detail << ')';
  throw std::runtime_error(message.str());
}

inline int Run(const char* suite_name, void (*suite)())
{
  try {
    suite();
    std::cout << "[PASS] " << suite_name << '\n';
    return EXIT_SUCCESS;
  }
  catch (const std::exception& error) {
    std::cerr << "[FAIL] " << suite_name << ": " << error.what() << '\n';
    return EXIT_FAILURE;
  }
}

}   // namespace graph::test

#define GRAPH_EXPECT_TRUE(condition)                                       \
  do {                                                                     \
    if (!(condition)) ::graph::test::Fail(#condition, __FILE__, __LINE__); \
  } while (false)

#define GRAPH_EXPECT_FALSE(condition) GRAPH_EXPECT_TRUE(!(condition))

#define GRAPH_EXPECT_EQ(left, right)                                \
  do {                                                              \
    const auto& graph_test_left  = (left);                          \
    const auto& graph_test_right = (right);                         \
    if (!(graph_test_left == graph_test_right))                     \
      ::graph::test::Fail(#left " == " #right, __FILE__, __LINE__); \
  } while (false)

#define GRAPH_EXPECT_STATUS_OK(expression)                             \
  do {                                                                 \
    const auto graph_test_status = (expression);                       \
    if (!graph_test_status.IsOk())                                     \
      ::graph::test::Fail(                                             \
        #expression, __FILE__, __LINE__, graph_test_status.Message()); \
  } while (false)

#define GRAPH_EXPECT_CODE(expression, expected_code)                   \
  do {                                                                 \
    const auto graph_test_status = (expression);                       \
    if (graph_test_status.Code() != (expected_code))                   \
      ::graph::test::Fail(                                             \
        #expression, __FILE__, __LINE__, graph_test_status.Message()); \
  } while (false)

#endif   // GRAPH_TESTS_SUPPORT_TEST_H_
