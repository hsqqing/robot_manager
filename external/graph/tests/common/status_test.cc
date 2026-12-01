#include "graph/common/status_or.h"
#include "tests/support/test.h"

namespace {
void StatusAndStatusOr()
{
  const auto ok = graph::Status::Ok();
  GRAPH_EXPECT_TRUE(ok.IsOk());
  GRAPH_EXPECT_EQ(ok.Code(), graph::StatusCode::kOk);
  const auto failure = graph::Status::Error(graph::StatusCode::kUnavailable,
                                            "temporarily offline",
                                            graph::FailureClass::kRetryable,
                                            {{"component", "network"}});
  GRAPH_EXPECT_FALSE(failure.IsOk());
  GRAPH_EXPECT_EQ(failure.Failure(), graph::FailureClass::kRetryable);
  GRAPH_EXPECT_EQ(failure.Details().size(), std::size_t{1});
  GRAPH_EXPECT_EQ(failure.Details()[0].key, std::string("component"));

  graph::StatusOr<int> value(42);
  GRAPH_EXPECT_TRUE(value.ok());
  GRAPH_EXPECT_EQ(value.value(), 42);
  graph::StatusOr<int> error(failure);
  GRAPH_EXPECT_FALSE(error.ok());
  GRAPH_EXPECT_EQ(error.status(), failure);

  graph::StatusOr<void> void_result;
  GRAPH_EXPECT_TRUE(void_result.ok());
  graph::StatusOr<void> void_error(failure);
  GRAPH_EXPECT_FALSE(void_error.ok());
  GRAPH_EXPECT_EQ(void_error.status().Code(), graph::StatusCode::kUnavailable);
}
}   // namespace

int main()
{
  return graph::test::Run("common/status", &StatusAndStatusOr);
}
