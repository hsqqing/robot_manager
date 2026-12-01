#pragma once
#include <stdint.h>

// Test-only C interface used by a separately loaded plugin.
#define GRAPH_TEST_VALUE_SERVICE "test.runtime.value"

typedef struct graph_test_value_v1
{
  uint32_t struct_size;
  uint32_t abi_version;
  int64_t  value;
} graph_test_value_v1;
