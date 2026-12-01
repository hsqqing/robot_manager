#pragma once
#include <stdint.h>

// Application-owned C contract for workflow budgets and cooperative execution.
// Device implementations do not own this interface.
#define HF_EXECUTION_SCOPE_SERVICE "hf.workflow.execution"

typedef struct hf_execution_scope_v1
{
  uint32_t struct_size;
  uint32_t abi_version;
  int64_t
    deadline_ns;  // Steady-clock nanoseconds; INT64_MAX means no deadline.
  void*    context;
  int (*state)(void*);  // 0 running, 1 paused, 2 cancelled
} hf_execution_scope_v1;
