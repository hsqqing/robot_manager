#include "graph/model/graph_loader.h"
#include <iostream>

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "usage: graph_model_example <input.json> <output.json>\n";
    return 2;
  }
  graph::GraphLoader loader;
  const auto graph = loader.LoadJsonFile(argv[1]);
  if (!graph.ok()) {
    std::cerr << "load failed: " << graph.status().Message() << '\n';
    return 1;
  }
  const auto serialized = loader.Serialize(graph.value());
  if (!serialized.ok()) return 1;
  std::cout << serialized.value() << '\n';
  const auto status = loader.SaveFile(graph.value(), argv[2]);
  return status.IsOk() ? 0 : 1;
}
